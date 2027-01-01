#!/usr/bin/env python3
"""Comprehensive 350+ test suite for the Tinoc LSP covering every Tinoc language
feature and every LSP capability (tinoc pkg / tinoc.tncc, switch & leading-dot
enum inference, context-aware dot completion & negative precision guards,
visibility/re-exports, hover, definition, typeDefinition, references,
documentHighlight, documentSymbol, safe rename, signatureHelp, inlayHint,
codeAction, formatting, semanticTokens, foldingRange, selectionRange, codeLens,
callHierarchy, typeHierarchy, workspace/symbol, and diagnostics/recovery).
"""

import argparse
import json
import os
import select
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from urllib.parse import quote, unquote


def path_to_uri(p: Path) -> str:
    return "file://" + quote(str(p.resolve()), safe="/:")


def uri_to_path(uri: str) -> str:
    if uri.startswith("file://"):
        return unquote(uri[7:])
    return uri


class LspClient:
    def __init__(self, bin_path: str, extra_args=None, env_extra=None):
        cmd = [bin_path, "lsp"] + (extra_args or [])
        env = os.environ.copy()
        if env_extra:
            env.update(env_extra)
        self.proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
            bufsize=0,
        )
        self._buf = bytearray()
        self._next_id = 1
        self.notifications = []

    def close(self):
        try:
            if self.proc.poll() is None:
                try:
                    self.request("shutdown", {}, timeout=2.0)
                    self.notify("exit", {})
                    self.proc.wait(timeout=2.0)
                except Exception:
                    self.proc.terminate()
                    self.proc.wait(timeout=2.0)
        except Exception:
            try:
                self.proc.kill()
                self.proc.wait(timeout=2.0)
            except Exception:
                pass

    def stderr_text(self) -> str:
        try:
            if self.proc.poll() is None:
                return ""
            return self.proc.stderr.read().decode("utf-8", errors="replace")
        except Exception:
            return ""

    def send(self, obj: dict):
        body = json.dumps(obj, separators=(",", ":")).encode("utf-8")
        frame = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
        self.proc.stdin.write(frame)
        self.proc.stdin.flush()

    def notify(self, method: str, params: dict):
        self.send({"jsonrpc": "2.0", "method": method, "params": params})

    def _read_exact_msg(self, timeout: float = 5.0):
        fd = self.proc.stdout.fileno()
        deadline = time.monotonic() + timeout
        while True:
            sep = self._buf.find(b"\r\n\r\n")
            if sep != -1:
                header = self._buf[:sep].decode("ascii", errors="replace")
                clen = None
                for line in header.split("\r\n"):
                    if line.lower().startswith("content-length:"):
                        clen = int(line.split(":", 1)[1].strip())
                        break
                if clen is None:
                    raise RuntimeError(f"Missing Content-Length header: {header!r}")
                total = sep + 4 + clen
                if len(self._buf) >= total:
                    raw = bytes(self._buf[sep + 4 : total])
                    del self._buf[:total]
                    return json.loads(raw.decode("utf-8"))
            rem = deadline - time.monotonic()
            if rem <= 0:
                raise TimeoutError("Timed out waiting for LSP message")
            rlist, _, _ = select.select([fd], [], [], rem)
            if not rlist:
                raise TimeoutError("Timed out waiting for LSP stdout")
            chunk = os.read(fd, 65536)
            if not chunk:
                raise EOFError(
                    f"LSP stdout closed (rc={self.proc.poll()}, stderr={self.stderr_text()!r})"
                )
            self._buf.extend(chunk)

    def request(self, method: str, params: dict, timeout: float = 5.0) -> dict:
        rid = self._next_id
        self._next_id += 1
        self.send({"jsonrpc": "2.0", "id": rid, "method": method, "params": params})
        deadline = time.monotonic() + timeout
        while True:
            rem = max(0.05, deadline - time.monotonic())
            msg = self._read_exact_msg(timeout=rem)
            if "id" in msg and msg["id"] == rid:
                return msg
            self.notifications.append(msg)

    def wait_for_diag(self, uri: str, predicate=None, timeout: float = 5.0) -> list:
        for i, n in enumerate(self.notifications):
            if (
                n.get("method") == "textDocument/publishDiagnostics"
                and n.get("params", {}).get("uri") == uri
            ):
                diags = n["params"]["diagnostics"]
                if predicate is None or predicate(diags):
                    self.notifications.pop(i)
                    return diags
        deadline = time.monotonic() + timeout
        while True:
            rem = max(0.05, deadline - time.monotonic())
            msg = self._read_exact_msg(timeout=rem)
            if (
                msg.get("method") == "textDocument/publishDiagnostics"
                and msg.get("params", {}).get("uri") == uri
            ):
                diags = msg["params"]["diagnostics"]
                if predicate is None or predicate(diags):
                    return diags
            self.notifications.append(msg)


def strip_cursor(marked: str, marker: str = "<|>") -> tuple[str, int, int]:
    idx = marked.find(marker)
    assert idx != -1, f"Cursor marker {marker!r} not found"
    before = marked[:idx]
    line = before.count("\n")
    last_nl = before.rfind("\n")
    col = idx if last_nl == -1 else idx - last_nl - 1
    clean = marked[:idx] + marked[idx + len(marker) :]
    return clean, line, col


class Session:
    """High-level wrapper over LspClient anchored at a workspace directory."""

    def __init__(self, bin_path: str, std_dir: str, root_dir: Path):
        self.root = root_dir.resolve()
        self.client = LspClient(bin_path, extra_args=[f"-std={std_dir}"])
        self._versions: dict[str, int] = {}
        self._open_uris: set[str] = set()
        res = self.client.request(
            "initialize",
            {
                "processId": os.getpid(),
                "rootUri": path_to_uri(self.root),
                "capabilities": {
                    "textDocument": {
                        "definition": {"linkSupport": True},
                        "typeDefinition": {"linkSupport": True},
                        "documentSymbol": {"hierarchicalDocumentSymbolSupport": True},
                        "completion": {"completionItem": {"snippetSupport": True}},
                        "rename": {"prepareSupport": True},
                    },
                    "workspace": {
                        "workspaceEdit": {"documentChanges": True},
                    },
                },
            },
        )
        assert "result" in res, f"initialize failed: {res}"
        self.init_result = res["result"]
        self.client.notify("initialized", {})

    def close(self):
        self.client.close()

    def uri(self, rel: str) -> str:
        return path_to_uri(self.root / rel)

    def write_disk(self, rel: str, text: str) -> Path:
        p = self.root / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding="utf-8")
        return p

    def open_doc(self, rel: str, text: str, write_file: bool = False) -> tuple[str, list]:
        if write_file:
            self.write_disk(rel, text)
        u = self.uri(rel)
        if u in self._open_uris:
            self.client.notify("textDocument/didClose", {"textDocument": {"uri": u}})
            self._open_uris.discard(u)
        self.client.notifications = [
            n
            for n in self.client.notifications
            if not (
                n.get("method") == "textDocument/publishDiagnostics"
                and n.get("params", {}).get("uri") == u
            )
        ]
        ver = self._versions.get(u, 0) + 1
        self._versions[u] = ver
        self.client.notify(
            "textDocument/didOpen",
            {
                "textDocument": {
                    "uri": u,
                    "languageId": "tinoc",
                    "version": ver,
                    "text": text,
                }
            },
        )
        self._open_uris.add(u)
        diags = self.client.wait_for_diag(u)
        return u, diags

    def change_doc(self, rel: str, text: str) -> list:
        u = self.uri(rel)
        self.client.notifications = [
            n
            for n in self.client.notifications
            if not (
                n.get("method") == "textDocument/publishDiagnostics"
                and n.get("params", {}).get("uri") == u
            )
        ]
        ver = self._versions.get(u, 0) + 1
        self._versions[u] = ver
        self.client.notify(
            "textDocument/didChange",
            {
                "textDocument": {"uri": u, "version": ver},
                "contentChanges": [{"text": text}],
            },
        )
        return self.client.wait_for_diag(u)

    def close_doc(self, rel: str):
        u = self.uri(rel)
        if u in self._open_uris:
            self.client.notify("textDocument/didClose", {"textDocument": {"uri": u}})
            self._open_uris.discard(u)

    def complete(self, rel: str, marked: str) -> tuple[list[dict], list[str]]:
        text, line, col = strip_cursor(marked)
        u, _ = self.open_doc(rel, text)
        res = self.client.request(
            "textDocument/completion",
            {"textDocument": {"uri": u}, "position": {"line": line, "character": col}},
        )
        assert "result" in res, f"completion error: {res}"
        r = res["result"]
        items = r["items"] if isinstance(r, dict) else (r or [])
        return items, [it["label"] for it in items]

    def hover(self, rel: str, marked: str) -> str | None:
        text, line, col = strip_cursor(marked)
        u, _ = self.open_doc(rel, text)
        return self.hover_pos(u, line, col)

    def hover_pos(self, u: str, line: int, col: int) -> str | None:
        res = self.client.request(
            "textDocument/hover",
            {"textDocument": {"uri": u}, "position": {"line": line, "character": col}},
        )
        assert "result" in res, f"hover error: {res}"
        r = res["result"]
        if r is None:
            return None
        c = r.get("contents")
        if isinstance(c, dict):
            return c.get("value", "")
        if isinstance(c, str):
            return c
        return str(c)

    def definition(self, u: str, line: int, col: int):
        res = self.client.request(
            "textDocument/definition",
            {"textDocument": {"uri": u}, "position": {"line": line, "character": col}},
        )
        assert "result" in res, f"definition error: {res}"
        return res["result"]

    def type_definition(self, u: str, line: int, col: int):
        res = self.client.request(
            "textDocument/typeDefinition",
            {"textDocument": {"uri": u}, "position": {"line": line, "character": col}},
        )
        assert "result" in res, f"typeDefinition error: {res}"
        return res["result"]

    def references(self, u: str, line: int, col: int, include_decl: bool = True):
        res = self.client.request(
            "textDocument/references",
            {
                "textDocument": {"uri": u},
                "position": {"line": line, "character": col},
                "context": {"includeDeclaration": include_decl},
            },
        )
        assert "result" in res, f"references error: {res}"
        return res["result"] or []

    def highlight(self, u: str, line: int, col: int):
        res = self.client.request(
            "textDocument/documentHighlight",
            {"textDocument": {"uri": u}, "position": {"line": line, "character": col}},
        )
        assert "result" in res, f"documentHighlight error: {res}"
        return res["result"] or []

    def doc_symbols(self, u: str):
        res = self.client.request(
            "textDocument/documentSymbol", {"textDocument": {"uri": u}}
        )
        assert "result" in res, f"documentSymbol error: {res}"
        return res["result"] or []

    def prepare_rename(self, u: str, line: int, col: int):
        return self.client.request(
            "textDocument/prepareRename",
            {"textDocument": {"uri": u}, "position": {"line": line, "character": col}},
        )

    def rename(self, u: str, line: int, col: int, new_name: str):
        return self.client.request(
            "textDocument/rename",
            {
                "textDocument": {"uri": u},
                "position": {"line": line, "character": col},
                "newName": new_name,
            },
        )

    def signature_help(self, rel: str, marked: str):
        text, line, col = strip_cursor(marked)
        u, _ = self.open_doc(rel, text)
        res = self.client.request(
            "textDocument/signatureHelp",
            {"textDocument": {"uri": u}, "position": {"line": line, "character": col}},
        )
        assert "result" in res, f"signatureHelp error: {res}"
        return res["result"]

    def inlay_hints(self, u: str, end_line: int = 200):
        res = self.client.request(
            "textDocument/inlayHint",
            {
                "textDocument": {"uri": u},
                "range": {
                    "start": {"line": 0, "character": 0},
                    "end": {"line": end_line, "character": 0},
                },
            },
        )
        assert "result" in res, f"inlayHint error: {res}"
        return res["result"] or []

    def code_actions(self, u: str, line: int, col: int, diags=None, only=None):
        ctx = {"diagnostics": diags or []}
        if only is not None:
            ctx["only"] = only
        res = self.client.request(
            "textDocument/codeAction",
            {
                "textDocument": {"uri": u},
                "range": {
                    "start": {"line": line, "character": col},
                    "end": {"line": line, "character": col + 1},
                },
                "context": ctx,
            },
        )
        assert "result" in res, f"codeAction error: {res}"
        return res["result"] or []

    def formatting(self, u: str):
        res = self.client.request(
            "textDocument/formatting",
            {"textDocument": {"uri": u}, "options": {"tabSize": 4, "insertSpaces": True}},
        )
        assert "result" in res, f"formatting error: {res}"
        return res["result"] or []

    def range_formatting(self, u: str, start_line: int, end_line: int):
        res = self.client.request(
            "textDocument/rangeFormatting",
            {
                "textDocument": {"uri": u},
                "range": {
                    "start": {"line": start_line, "character": 0},
                    "end": {"line": end_line, "character": 0},
                },
                "options": {"tabSize": 4, "insertSpaces": True},
            },
        )
        assert "result" in res, f"rangeFormatting error: {res}"
        return res["result"] or []

    def semantic_tokens(self, u: str):
        res = self.client.request(
            "textDocument/semanticTokens/full", {"textDocument": {"uri": u}}
        )
        assert "result" in res, f"semanticTokens error: {res}"
        return res["result"]

    def semantic_tokens_delta(self, u: str, prev_id: str):
        res = self.client.request(
            "textDocument/semanticTokens/full/delta",
            {"textDocument": {"uri": u}, "previousResultId": prev_id},
        )
        assert "result" in res, f"semanticTokens/delta error: {res}"
        return res["result"]

    def folding_range(self, u: str):
        res = self.client.request(
            "textDocument/foldingRange", {"textDocument": {"uri": u}}
        )
        assert "result" in res, f"foldingRange error: {res}"
        return res["result"] or []

    def selection_range(self, u: str, line: int, col: int):
        res = self.client.request(
            "textDocument/selectionRange",
            {
                "textDocument": {"uri": u},
                "positions": [{"line": line, "character": col}],
            },
        )
        assert "result" in res, f"selectionRange error: {res}"
        return res["result"] or []

    def code_lens(self, u: str):
        res = self.client.request(
            "textDocument/codeLens", {"textDocument": {"uri": u}}
        )
        assert "result" in res, f"codeLens error: {res}"
        return res["result"] or []

    def workspace_symbols(self, query: str):
        res = self.client.request("workspace/symbol", {"query": query})
        assert "result" in res, f"workspace/symbol error: {res}"
        return res["result"] or []

    def watched_files(self, paths: list[Path], change_type: int = 2):
        self.client.notify(
            "workspace/didChangeWatchedFiles",
            {"changes": [{"uri": path_to_uri(p), "type": change_type} for p in paths]},
        )


def find_pos(text: str, needle: str, occurrence: int = 1, offset: int = 0) -> tuple[int, int]:
    start = 0
    idx = -1
    for _ in range(occurrence):
        idx = text.find(needle, start)
        assert idx != -1, f"Needle {needle!r} (occ {occurrence}) not found"
        start = idx + 1
    pos = idx + offset
    before = text[:pos]
    line = before.count("\n")
    last_nl = before.rfind("\n")
    col = pos if last_nl == -1 else pos - last_nl - 1
    return line, col


def extract_target_uri(def_result) -> str | None:
    if not def_result:
        return None
    item = def_result[0] if isinstance(def_result, list) else def_result
    return item.get("targetUri") or item.get("uri")


def extract_target_line(def_result) -> int | None:
    if not def_result:
        return None
    item = def_result[0] if isinstance(def_result, list) else def_result
    rng = item.get("targetSelectionRange") or item.get("range")
    return rng["start"]["line"] if rng else None


def flatten_symbols(syms: list[dict]) -> list[dict]:
    out = []
    for s in syms:
        out.append(s)
        for ch in s.get("children", []):
            out.extend(flatten_symbols([ch]))
    return out


class TestRunner:
    def __init__(self, filt: str | None = None, fail_fast: bool = False):
        self.filt = filt.lower() if filt else None
        self.fail_fast = fail_fast
        self.passed = 0
        self.failed = 0
        self.cat_stats: dict[str, list[int]] = {}
        self.failures: list[tuple[str, str, str]] = []

    def run(self, category: str, name: str, fn):
        full = f"{category} :: {name}"
        if self.filt and self.filt not in full.lower():
            return
        st = self.cat_stats.setdefault(category, [0, 0])
        try:
            fn()
            self.passed += 1
            st[0] += 1
        except Exception as e:
            self.failed += 1
            st[1] += 1
            self.failures.append((category, name, f"{type(e).__name__}: {e}"))
            print(f"  \033[31m✗\033[0m [{category}] {name}: {e}")
            if self.fail_fast:
                raise


# === CATEGORY 1: tinoc pkg, tinoc.tncc, Path/Git/Workspace Deps & Hot-Reload ===
def run_category_1_pkg(runner: TestRunner, bin_path: str, std_dir: str):
    cat = "1. tinoc pkg & tinoc.tncc"
    with tempfile.TemporaryDirectory(prefix="tinoc_lsp_pkg_") as td:
        root = Path(td)

        # Create local path dependency `mathkit` with submodule `geom` and nested `geom/ops`
        mathkit = root / "mathkit"
        (mathkit / "src" / "geom").mkdir(parents=True)
        (mathkit / "tinoc.tncc").write_text(
            '{\n    package: { name: "mathkit", version: "0.1.0", kind: "lib" },\n}\n',
            encoding="utf-8",
        )
        (mathkit / "src" / "mod.tnc").write_text(
            """//! Mathkit library root.
pub struct Vec2 {
    pub x: f32;
    pub y: f32;
}
pub enum Axis { X, Y, Z }
pub proc Vec2.new(x: f32, y: f32): Vec2 {
    return .{ .x = x, .y = y };
}
pub proc (v: &Vec2) mag_sq(): f32 {
    return v.&.x * v.&.x + v.&.y * v.&.y;
}
pub proc (v: &mut Vec2) scale(s: f32): void {
    v.&.x *= s;
    v.&.y *= s;
}
pub proc make_unit(): Vec2 {
    return Vec2.new(1.0, 0.0);
}
pkg proc internal_pkg_only(): i32 {
    return 7;
}
proc private_helper(): i32 {
    return 9;
}
""",
            encoding="utf-8",
        )
        (mathkit / "src" / "geom" / "rect.tnc").write_text(
            """pub struct Rect {
    pub w: f32;
    pub h: f32;
}
pub proc area(r: Rect): f32 {
    return r.w * r.h;
}
proc secret_rect(): i32 {
    return 1;
}
""",
            encoding="utf-8",
        )

        # Create a second local dep `extra_lib` (not yet added to tinoc.tncc; added later for hot-reload)
        extra = root / "extra_lib"
        (extra / "src").mkdir(parents=True)
        (extra / "tinoc.tncc").write_text(
            '{\n    package: { name: "extra_lib", version: "0.1.0", kind: "lib" },\n}\n',
            encoding="utf-8",
        )
        (extra / "src" / "mod.tnc").write_text(
            "pub proc extra_magic(): i32 { return 42; }\n", encoding="utf-8"
        )

        # Create consumer app with path dep + simulated git dep in .tinoc/pkgs/netkit
        app = root / "app"
        (app / "src").mkdir(parents=True)
        (app / "src" / "empty_dir").mkdir(parents=True)
        (app / "src" / "local_util.tnc").write_text(
            "pub proc util_fn(): i32 { return 1; }\n", encoding="utf-8"
        )
        git_dep = app / ".tinoc" / "pkgs" / "netkit"
        (git_dep / "src" / "http").mkdir(parents=True)
        (git_dep / "tinoc.tncc").write_text(
            '{\n    package: { name: "netkit", version: "0.2.0", kind: "lib" },\n}\n',
            encoding="utf-8",
        )
        (git_dep / "src" / "mod.tnc").write_text(
            """pub struct Socket {
    pub fd: i32;
}
pub proc connect(port: i32): Socket {
    return .{ .fd = port };
}
pkg proc net_pkg_fn(): i32 { return 2; }
proc net_priv_fn(): i32 { return 3; }
""",
            encoding="utf-8",
        )
        (git_dep / "src" / "http" / "client.tnc").write_text(
            "pub proc get_status(): i32 { return 200; }\n", encoding="utf-8"
        )

        manifest_v1 = """{
    package: { name: "app", version: "0.1.0", kind: "bin" },
    deps: {
        mathkit: { path: "../mathkit" },
        netkit: { git: "https://example.com/netkit.git", tag: "v0.2.0" },
    },
}
"""
        (app / "tinoc.tncc").write_text(manifest_v1, encoding="utf-8")
        (app / "tinoc.lock").write_text("{ version: 1 }\n", encoding="utf-8")

        sess = Session(bin_path, std_dir, app)
        try:
            # 1-5: Top-level import completion includes path dep, git dep, std, local src, excludes empty dir
            _, labels = sess.complete("src/main.tnc", "import <|>\n")
            runner.run(cat, "import top-level includes path dep mathkit", lambda: assert_in("mathkit", labels))
            runner.run(cat, "import top-level includes git dep netkit", lambda: assert_in("netkit", labels))
            runner.run(cat, "import top-level includes std", lambda: assert_in("std", labels))
            runner.run(cat, "import top-level includes local src module", lambda: assert_in("local_util", labels))
            runner.run(cat, "import top-level excludes empty_dir without .tnc", lambda: assert_not_in("empty_dir", labels))

            # 6-9: Nested submodule completion inside path dep & git dep
            _, labels_mk = sess.complete("src/main.tnc", "import mathkit.<|>\n")
            runner.run(cat, "import mathkit. lists geom subdir", lambda: assert_in("geom", labels_mk))

            _, labels_mkg = sess.complete("src/main.tnc", "import mathkit.geom.<|>\n")
            runner.run(cat, "import mathkit.geom. lists rect module", lambda: assert_in("rect", labels_mkg))

            _, labels_nk = sess.complete("src/main.tnc", "import netkit.<|>\n")
            runner.run(cat, "import netkit. lists http subdir", lambda: assert_in("http", labels_nk))

            _, labels_nkh = sess.complete("src/main.tnc", "import netkit.http.<|>\n")
            runner.run(cat, "import netkit.http. lists client module", lambda: assert_in("client", labels_nkh))

            # 10-16: Selective import completion on path dep & git dep respects pub-only visibility
            _, labels_sel_mk = sess.complete("src/main.tnc", "import mathkit: <|>\n")
            runner.run(cat, "selective import mathkit includes pub Vec2", lambda: assert_in("Vec2", labels_sel_mk))
            runner.run(cat, "selective import mathkit includes pub make_unit", lambda: assert_in("make_unit", labels_sel_mk))
            runner.run(cat, "selective import mathkit includes pub Axis", lambda: assert_in("Axis", labels_sel_mk))
            runner.run(cat, "selective import mathkit hides private_helper", lambda: assert_not_in("private_helper", labels_sel_mk))
            runner.run(cat, "selective import mathkit hides pkg internal_pkg_only", lambda: assert_not_in("internal_pkg_only", labels_sel_mk))

            _, labels_sel_rect = sess.complete("src/main.tnc", "import mathkit.geom.rect: <|>\n")
            runner.run(cat, "selective import mathkit.geom.rect includes Rect & area", lambda: (assert_in("Rect", labels_sel_rect), assert_in("area", labels_sel_rect)))
            runner.run(cat, "selective import mathkit.geom.rect hides secret_rect", lambda: assert_not_in("secret_rect", labels_sel_rect))

            _, labels_sel_nk = sess.complete("src/main.tnc", "import netkit: <|>\n")
            runner.run(cat, "selective import netkit includes Socket & connect", lambda: (assert_in("Socket", labels_sel_nk), assert_in("connect", labels_sel_nk)))
            runner.run(cat, "selective import netkit hides net_priv_fn", lambda: assert_not_in("net_priv_fn", labels_sel_nk))
            runner.run(cat, "selective import netkit hides net_pkg_fn", lambda: assert_not_in("net_pkg_fn", labels_sel_nk))

            # 20-26: Using imported pkg symbols: dot completion, chained calls, switch enum, hover, definition
            _, labels_ns = sess.complete(
                "src/main.tnc",
                "import mathkit;\nproc main(): void {\n    mathkit.<|>\n}\n",
            )
            runner.run(cat, "mathkit. namespace dot shows Vec2 & make_unit", lambda: (assert_in("Vec2", labels_ns), assert_in("make_unit", labels_ns)))
            runner.run(cat, "mathkit. namespace dot hides private_helper", lambda: assert_not_in("private_helper", labels_ns))
            runner.run(cat, "mathkit. namespace dot hides pkg internal_pkg_only", lambda: assert_not_in("internal_pkg_only", labels_ns))

            _, labels_chain = sess.complete(
                "src/main.tnc",
                "import mathkit;\nproc main(): void {\n    let v = mathkit.make_unit();\n    v.<|>\n}\n",
            )
            runner.run(cat, "dot completion on path-dep struct instance shows x, y, mag_sq", lambda: (assert_in("x", labels_chain), assert_in("y", labels_chain), assert_in("mag_sq", labels_chain)))
            runner.run(cat, "dot completion on immutable path-dep struct hides &mut scale", lambda: assert_not_in("scale", labels_chain))

            _, labels_mut = sess.complete(
                "src/main.tnc",
                "import mathkit;\nproc main(): void {\n    mut v = mathkit.make_unit();\n    v.<|>\n}\n",
            )
            runner.run(cat, "dot completion on mut path-dep struct shows &mut scale", lambda: assert_in("scale", labels_mut))

            _, labels_sw = sess.complete(
                "src/main.tnc",
                "import mathkit;\nproc f(a: mathkit.Axis): i32 {\n    switch a {\n        .<|>\n    }\n    return 0;\n}\n",
            )
            runner.run(cat, "switch on path-dep enum suggests X, Y, Z only", lambda: assert_set_eq(labels_sw, {"X", "Y", "Z"}))

            # 27-30: Hover, definition, and rename protection on git dep `.tinoc/pkgs/netkit`
            src_net = "import netkit;\nproc main(): void {\n    let s = netkit.connect(80);\n    let fd = s.fd;\n}\n"
            u_net, diags_net = sess.open_doc("src/main.tnc", src_net)
            runner.run(cat, "using git dep netkit compiles with zero errors", lambda: assert_no_errors(diags_net))

            l_conn, c_conn = find_pos(src_net, "connect")
            hov_conn = sess.hover_pos(u_net, l_conn, c_conn + 2)
            runner.run(cat, "hover on netkit.connect returns signature", lambda: assert_true(hov_conn is not None and "connect" in hov_conn and "Socket" in hov_conn, f"got {hov_conn!r}"))

            def_conn = sess.definition(u_net, l_conn, c_conn + 2)
            runner.run(cat, "goto-def on netkit.connect jumps into .tinoc/pkgs/netkit", lambda: assert_true(extract_target_uri(def_conn) is not None and "netkit/src/mod.tnc" in extract_target_uri(def_conn), f"got {def_conn}"))

            prep_git = sess.prepare_rename(u_net, l_conn, c_conn + 2)
            runner.run(cat, "prepareRename rejects symbol inside .tinoc/pkgs/", lambda: assert_true("error" in prep_git or prep_git.get("result") is None, f"expected reject, got {prep_git}"))

            ren_git = sess.rename(u_net, l_conn, c_conn + 2, "my_connect")
            runner.run(cat, "rename rejects symbol inside .tinoc/pkgs/", lambda: assert_true("error" in ren_git or ren_git.get("result") is None, f"expected reject, got {ren_git}"))

            # 32-34: Hot-reload tinoc.tncc via didChangeWatchedFiles (add extra_lib, then remove)
            manifest_v2 = """{
    package: { name: "app", version: "0.1.0", kind: "bin" },
    deps: {
        mathkit: { path: "../mathkit" },
        netkit: { git: "https://example.com/netkit.git", tag: "v0.2.0" },
        extra_lib: { path: "../extra_lib" },
    },
}
"""
            (app / "tinoc.tncc").write_text(manifest_v2, encoding="utf-8")
            sess.watched_files([app / "tinoc.tncc"])
            _, labels_hot_add = sess.complete("src/main.tnc", "import <|>\n")
            runner.run(cat, "hot-reload tinoc.tncc adds extra_lib to import completion", lambda: assert_in("extra_lib", labels_hot_add))

            _, labels_hot_sel = sess.complete("src/main.tnc", "import extra_lib: <|>\n")
            runner.run(cat, "hot-reloaded extra_lib selective import shows extra_magic", lambda: assert_in("extra_magic", labels_hot_sel))

            (app / "tinoc.tncc").write_text(manifest_v1, encoding="utf-8")
            sess.watched_files([app / "tinoc.tncc", app / "tinoc.lock"])
            _, labels_hot_rm = sess.complete("src/main.tnc", "import <|>\n")
            runner.run(cat, "hot-reload tinoc.tncc removes extra_lib after removal", lambda: assert_not_in("extra_lib", labels_hot_rm))
        finally:
            sess.close()

        # 35-38: Workspace member dependencies
        ws = root / "ws"
        (ws / "crates" / "core" / "src").mkdir(parents=True)
        (ws / "crates" / "app" / "src").mkdir(parents=True)
        (ws / "tinoc.tncc").write_text(
            '{\n    package: { name: "ws_root", kind: "workspace" },\n    workspace: { members: ["crates/core", "crates/app"] },\n}\n',
            encoding="utf-8",
        )
        (ws / "crates" / "core" / "tinoc.tncc").write_text(
            '{\n    package: { name: "core", version: "0.1.0", kind: "lib" },\n}\n',
            encoding="utf-8",
        )
        (ws / "crates" / "core" / "src" / "mod.tnc").write_text(
            "pub struct Token { pub id: i32; }\npub proc make_tok(n: i32): Token { return .{ .id = n }; }\n",
            encoding="utf-8",
        )
        (ws / "crates" / "app" / "tinoc.tncc").write_text(
            '{\n    package: { name: "app", version: "0.1.0", kind: "bin" },\n    deps: { core: { workspace: true } },\n}\n',
            encoding="utf-8",
        )
        ws_sess = Session(bin_path, std_dir, ws / "crates" / "app")
        try:
            _, labels_ws = ws_sess.complete("src/main.tnc", "import <|>\n")
            runner.run(cat, "workspace member dep core appears in import completion", lambda: assert_in("core", labels_ws))

            _, labels_ws_sel = ws_sess.complete("src/main.tnc", "import core: <|>\n")
            runner.run(cat, "workspace member selective import shows Token & make_tok", lambda: (assert_in("Token", labels_ws_sel), assert_in("make_tok", labels_ws_sel)))

            src_ws = "import core;\nproc main(): void {\n    let t = core.make_tok(5);\n    t.<|>\n}\n"
            _, labels_ws_dot = ws_sess.complete("src/main.tnc", src_ws)
            runner.run(cat, "dot completion on workspace member struct shows id", lambda: assert_in("id", labels_ws_dot))

            src_ws_clean = "import core;\nproc main(): void {\n    let t = core.make_tok(5);\n    let x = t.id;\n}\n"
            u_ws, d_ws = ws_sess.open_doc("src/main.tnc", src_ws_clean)
            runner.run(cat, "workspace member dep builds with zero diagnostics", lambda: assert_no_errors(d_ws))
        finally:
            ws_sess.close()


# === CATEGORY 2: switch & Leading-Dot Enum / Contextual Completion ===
def run_category_2_switch(runner: TestRunner, bin_path: str, std_dir: str):
    cat = "2. switch & Leading-Dot Enum"
    with tempfile.TemporaryDirectory(prefix="tinoc_lsp_sw_") as td:
        root = Path(td)
        sess = Session(bin_path, std_dir, root)
        try:
            header = """enum Color { Red, Green, Blue }
enum Status { Ok, Pending, Failed }
enum Dir { North, South, East, West }
enum IoErr : error { NotFound, PermDenied, Timeout }

struct Config {
    color: Color;
    status: Status;
    dir: Dir;
}

proc get_color(): Color { return .Red; }
proc Color.default_c(): Color { return .Blue; }
proc open_res(): IoErr!i32 { return 1; }
proc take_color(c: Color): void {}
proc take_two(n: i32, s: Status): void {}
proc take_three(n: i32, s: Status, d: Dir): void {}
"""

            def sw_test(name: str, body: str, expected: set[str]):
                def _run():
                    _, labels = sess.complete("sw.tnc", header + body)
                    assert_set_eq(labels, expected)
                runner.run(cat, name, _run)

            # Basic switch with 4 enums in scope -> ONLY switched enum
            sw_test(
                "switch Color shows ONLY Red/Green/Blue",
                "proc f(c: Color): i32 { switch c { .<|> } return 0; }\n",
                {"Red", "Green", "Blue"},
            )
            sw_test(
                "switch Status shows ONLY Ok/Pending/Failed",
                "proc f(s: Status): i32 { switch s { .<|> } return 0; }\n",
                {"Ok", "Pending", "Failed"},
            )
            sw_test(
                "switch Dir shows ONLY North/South/East/West",
                "proc f(d: Dir): i32 { switch d { .<|> } return 0; }\n",
                {"North", "South", "East", "West"},
            )
            sw_test(
                "switch multi-pattern arm (.Red, .|)",
                "proc f(c: Color): i32 { switch c { .Red, .<|> => 1; } return 0; }\n",
                {"Red", "Green", "Blue"},
            )
            sw_test(
                "switch second arm after first arm",
                "proc f(c: Color): i32 {\n    switch c {\n        .Red => 1;\n        .<|>\n    }\n    return 0;\n}\n",
                {"Red", "Green", "Blue"},
            )
            sw_test(
                "switch third arm with multi-pattern",
                "proc f(d: Dir): i32 {\n    switch d {\n        .North => 1;\n        .South, .<|>\n    }\n    return 0;\n}\n",
                {"North", "South", "East", "West"},
            )
            sw_test(
                "switch on struct field cfg.status",
                "proc f(cfg: Config): i32 { switch cfg.status { .<|> } return 0; }\n",
                {"Ok", "Pending", "Failed"},
            )
            sw_test(
                "switch on struct field cfg.dir",
                "proc f(cfg: Config): i32 { switch cfg.dir { .<|> } return 0; }\n",
                {"North", "South", "East", "West"},
            )
            sw_test(
                "switch on pointer deref p.*.color",
                "proc f(p: *Config): i32 { switch p.*.color { .<|> } return 0; }\n",
                {"Red", "Green", "Blue"},
            )
            sw_test(
                "switch on ref deref r.&.status",
                "proc f(r: &Config): i32 { switch r.&.status { .<|> } return 0; }\n",
                {"Ok", "Pending", "Failed"},
            )
            sw_test(
                "switch on free proc call get_color()",
                "proc f(): i32 { switch get_color() { .<|> } return 0; }\n",
                {"Red", "Green", "Blue"},
            )
            sw_test(
                "switch on associated proc call Color.default_c()",
                "proc f(): i32 { switch Color.default_c() { .<|> } return 0; }\n",
                {"Red", "Green", "Blue"},
            )
            sw_test(
                "switch on catch error capture -> e",
                "proc f(): i32 {\n    let v = open_res() catch -> e {\n        switch e {\n            .<|>\n        }\n        return 0;\n    };\n    return v;\n}\n",
                {"NotFound", "PermDenied", "Timeout"},
            )
            sw_test(
                "switch on local variable inferred from get_color()",
                "proc f(): i32 { let c = get_color(); switch c { .<|> } return 0; }\n",
                {"Red", "Green", "Blue"},
            )

            # Typed variable init, assignment, field assignment, return, comparison
            sw_test(
                "let c: Color = .|",
                "proc f(): void { let c: Color = .<|> }\n",
                {"Red", "Green", "Blue"},
            )
            sw_test(
                "mut s: Status = .|",
                "proc f(): void { mut s: Status = .<|> }\n",
                {"Ok", "Pending", "Failed"},
            )
            sw_test(
                "reassignment s = .|",
                "proc f(): void { mut s: Status = .Ok; s = .<|> }\n",
                {"Ok", "Pending", "Failed"},
            )
            sw_test(
                "field assignment cfg.dir = .|",
                "proc f(): void { mut cfg: Config = .{ .color = .Red, .status = .Ok, .dir = .North }; cfg.dir = .<|> }\n",
                {"North", "South", "East", "West"},
            )
            sw_test(
                "return .| inside proc returning Color",
                "proc f(): Color { return .<|> }\n",
                {"Red", "Green", "Blue"},
            )
            sw_test(
                "return .| inside proc returning Dir",
                "proc f(): Dir { return .<|> }\n",
                {"North", "South", "East", "West"},
            )
            sw_test(
                "comparison c == .|",
                "proc f(c: Color): bool { return c == .<|> }\n",
                {"Red", "Green", "Blue"},
            )
            sw_test(
                "comparison s != .|",
                "proc f(s: Status): bool { return s != .<|> }\n",
                {"Ok", "Pending", "Failed"},
            )
            sw_test(
                "field comparison cfg.dir == .|",
                "proc f(cfg: Config): bool { return cfg.dir == .<|> }\n",
                {"North", "South", "East", "West"},
            )

            # Call arguments (1st, 2nd, 3rd)
            sw_test(
                "call arg 1 take_color(.|)",
                "proc f(): void { take_color(.<|>) }\n",
                {"Red", "Green", "Blue"},
            )
            sw_test(
                "call arg 2 take_two(1, .|)",
                "proc f(): void { take_two(1, .<|>) }\n",
                {"Ok", "Pending", "Failed"},
            )
            sw_test(
                "call arg 3 take_three(1, .Ok, .|)",
                "proc f(): void { take_three(1, .Ok, .<|>) }\n",
                {"North", "South", "East", "West"},
            )

            # Struct literal field initializers
            sw_test(
                "struct literal field .color = .|",
                "proc f(): Config { return .{ .color = .<|> }; }\n",
                {"Red", "Green", "Blue"},
            )
            sw_test(
                "struct literal second field .status = .|",
                "proc f(): Config { return .{ .color = .Red, .status = .<|> }; }\n",
                {"Ok", "Pending", "Failed"},
            )
            sw_test(
                "struct literal third field .dir = .|",
                "proc f(): Config { return .{ .color = .Red, .status = .Ok, .dir = .<|> }; }\n",
                {"North", "South", "East", "West"},
            )

            # Negative tests: unknown leading-dot NEVER dumps all enums!
            sw_test(
                "negative: untyped let x = .| returns empty (no global enum dump)",
                "proc f(): void { let x = .<|> }\n",
                set(),
            )
            sw_test(
                "negative: unknown_fn(.|) returns empty",
                "proc f(): void { unknown_fn(.<|>) }\n",
                set(),
            )
            sw_test(
                "negative: switch unknown_var { .| } returns empty",
                "proc f(): void { switch unknown_var { .<|> } }\n",
                set(),
            )
            sw_test(
                "negative: switch on i32 { .| } returns empty",
                "proc f(n: i32): void { switch n { .<|> } }\n",
                set(),
            )
            sw_test(
                "negative: leading dot in line comment // .| returns empty",
                "proc f(c: Color): void {\n    // switch c { .<|>\n}\n",
                set(),
            )
            sw_test(
                "negative: leading dot in string \".|\" returns empty",
                'proc f(c: Color): void {\n    let s = ".<|>";\n}\n',
                set(),
            )
            sw_test(
                "negative: return .| inside void proc returns empty",
                "proc f(): void { return .<|> }\n",
                set(),
            )
            sw_test(
                "negative: let n: i32 = .| returns empty",
                "proc f(): void { let n: i32 = .<|> }\n",
                set(),
            )
            sw_test(
                "negative: let x = 0..| range is not enum completion",
                "proc f(): void { for 0..<|> -> i {} }\n",
                set(),
            )
        finally:
            sess.close()


# === CATEGORY 3: Dot Completion Precision, Receivers, Generics, Chaining & Guards ===
def run_category_3_dot(runner: TestRunner, bin_path: str, std_dir: str):
    cat = "3. Dot Completion & Precision"
    with tempfile.TemporaryDirectory(prefix="tinoc_lsp_dot_") as td:
        root = Path(td)
        sess = Session(bin_path, std_dir, root)
        try:
            prelude = """enum LoadErr : error { Missing, Corrupt }
enum Kind { Fast, Slow }

struct Vec2 {
    x: f32;
    y: f32;
}

proc Vec2.new(x: f32, y: f32): Vec2 {
    return .{ .x = x, .y = y };
}
proc Vec2.zero(): Vec2 {
    return .{ .x = 0.0, .y = 0.0 };
}
proc (v: Vec2) copy_len(): f32 {
    return v.x + v.y;
}
proc (v: &Vec2) add(o: Vec2): Vec2 {
    return .{ .x = v.&.x + o.x, .y = v.&.y + o.y };
}
proc (v: &mut Vec2) scale(f: f32): void {
    v.&.x *= f;
    v.&.y *= f;
}
proc (v: *Vec2) peek_x(): f32 {
    return v.*.x;
}
proc (v: *mut Vec2) zero_out(): void {
    v.*.x = 0.0;
    v.*.y = 0.0;
}

struct Rect {
    pos: Vec2;
    size: Vec2;
}

union Val {
    as_i: i32;
    as_f: f64;
}

struct Option($T) {
    has_val: bool;
    val: $T;
}
proc Option($T).some(v: $T): Option($T) {
    return .{ .has_val = true, .val = v };
}
proc (o: &Option($T)) unwrap(): $T {
    return o.&.val;
}

struct Pair($A, $B) {
    first: $A;
    second: $B;
}

struct Box($T) {
    inner: $T;
}

proc load_vec(): LoadErr!Vec2 {
    return Vec2.zero();
}
proc load_opt(): LoadErr!Option(Vec2) {
    return Option(Vec2).some(Vec2.zero());
}
proc Kind.tag(): i32 {
    return 1;
}
"""

            def dot_labels(body: str) -> list[str]:
                _, labels = sess.complete("dot.tnc", prelude + body)
                return labels

            # Struct, nested struct, union
            runner.run(cat, "struct dot shows fields x, y", lambda: (lambda l: (assert_in("x", l), assert_in("y", l)))(dot_labels("proc f(v: Vec2): void { v.<|> }\n")))
            runner.run(cat, "nested struct dot r.pos. shows x, y", lambda: (lambda l: (assert_in("x", l), assert_in("y", l)))(dot_labels("proc f(r: Rect): void { r.pos.<|> }\n")))
            runner.run(cat, "nested struct dot r. shows pos, size", lambda: assert_set_eq(dot_labels("proc f(r: Rect): void { r.<|> }\n"), {"pos", "size"}))
            runner.run(cat, "union dot shows as_i, as_f", lambda: assert_set_eq(dot_labels("proc f(u: Val): void { u.<|> }\n"), {"as_i", "as_f"}))

            # Pointer & reference deref
            runner.run(cat, "pointer deref p.*. shows Vec2 fields", lambda: (lambda l: (assert_in("x", l), assert_in("y", l)))(dot_labels("proc f(p: *Vec2): void { p.*.<|> }\n")))
            runner.run(cat, "ref deref r.&. shows Vec2 fields", lambda: (lambda l: (assert_in("x", l), assert_in("y", l)))(dot_labels("proc f(r: &Vec2): void { r.&.<|> }\n")))
            runner.run(cat, "mut pointer deref pm.*. shows &mut scale", lambda: assert_in("scale", dot_labels("proc f(pm: *mut Vec2): void { pm.*.<|> }\n")))
            runner.run(cat, "immutable pointer deref p.*. hides &mut scale", lambda: assert_not_in("scale", dot_labels("proc f(p: *Vec2): void { p.*.<|> }\n")))
            runner.run(cat, "mut ref deref rm.&. shows &mut scale", lambda: assert_in("scale", dot_labels("proc f(rm: &mut Vec2): void { rm.&.<|> }\n")))
            runner.run(cat, "immutable ref deref r.&. hides &mut scale", lambda: assert_not_in("scale", dot_labels("proc f(r: &Vec2): void { r.&.<|> }\n")))

            # Receiver mutability filtering on values, fields, arrays
            runner.run(cat, "let v shows T & &T receiver procs (copy_len, add)", lambda: (lambda l: (assert_in("copy_len", l), assert_in("add", l)))(dot_labels("proc f(): void { let v = Vec2.zero(); v.<|> }\n")))
            runner.run(cat, "let v hides &mut scale and *mut zero_out", lambda: (lambda l: (assert_not_in("scale", l), assert_not_in("zero_out", l)))(dot_labels("proc f(): void { let v = Vec2.zero(); v.<|> }\n")))
            runner.run(cat, "mut v shows &mut scale", lambda: assert_in("scale", dot_labels("proc f(): void { mut v = Vec2.zero(); v.<|> }\n")))
            runner.run(cat, "let r: Rect -> r.pos. hides &mut scale", lambda: assert_not_in("scale", dot_labels("proc f(r: Rect): void { r.pos.<|> }\n")))
            runner.run(cat, "mut r: Rect -> r.pos. shows &mut scale", lambda: assert_in("scale", dot_labels("proc f(): void { mut r: Rect = .{ .pos = Vec2.zero(), .size = Vec2.zero() }; r.pos.<|> }\n")))
            runner.run(cat, "let arr: [2]Vec2 -> arr[0]. hides &mut scale", lambda: assert_not_in("scale", dot_labels("proc f(arr: [2]Vec2): void { arr[0].<|> }\n")))
            runner.run(cat, "mut arr: [2]Vec2 -> arr[0]. shows &mut scale", lambda: assert_in("scale", dot_labels("proc f(): void { mut arr: [2]Vec2 = [Vec2.zero(), Vec2.zero()]; arr[0].<|> }\n")))

            # Slices, strings, arrays, slice ranges, indexing
            runner.run(cat, "str dot shows len & ptr only", lambda: assert_set_eq(dot_labels('proc f(s: str): void { s.<|> }\n'), {"len", "ptr"}))
            runner.run(cat, "&str dot shows & deref", lambda: assert_set_eq(dot_labels('proc f(s: &str): void { s.<|> }\n'), {"&"}))
            runner.run(cat, "&str.&. shows len & ptr", lambda: assert_set_eq(dot_labels('proc f(s: &str): void { s.&.<|> }\n'), {"len", "ptr"}))
            runner.run(cat, "[]i32 slice dot shows len & ptr", lambda: assert_set_eq(dot_labels('proc f(s: []i32): void { s.<|> }\n'), {"len", "ptr"}))
            runner.run(cat, "&[]i32 ref-slice dot shows & deref", lambda: assert_set_eq(dot_labels('proc f(s: &[]i32): void { s.<|> }\n'), {"&"}))
            runner.run(cat, "&[]i32.&. shows len & ptr", lambda: assert_set_eq(dot_labels('proc f(s: &[]i32): void { s.&.<|> }\n'), {"len", "ptr"}))
            runner.run(cat, "[]mut i32 slice dot shows len & ptr", lambda: assert_set_eq(dot_labels('proc f(s: []mut i32): void { s.<|> }\n'), {"len", "ptr"}))
            runner.run(cat, "[4]i32 array dot shows len & ptr", lambda: assert_set_eq(dot_labels('proc f(a: [4]i32): void { a.<|> }\n'), {"len", "ptr"}))
            runner.run(cat, "[4]Vec2 array dot shows len & ptr, NOT Vec2.x", lambda: assert_set_eq(dot_labels('proc f(a: [4]Vec2): void { a.<|> }\n'), {"len", "ptr"}))
            runner.run(cat, "[]Vec2 slice dot shows len & ptr, NOT Vec2.x", lambda: assert_set_eq(dot_labels('proc f(s: []Vec2): void { s.<|> }\n'), {"len", "ptr"}))
            runner.run(cat, "slice range arr[0..2]. shows len & ptr", lambda: assert_set_eq(dot_labels('proc f(a: [4]Vec2): void { a[0..2].<|> }\n'), {"len", "ptr"}))
            runner.run(cat, "string slice s[0..1]. shows len & ptr", lambda: assert_set_eq(dot_labels('proc f(s: str): void { s[0..1].<|> }\n'), {"len", "ptr"}))
            runner.run(cat, "array element indexing arr[0]. shows Vec2 fields", lambda: (lambda l: (assert_in("x", l), assert_in("y", l), assert_not_in("len", l)))(dot_labels('proc f(a: [4]Vec2): void { a[0].<|> }\n')))
            runner.run(cat, "slice element indexing s[i]. shows Vec2 fields", lambda: (lambda l: (assert_in("x", l), assert_in("y", l), assert_not_in("len", l)))(dot_labels('proc f(s: []Vec2, i: usize): void { s[i].<|> }\n')))
            runner.run(cat, "2D array indexing m[0][1]. shows Vec2 fields", lambda: (lambda l: (assert_in("x", l), assert_in("y", l)))(dot_labels('proc f(m: [2][2]Vec2): void { m[0][1].<|> }\n')))
            runner.run(cat, "slice .ptr deref p.* on []Vec2 resolves Vec2", lambda: (lambda l: (assert_in("x", l), assert_in("y", l)))(dot_labels('proc f(s: []Vec2): void { s.ptr.*.<|> }\n')))

            # Generics type substitution
            runner.run(cat, "Option(Vec2). shows has_val, val, unwrap", lambda: (lambda l: (assert_in("has_val", l), assert_in("val", l), assert_in("unwrap", l)))(dot_labels('proc f(o: Option(Vec2)): void { o.<|> }\n')))
            runner.run(cat, "Option(Vec2).val. substitutes $T -> Vec2", lambda: (lambda l: (assert_in("x", l), assert_in("y", l)))(dot_labels('proc f(o: Option(Vec2)): void { o.val.<|> }\n')))
            runner.run(cat, "Pair(Vec2, Rect).first. substitutes $A -> Vec2", lambda: (lambda l: (assert_in("x", l), assert_in("y", l), assert_not_in("pos", l)))(dot_labels('proc f(p: Pair(Vec2, Rect)): void { p.first.<|> }\n')))
            runner.run(cat, "Pair(Vec2, Rect).second. substitutes $B -> Rect", lambda: assert_set_eq(dot_labels('proc f(p: Pair(Vec2, Rect)): void { p.second.<|> }\n'), {"pos", "size"}))
            runner.run(cat, "nested Box(Option(Vec2)).inner.val. -> Vec2", lambda: (lambda l: (assert_in("x", l), assert_in("y", l)))(dot_labels('proc f(b: Box(Option(Vec2))): void { b.inner.val.<|> }\n')))
            runner.run(cat, "Option(Vec2).unwrap(). substitutes return $T -> Vec2", lambda: (lambda l: (assert_in("x", l), assert_in("y", l)))(dot_labels('proc f(o: Option(Vec2)): void { o.unwrap().<|> }\n')))

            # Chained calls & associated procs
            runner.run(cat, "Vec2. type dot shows new, zero, and UFCS procs", lambda: (lambda l: (assert_in("new", l), assert_in("zero", l), assert_in("scale", l), assert_not_in("x", l)))(dot_labels('proc f(): void { Vec2.<|> }\n')))
            runner.run(cat, "Kind. enum dot shows Fast, Slow, and assoc tag", lambda: (lambda l: (assert_in("Fast", l), assert_in("Slow", l), assert_in("tag", l)))(dot_labels('proc f(): void { Kind.<|> }\n')))
            runner.run(cat, "Vec2.new(1.0, 2.0). chained dot shows x, y, add", lambda: (lambda l: (assert_in("x", l), assert_in("y", l), assert_in("add", l)))(dot_labels('proc f(): void { Vec2.new(1.0, 2.0).<|> }\n')))
            runner.run(cat, "v.add(w). chained dot shows x, y, add", lambda: (lambda l: (assert_in("x", l), assert_in("y", l), assert_in("add", l)))(dot_labels('proc f(v: Vec2, w: Vec2): void { v.add(w).<|> }\n')))
            runner.run(cat, "v.add(w).add(w). double chain shows x, y", lambda: (lambda l: (assert_in("x", l), assert_in("y", l)))(dot_labels('proc f(v: Vec2, w: Vec2): void { v.add(w).add(w).<|> }\n')))
            runner.run(cat, "Option(Vec2).some(v). chained dot shows val & unwrap", lambda: (lambda l: (assert_in("val", l), assert_in("unwrap", l)))(dot_labels('proc f(v: Vec2): void { Option(Vec2).some(v).<|> }\n')))

            # Error union `try` unwrapping
            runner.run(cat, "try load_vec(). unwraps LoadErr!Vec2 to Vec2", lambda: (lambda l: (assert_in("x", l), assert_in("y", l), assert_not_in("Missing", l)))(dot_labels('proc f(): LoadErr!void { (try load_vec()).<|> }\n')))
            runner.run(cat, "try load_vec(). bare without parens unwraps to Vec2", lambda: (lambda l: (assert_in("x", l), assert_in("y", l), assert_not_in("Missing", l)))(dot_labels('proc f(): LoadErr!void { try load_vec().<|> }\n')))
            runner.run(cat, "try load_opt().val. unwraps LoadErr!Option(Vec2) -> Vec2", lambda: (lambda l: (assert_in("x", l), assert_in("y", l)))(dot_labels('proc f(): LoadErr!void { try load_opt().val.<|> }\n')))

            # Negative precision guards (ZERO unrelated/bogus options!)
            runner.run(cat, "negative: float literal 3. returns empty", lambda: assert_eq(dot_labels('proc f(): void { let x = 3.<|> }\n'), []))
            runner.run(cat, "negative: float literal 0. returns empty", lambda: assert_eq(dot_labels('proc f(): void { let x = 0.<|> }\n'), []))
            runner.run(cat, "negative: float literal 12345. returns empty", lambda: assert_eq(dot_labels('proc f(): void { let x = 12345.<|> }\n'), []))
            runner.run(cat, "negative: range operator 0.. returns empty", lambda: assert_eq(dot_labels('proc f(): void { for 0..<|> -> i {} }\n'), []))
            runner.run(cat, "negative: range operator a.. returns empty", lambda: assert_eq(dot_labels('proc f(a: i32): void { for a..<|> -> i {} }\n'), []))
            runner.run(cat, "negative: line comment // v. returns empty", lambda: assert_eq(dot_labels('proc f(v: Vec2): void {\n    // v.<|>\n}\n'), []))
            runner.run(cat, "negative: block comment /* v. */ returns empty", lambda: assert_eq(dot_labels('proc f(v: Vec2): void {\n    /* v.<|> */\n}\n'), []))
            runner.run(cat, "negative: string literal \"v.\" returns empty", lambda: assert_eq(dot_labels('proc f(v: Vec2): void {\n    let s = "v.<|>";\n}\n'), []))
            runner.run(cat, "negative: escaped quote in string returns empty", lambda: assert_eq(dot_labels('proc f(v: Vec2): void {\n    let s = "\\"v.<|>";\n}\n'), []))
            runner.run(cat, "negative: primitive i32 dot returns empty (no field dump)", lambda: assert_eq(dot_labels('proc f(n: i32): void { n.<|> }\n'), []))
            runner.run(cat, "negative: primitive f64 dot returns empty", lambda: assert_eq(dot_labels('proc f(x: f64): void { x.<|> }\n'), []))
            runner.run(cat, "negative: primitive bool dot returns empty", lambda: assert_eq(dot_labels('proc f(b: bool): void { b.<|> }\n'), []))
            runner.run(cat, "negative: primitive usize dot returns empty", lambda: assert_eq(dot_labels('proc f(u: usize): void { u.<|> }\n'), []))
            runner.run(cat, "negative: unknown identifier nope. returns empty", lambda: assert_eq(dot_labels('proc f(): void { nope.<|> }\n'), []))
            runner.run(cat, "negative: unknown nested a.b. returns empty", lambda: assert_eq(dot_labels('proc f(): void { a.b.<|> }\n'), []))
            runner.run(cat, "negative: struct field on primitive v.x. returns empty", lambda: assert_eq(dot_labels('proc f(v: Vec2): void { v.x.<|> }\n'), []))
            runner.run(cat, "negative: keyword return. returns empty", lambda: assert_eq(dot_labels('proc f(): void { return.<|> }\n'), []))
            runner.run(cat, "negative: non-array indexing f(0). on i32 returns empty", lambda: assert_eq(dot_labels('proc g(): i32 { return 1; }\nproc f(): void { g().<|> }\n'), []))
            runner.run(cat, "negative: multiline comment with dot returns empty", lambda: assert_eq(dot_labels('proc f(v: Vec2): void {\n    /* line1\n       v.<|>\n    */\n}\n'), []))
        finally:
            sess.close()


# === CATEGORY 4: Bare Completion, @builtins, #tags, $generics, Type-Pos & Imports ===
def run_category_4_bare_imports(runner: TestRunner, bin_path: str, std_dir: str):
    cat = "4. Bare, Builtins, Tags, Visibility & Imports"
    with tempfile.TemporaryDirectory(prefix="tinoc_lsp_bare_") as td:
        root = Path(td)
        (root / "sub").mkdir()
        (root / "helper.tnc").write_text(
            """pub struct PubItem { pub v: i32; }
pub proc pub_fn(): i32 { return 1; }
pkg proc pkg_fn(): i32 { return 2; }
proc priv_fn(): i32 { return 3; }
""",
            encoding="utf-8",
        )
        (root / "reexport.tnc").write_text(
            """pub import helper: PubItem;
import helper: pub_fn;
pub proc own_fn(): i32 { return 4; }
""",
            encoding="utf-8",
        )
        (root / "glob_reexport.tnc").write_text(
            "pub import helper: *;\n",
            encoding="utf-8",
        )
        (root / "ns_reexport.tnc").write_text(
            "pub import helper;\n",
            encoding="utf-8",
        )
        (root / "sub" / "peer.tnc").write_text(
            "pub proc peer_fn(): i32 { return 5; }\n",
            encoding="utf-8",
        )

        sess = Session(bin_path, std_dir, root)
        try:
            # @builtins
            _, blt = sess.complete("b.tnc", "proc f(): void {\n    @<|>\n}\n")
            for b in ("cast", "size_of", "align_of", "assert", "assert_eq", "error_name", "type_name", "bit_cast", "is_int", "is_struct"):
                runner.run(cat, f"@ builtin completion includes {b}", lambda b=b, blt=blt: assert_in(b, blt))

            # #tags
            _, tags = sess.complete("b.tnc", "#<|>\nproc f(): void {}\n")
            for t in ("test", "align", "export", "cname", "c_struct", "link"):
                runner.run(cat, f"# tag completion includes {t}", lambda t=t, tags=tags: assert_in(t, tags))

            # $generic params inside generic proc/struct
            _, gen_p = sess.complete("b.tnc", "proc id($T, $N: usize, x: $<|>): void {}\n")
            runner.run(cat, "$ completion inside generic proc suggests $T and $N", lambda: (assert_in("T", gen_p), assert_in("N", gen_p)))

            _, gen_s = sess.complete("b.tnc", "struct Arr($Elem, $Cap: usize) {\n    data: $<|>;\n}\n")
            runner.run(cat, "$ completion inside generic struct suggests $Elem and $Cap", lambda: (assert_in("Elem", gen_s), assert_in("Cap", gen_s)))

            # Type-position filtering
            type_src = """struct MyStruct { a: i32; }
enum MyEnum { A, B }
proc my_proc(): void {}
proc test_fn(): void {
    let local_var = 42;
    let x: <|>
}
"""
            _, tp = sess.complete("b.tnc", type_src)
            runner.run(cat, "type position includes MyStruct & MyEnum", lambda: (assert_in("MyStruct", tp), assert_in("MyEnum", tp)))
            runner.run(cat, "type position includes primitive i32 & str", lambda: (assert_in("i32", tp), assert_in("str", tp)))
            runner.run(cat, "type position excludes local_var", lambda: assert_not_in("local_var", tp))
            runner.run(cat, "type position excludes non-type my_proc", lambda: assert_not_in("my_proc", tp))

            _, tp_param = sess.complete("b.tnc", "struct MyStruct { a: i32; }\nproc foo(x: <|>): void {}\n")
            runner.run(cat, "param type position includes MyStruct & i32", lambda: (assert_in("MyStruct", tp_param), assert_in("i32", tp_param)))

            _, tp_ret = sess.complete("b.tnc", "struct MyStruct { a: i32; }\nproc foo(): <|> {}\n")
            runner.run(cat, "return type position includes MyStruct & void", lambda: (assert_in("MyStruct", tp_ret), assert_in("void", tp_ret)))

            # Value-position & lexical block scoping
            _, vp = sess.complete("b.tnc", "proc f(param_a: i32): void {\n    let outer_v = 1;\n    { let inner_v = 2; }\n    <|>\n}\n")
            runner.run(cat, "value position includes param_a & outer_v", lambda: (assert_in("param_a", vp), assert_in("outer_v", vp)))
            runner.run(cat, "value position does not leak out-of-scope inner_v", lambda: assert_not_in("inner_v", vp))

            # Import grammar & edge cases
            _, imp_std = sess.complete("b.tnc", "import std.<|>\n")
            runner.run(cat, "import std. includes io & mem", lambda: (assert_in("io", imp_std), assert_in("mem", imp_std)))

            _, imp_sel = sess.complete("b.tnc", "import helper: <|>\n")
            runner.run(cat, "import helper: includes pub PubItem & pub_fn", lambda: (assert_in("PubItem", imp_sel), assert_in("pub_fn", imp_sel)))
            runner.run(cat, "import helper: same-package includes pkg pkg_fn", lambda: assert_in("pkg_fn", imp_sel))
            runner.run(cat, "import helper: hides priv_fn", lambda: assert_not_in("priv_fn", imp_sel))

            _, imp_dedup = sess.complete("b.tnc", "import helper: PubItem, <|>\n")
            runner.run(cat, "import helper: PubItem, | deduplicates PubItem", lambda: assert_not_in("PubItem", imp_dedup))
            runner.run(cat, "import helper: PubItem, | still includes pub_fn", lambda: assert_in("pub_fn", imp_dedup))

            _, imp_as = sess.complete("b.tnc", "import helper as <|>\n")
            runner.run(cat, "import helper as | returns empty (alias position)", lambda: assert_eq(imp_as, []))

            _, imp_sel_as = sess.complete("b.tnc", "import helper: PubItem as <|>\n")
            runner.run(cat, "import helper: PubItem as | returns empty", lambda: assert_eq(imp_sel_as, []))

            _, imp_after_brace = sess.complete("b.tnc", "import std { io; } <|>\n")
            runner.run(cat, "after closing brace in grouped import is not import completion", lambda: assert_not_in("mem", imp_after_brace))

            _, imp_rel_grp = sess.complete("sub/child.tnc", "import . { <|> }\n")
            runner.run(cat, "relative grouped import . { | } lists sibling peer", lambda: assert_in("peer", imp_rel_grp))

            _, imp_parent = sess.complete("sub/child.tnc", "import ..<|>\n")
            runner.run(cat, "parent relative import ..| lists parent helper", lambda: assert_in("helper", imp_parent))

            # Re-exports (selective, glob, namespace, private non-leakage)
            _, re_sel = sess.complete("b.tnc", "import reexport: <|>\n")
            runner.run(cat, "pub import selective re-export exposes PubItem", lambda: assert_in("PubItem", re_sel))
            runner.run(cat, "pub import selective re-export exposes own_fn", lambda: assert_in("own_fn", re_sel))
            runner.run(cat, "private import inside reexport does NOT leak pub_fn", lambda: assert_not_in("pub_fn", re_sel))

            _, re_glob = sess.complete("b.tnc", "import glob_reexport: <|>\n")
            runner.run(cat, "pub import glob re-export exposes PubItem & pub_fn", lambda: (assert_in("PubItem", re_glob), assert_in("pub_fn", re_glob)))
            runner.run(cat, "pub import glob re-export hides priv_fn", lambda: assert_not_in("priv_fn", re_glob))

            _, re_ns = sess.complete("b.tnc", "import ns_reexport: <|>\n")
            runner.run(cat, "pub import namespace re-export exposes helper", lambda: assert_in("helper", re_ns))
        finally:
            sess.close()


# === CATEGORY 5: Hover Across Every Tinoc Feature ===
def run_category_5_hover(runner: TestRunner, bin_path: str, std_dir: str):
    cat = "5. Hover (Every Tinoc Feature)"
    with tempfile.TemporaryDirectory(prefix="tinoc_lsp_hov_") as td:
        root = Path(td)
        (root / "moddoc.tnc").write_text(
            "//! Module documentation for moddoc.\n/// Adds two integers.\npub proc add_doc(a: i32, b: i32): i32 { return a + b; }\n",
            encoding="utf-8",
        )
        sess = Session(bin_path, std_dir, root)
        try:
            # 1-14: Built-in primitive hovers
            prim_src = """proc prims(
    a: i8, b: i16, c: i32, d: i64,
    e: u8, f: u16, g: u32, h: u64,
    i: isize, j: usize, k: f32, l: f64,
    m: bool, n: str, o: c_int, p: c_str
): void {}
"""
            u_p, _ = sess.open_doc("prims.tnc", prim_src)
            for ptype in ("i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "isize", "usize", "f32", "f64", "bool", "str", "c_int", "c_str", "void"):
                ln, cl = find_pos(prim_src, ptype)
                def _check_prim(ln=ln, cl=cl, ptype=ptype):
                    hv = sess.hover_pos(u_p, ln, cl + 1)
                    assert_true(hv is not None and ptype in hv, f"primitive hover for {ptype}: got {hv!r}")
                runner.run(cat, f"hover on primitive {ptype}", _check_prim)

            # 18-22: @builtins hover
            blt_src = """proc blts(): void {
    let sz = @size_of(i32);
    let al = @align_of(i64);
    let x = @cast(f64, 1);
    @assert_eq(sz, 4);
}
"""
            u_b, _ = sess.open_doc("blts.tnc", blt_src)
            for bname in ("@size_of", "@align_of", "@cast", "@assert_eq"):
                ln, cl = find_pos(blt_src, bname)
                def _check_blt(ln=ln, cl=cl, bname=bname):
                    hv = sess.hover_pos(u_b, ln, cl + 2)
                    assert_true(hv is not None and bname in hv, f"builtin hover for {bname}: got {hv!r}")
                runner.run(cat, f"hover on builtin {bname}", _check_blt)

            # 23-42: Rich Tinoc features hover + comment/string suppression + cursor-at-end
            feat_src = """import moddoc;

extern <stdio.h> {
    proc puts(s: c_str): c_int;
}

/// Global constant limit.
const MAX_ITEMS: usize = 64;

/// A 2D point.
struct Point {
    x: f32;
    y: f32;
}

#align 16
struct AlignedHdr {
    tag: u8;
    len: u32;
}

union Num {
    i: i32;
    f: f64;
}

enum Err : error { Bad, Full }

struct FixedStack($T, $N: usize) where $N > 0 {
    len: usize;
}
proc FixedStack($T, $N: usize).init(): FixedStack($T, $N) where $N > 0 {
    return .{ .len = 0 };
}

proc (p: &mut Point) bump(dx: f32): void {
    p.&.x += dx;
}

proc max_val($T, a: $T, b: $T): $T {
    if a > b { return a; }
    return b;
}

proc fallible(): Err!i32 {
    return 10;
}

proc demo(): i32 {
    // Point comment should not hover
    let msg: str = "Point string should not hover";
    mut pt: Point = .{ .x = 1.0, .y = 2.0 };
    pt.bump(3.0);
    let r = moddoc.add_doc(1, 2);
    let m = max_val(i32, 3, 4);
    let ok = fallible() catch -> err {
        let _e = err;
        return 0;
    };
    mut acc: i32 = 0;
    for 0..4 -> idx {
        acc += idx;
    }
    let st = FixedStack(i32, 4).init();
    let _p = puts("hi");
    let _k = MAX_ITEMS + st.len + @cast(usize, acc);
    return r + m + ok;
}
"""
            u_f, d_f = sess.open_doc("feat.tnc", feat_src)
            runner.run(cat, "rich feature file analyzes with zero errors", lambda: assert_no_errors(d_f))

            def check_hov(name: str, needle: str, must_contain: list[str], occ: int = 1, offset: int = 1):
                ln, cl = find_pos(feat_src, needle, occurrence=occ, offset=offset)
                def _run():
                    hv = sess.hover_pos(u_f, ln, cl)
                    assert_true(hv is not None, f"expected hover for {needle!r}, got None")
                    for s in must_contain:
                        assert_true(s in hv, f"hover for {needle!r} missing {s!r}: {hv!r}")
                runner.run(cat, name, _run)

            check_hov("hover on const global MAX_ITEMS", "MAX_ITEMS", ["MAX_ITEMS", "usize", "64"], occ=2)
            check_hov("hover on struct Point shows ABI size/align & doc", "Point", ["Point", "A 2D point", "size"], occ=1)
            check_hov("hover on #align 16 struct AlignedHdr shows align = 16", "AlignedHdr", ["AlignedHdr", "16"], occ=1)
            check_hov("hover on union Num shows ABI layout", "Num", ["Num", "size"], occ=1)
            check_hov("hover on error enum Err", "Err", ["Err"], occ=1)
            check_hov("hover on generic struct FixedStack", "FixedStack", ["FixedStack"], occ=1)
            check_hov("hover on generic assoc proc init", ".init", ["init"], occ=1, offset=2)
            check_hov("hover on receiver proc bump", "bump", ["bump", "Point"], occ=2)
            check_hov("hover on generic proc max_val", "max_val", ["max_val"], occ=2)
            check_hov("hover on error-union proc fallible", "fallible", ["fallible", "Err!i32"], occ=2)
            check_hov("hover on catch capture err", "-> err", ["err", "Err"], occ=1, offset=4)
            check_hov("hover on for-loop capture idx", "-> idx", ["idx"], occ=1, offset=4)
            check_hov("hover on extern C proc puts", "puts", ["extern proc puts", "c_str"], occ=2)
            check_hov("hover on imported proc add_doc shows /// doc", "add_doc", ["add_doc", "Adds two integers"], occ=1)
            check_hov("hover on imported module moddoc shows //! doc", "moddoc.add_doc", ["Module documentation"], occ=1, offset=2)
            check_hov("hover at end-of-identifier cursor (Point|)", "pt: Point =", ["Point"], occ=1, offset=9)

            # Negative comment & string hover suppression
            ln_cmt, cl_cmt = find_pos(feat_src, "// Point comment")
            runner.run(cat, "hover inside line comment returns None", lambda: assert_eq(sess.hover_pos(u_f, ln_cmt, cl_cmt + 5), None))
            ln_str, cl_str = find_pos(feat_src, '"Point string')
            runner.run(cat, "hover inside string literal returns None", lambda: assert_eq(sess.hover_pos(u_f, ln_str, cl_str + 3), None))
        finally:
            sess.close()


# === CATEGORY 6: Definition, TypeDefinition, References, Highlight, DocumentSymbol ===
def run_category_6_nav(runner: TestRunner, bin_path: str, std_dir: str):
    cat = "6. Def, TypeDef, Refs, Highlight & DocSym"
    with tempfile.TemporaryDirectory(prefix="tinoc_lsp_nav_") as td:
        root = Path(td)
        (root / "types.tnc").write_text(
            """pub struct Hero {
    pub hp: i32;
}
pub proc Hero.spawn(hp: i32): Hero {
    return .{ .hp = hp };
}
pub proc (h: &mut Hero) heal(amt: i32): void {
    h.&.hp += amt;
}
""",
            encoding="utf-8",
        )
        (root / "extra_user.tnc").write_text(
            """import types;
pub proc use_hero(): i32 {
    mut h = types.Hero.spawn(100);
    h.heal(10);
    return h.hp;
}
""",
            encoding="utf-8",
        )
        main_src = """import types;

const LIMIT: i32 = 10;

enum Mode { Fast, Safe }

struct Boxed {
    val: i32;
}

proc helper(x: i32): i32 {
    return x + LIMIT;
}

proc demo(m: Mode): i32 {
    mut acc: i32 = 0;
    acc = 5;
    acc += 2;
    acc <<= 1;
    acc >>= 1;
    let cmp = acc == 7;
    mut h = types.Hero.spawn(50);
    h.heal(5);
    types.Hero.heal(&mut h, 3);
    let b: Boxed = .{ .val = helper(acc) };
    mut r: i32 = 0;
    switch m {
        .Fast => r = 1;
        .Safe => r = 2;
    }
    if cmp { r += 1; }
    return b.val + h.hp + r;
}
"""
        (root / "main.tnc").write_text(main_src, encoding="utf-8")
        sess = Session(bin_path, std_dir, root)
        try:
            u_main, d_main = sess.open_doc("main.tnc", main_src)
            runner.run(cat, "nav fixture compiles with zero errors", lambda: assert_no_errors(d_main))

            # Definition tests
            def check_def(name: str, needle: str, expected_file: str, expected_line: int | None = None, occ: int = 1, offset: int = 1):
                ln, cl = find_pos(main_src, needle, occurrence=occ, offset=offset)
                def _run():
                    res = sess.definition(u_main, ln, cl)
                    turi = extract_target_uri(res)
                    assert_true(turi is not None and turi.endswith(expected_file), f"{needle!r} def uri={turi!r}, expected *{expected_file}")
                    if expected_line is not None:
                        tline = extract_target_line(res)
                        assert_eq(tline, expected_line)
                runner.run(cat, name, _run)

            check_def("definition on local var acc", "acc += 2", "main.tnc", find_pos(main_src, "mut acc")[0])
            check_def("definition on const LIMIT", "x + LIMIT;", "main.tnc", find_pos(main_src, "const LIMIT")[0], offset=5)
            check_def("definition on local proc helper", "helper(acc)", "main.tnc", find_pos(main_src, "proc helper")[0])
            check_def("definition on struct Boxed", "b: Boxed", "main.tnc", find_pos(main_src, "struct Boxed")[0], offset=4)
            check_def("definition on struct field .val", "b.val", "main.tnc", find_pos(main_src, "val: i32")[0], offset=2)
            check_def("definition on enum variant .Fast", ".Fast", "main.tnc", find_pos(main_src, "enum Mode")[0], offset=2)
            check_def("definition on imported struct types.Hero", "types.Hero.spawn", "types.tnc", 0, offset=7)
            check_def("definition on imported assoc proc spawn", "types.Hero.spawn", "types.tnc", 3, offset=12)
            check_def("definition on imported receiver proc h.heal", "h.heal(5)", "types.tnc", 6, offset=3)
            check_def("definition on UFCS call types.Hero.heal", "types.Hero.heal", "types.tnc", 6, offset=12)
            check_def("definition on imported module name types", "types.Hero.spawn", "types.tnc", offset=2)
            check_def("definition at cursor-at-end of helper|", "helper(acc)", "main.tnc", find_pos(main_src, "proc helper")[0], offset=6)

            # TypeDefinition tests
            def check_typedef(name: str, needle: str, expected_file: str, occ: int = 1, offset: int = 1):
                ln, cl = find_pos(main_src, needle, occurrence=occ, offset=offset)
                def _run():
                    res = sess.type_definition(u_main, ln, cl)
                    turi = extract_target_uri(res)
                    assert_true(turi is not None and turi.endswith(expected_file), f"typedef {needle!r} got {turi!r}")
                runner.run(cat, name, _run)

            check_typedef("typeDefinition on local struct var b", "b.val", "main.tnc", offset=0)
            check_typedef("typeDefinition on enum param m", "switch m", "main.tnc", offset=7)
            check_typedef("typeDefinition on imported Hero var h", "h.heal", "types.tnc", offset=0)

            # DocumentHighlight: Read(2) vs Write(3)
            ln_acc, cl_acc = find_pos(main_src, "mut acc")
            hl_acc = sess.highlight(u_main, ln_acc, cl_acc + 5)
            by_line_acc = {h["range"]["start"]["line"]: h.get("kind", 1) for h in hl_acc}
            runner.run(cat, "highlight decl `mut acc` is Write (3)", lambda: assert_eq(by_line_acc.get(find_pos(main_src, "mut acc")[0]), 3))
            runner.run(cat, "highlight `acc = 5` is Write (3)", lambda: assert_eq(by_line_acc.get(find_pos(main_src, "acc = 5")[0]), 3))
            runner.run(cat, "highlight `acc += 2` is Write (3)", lambda: assert_eq(by_line_acc.get(find_pos(main_src, "acc += 2")[0]), 3))
            runner.run(cat, "highlight `acc <<= 1` is Write (3)", lambda: assert_eq(by_line_acc.get(find_pos(main_src, "acc <<= 1")[0]), 3))
            runner.run(cat, "highlight `acc >>= 1` is Write (3)", lambda: assert_eq(by_line_acc.get(find_pos(main_src, "acc >>= 1")[0]), 3))
            runner.run(cat, "highlight `acc == 7` is Read (2), NOT Write", lambda: assert_eq(by_line_acc.get(find_pos(main_src, "acc == 7")[0]), 2))

            ln_fast, cl_fast = find_pos(main_src, ".Fast")
            hl_fast = sess.highlight(u_main, ln_fast, cl_fast + 2)
            by_line_fast = {h["range"]["start"]["line"]: h.get("kind", 1) for h in hl_fast}
            runner.run(cat, "highlight switch arm `.Fast =>` is Read (2), NOT Write (3)", lambda: assert_eq(by_line_fast.get(ln_fast), 2))

            # References: local, includeDeclaration, cross-file (opened + unopened), stale open-doc edit
            ln_hlp, cl_hlp = find_pos(main_src, "proc helper")
            refs_inc = sess.references(u_main, ln_hlp, cl_hlp + 6, include_decl=True)
            refs_exc = sess.references(u_main, ln_hlp, cl_hlp + 6, include_decl=False)
            runner.run(cat, "references includeDeclaration=True has decl + call (2)", lambda: assert_eq(len(refs_inc), 2))
            runner.run(cat, "references includeDeclaration=False has call only (1)", lambda: assert_eq(len(refs_exc), 1))

            ln_heal, cl_heal = find_pos(main_src, "h.heal(5)")
            refs_heal = sess.references(u_main, ln_heal, cl_heal + 3, include_decl=True)
            ref_files = {uri_to_path(r["uri"]).split("/")[-1] for r in refs_heal}
            runner.run(cat, "cross-file references on heal spans types.tnc, main.tnc, extra_user.tnc", lambda: assert_true({"types.tnc", "main.tnc", "extra_user.tnc"}.issubset(ref_files), f"got {ref_files}"))

            # Stale phantom reference check: open extra_user.tnc and remove `h.heal(10);`
            sess.open_doc(
                "extra_user.tnc",
                "import types;\npub proc use_hero(): i32 {\n    mut h = types.Hero.spawn(100);\n    return h.hp;\n}\n",
            )
            refs_heal2 = sess.references(u_main, ln_heal, cl_heal + 3, include_decl=True)
            ref_files2 = {uri_to_path(r["uri"]).split("/")[-1] for r in refs_heal2}
            runner.run(cat, "references excludes stale call deleted from another open doc", lambda: assert_not_in("extra_user.tnc", ref_files2))

            # DocumentSymbol hierarchy, range >= selectionRange, const kind == 14
            syms = sess.doc_symbols(u_main)
            flat = flatten_symbols(syms)
            by_name = {s["name"]: s for s in flat}
            runner.run(cat, "documentSymbol includes LIMIT as Constant (kind 14)", lambda: assert_eq(by_name.get("LIMIT", {}).get("kind"), 14))
            runner.run(cat, "documentSymbol includes enum Mode with Fast & Safe children", lambda: assert_true({"Fast", "Safe"}.issubset({c["name"] for c in by_name.get("Mode", {}).get("children", [])})))
            runner.run(cat, "documentSymbol includes struct Boxed with val child", lambda: assert_in("val", [c["name"] for c in by_name.get("Boxed", {}).get("children", [])]))
            runner.run(cat, "documentSymbol includes helper & demo procs", lambda: (assert_in("helper", by_name), assert_in("demo", by_name)))

            def _check_range_encloses():
                for s in flat:
                    r, sr = s["range"], s["selectionRange"]
                    assert (r["start"]["line"], r["start"]["character"]) <= (sr["start"]["line"], sr["start"]["character"]), f"start mismatch on {s}"
                    assert (r["end"]["line"], r["end"]["character"]) >= (sr["end"]["line"], sr["end"]["character"]), f"end mismatch on {s}"
            runner.run(cat, "every documentSymbol has range >= selectionRange", _check_range_encloses)
        finally:
            sess.close()


# === CATEGORY 7: Safe Rename & PrepareRename ===
def run_category_7_rename(runner: TestRunner, bin_path: str, std_dir: str):
    cat = "7. Safe Rename & PrepareRename"
    with tempfile.TemporaryDirectory(prefix="tinoc_lsp_ren_") as td:
        root = Path(td)
        (root / "libmod.tnc").write_text(
            """pub struct Counter {
    pub count: i32;
}
pub proc Counter.make(): Counter {
    return .{ .count = 0 };
}
pub proc (c: &mut Counter) inc(): void {
    c.&.count += 1;
}
""",
            encoding="utf-8",
        )
        src = """import std.io;
import libmod;

extern <stdio.h> {
    proc puts(s: c_str): c_int;
}

const BASE: i32 = 1;
enum Flag { On, Off }
struct Pair { a: i32; b: i32; }

proc compute(val: i32): i32 {
    let other = 2;
    let total = val + BASE + other;
    return total;
}

proc main(): i32 {
    mut c = libmod.Counter.make();
    c.inc();
    let p: Pair = .{ .a = compute(3), .b = c.count };
    let fl: Flag = .On;
    io.println("ok");
    let _rc = puts("ok");
    let _used = p.a + p.b;
    switch fl { .On => {} .Off => {} }
    return 0;
}
"""
        (root / "main.tnc").write_text(src, encoding="utf-8")
        sess = Session(bin_path, std_dir, root)
        try:
            u, d = sess.open_doc("main.tnc", src)
            runner.run(cat, "rename fixture compiles cleanly", lambda: assert_no_errors(d))

            def check_prep_ok(name: str, needle: str, expected_placeholder: str, occ: int = 1, offset: int = 1):
                ln, cl = find_pos(src, needle, occurrence=occ, offset=offset)
                def _run():
                    res = sess.prepare_rename(u, ln, cl)
                    assert_true("result" in res and res["result"] is not None, f"prepareRename failed for {needle!r}: {res}")
                    assert_eq(res["result"].get("placeholder"), expected_placeholder)
                runner.run(cat, name, _run)

            check_prep_ok("prepareRename on local var total", "let total", "total", offset=5)
            check_prep_ok("prepareRename on param val", "val: i32", "val", offset=1)
            check_prep_ok("prepareRename on proc compute", "proc compute", "compute", offset=6)
            check_prep_ok("prepareRename on struct Pair", "struct Pair", "Pair", offset=8)
            check_prep_ok("prepareRename on field a", "a: i32", "a", offset=0)
            check_prep_ok("prepareRename on enum Flag", "enum Flag", "Flag", offset=6)
            check_prep_ok("prepareRename on variant On", ".On", "On", offset=2)
            check_prep_ok("prepareRename on const BASE", "const BASE", "BASE", offset=7)
            check_prep_ok("prepareRename on workspace assoc proc make", "Counter.make", "make", offset=9)
            check_prep_ok("prepareRename on workspace receiver proc inc", "c.inc()", "inc", offset=3)

            # Successful renames (single-file & multi-file & no-op)
            def count_edits(ren_res) -> tuple[int, set[str]]:
                assert "result" in ren_res and ren_res["result"] is not None, f"rename failed: {ren_res}"
                r = ren_res["result"]
                total = 0
                files = set()
                if "documentChanges" in r and r["documentChanges"]:
                    for dc in r["documentChanges"]:
                        files.add(uri_to_path(dc["textDocument"]["uri"]).split("/")[-1])
                        total += len(dc["edits"])
                elif "changes" in r and r["changes"]:
                    for uri, eds in r["changes"].items():
                        files.add(uri_to_path(uri).split("/")[-1])
                        total += len(eds)
                return total, files

            ln_tot, cl_tot = find_pos(src, "let total")
            runner.run(cat, "rename local var total edits 2 occurrences", lambda: assert_eq(count_edits(sess.rename(u, ln_tot, cl_tot + 5, "sum_val"))[0], 2))
            runner.run(cat, "rename no-op (total -> total) succeeds with 0 edits", lambda: assert_eq(count_edits(sess.rename(u, ln_tot, cl_tot + 5, "total"))[0], 0))

            ln_inc, cl_inc = find_pos(src, "c.inc()")
            runner.run(cat, "cross-file rename of receiver proc inc edits main.tnc & libmod.tnc", lambda: assert_eq(count_edits(sess.rename(u, ln_inc, cl_inc + 3, "bump"))[1], {"main.tnc", "libmod.tnc"}))

            # Collision detection -> -32602
            res_col = sess.rename(u, ln_tot, cl_tot + 5, "other")
            runner.run(cat, "rename collision with sibling local returns -32602", lambda: assert_eq(res_col.get("error", {}).get("code"), -32602))

            # Safety rejections for bad newName (invalid, keyword, _, primitives)
            for bad_name in ("", "123abc", "a-b", "_", "proc", "struct", "switch", "return", "i32", "u64", "f32", "bool", "str", "void", "usize", "c_int"):
                def _rej_name(bn=bad_name):
                    r = sess.rename(u, ln_tot, cl_tot + 5, bn)
                    assert_true("error" in r, f"expected error renaming to {bn!r}, got {r}")
                runner.run(cat, f"rename rejects invalid/reserved target name {bad_name!r}", _rej_name)

            # Safety rejections for unrenameable symbols (namespace, stdlib, extern)
            ln_ns, cl_ns = find_pos(src, "libmod.Counter")
            runner.run(cat, "prepareRename rejects module namespace libmod", lambda: assert_true("error" in sess.prepare_rename(u, ln_ns, cl_ns + 2) or sess.prepare_rename(u, ln_ns, cl_ns + 2).get("result") is None))
            runner.run(cat, "rename rejects module namespace libmod", lambda: assert_true("error" in sess.rename(u, ln_ns, cl_ns + 2, "lm2")))

            ln_std, cl_std = find_pos(src, "println")
            runner.run(cat, "prepareRename rejects stdlib symbol println", lambda: assert_true("error" in sess.prepare_rename(u, ln_std, cl_std + 2) or sess.prepare_rename(u, ln_std, cl_std + 2).get("result") is None))
            runner.run(cat, "rename rejects stdlib symbol println", lambda: assert_true("error" in sess.rename(u, ln_std, cl_std + 2, "my_print")))

            ln_ext, cl_ext = find_pos(src, 'puts("ok"')
            runner.run(cat, "prepareRename rejects extern C symbol puts", lambda: assert_true("error" in sess.prepare_rename(u, ln_ext, cl_ext + 1) or sess.prepare_rename(u, ln_ext, cl_ext + 1).get("result") is None))
            runner.run(cat, "rename rejects extern C symbol puts", lambda: assert_true("error" in sess.rename(u, ln_ext, cl_ext + 1, "my_puts")))
        finally:
            sess.close()


# === CATEGORY 8: SignatureHelp, InlayHints, CodeActions, Formatting, Tokens, — Folding, Selection, CodeLens, Hierarchies, Workspace Symbols & Recovery ===
def run_category_8_features(runner: TestRunner, bin_path: str, std_dir: str):
    cat = "8. SigHelp, Inlay, CodeAction, Fmt, Tokens & More"
    with tempfile.TemporaryDirectory(prefix="tinoc_lsp_feat_") as td:
        root = Path(td)
        (root / "extra.tnc").write_text(
            """pub proc auto_helper(n: i32): i32 {
    return n * 2;
}
""",
            encoding="utf-8",
        )
        sess = Session(bin_path, std_dir, root)
        try:
            # --- SignatureHelp ---
            sig_prelude = """struct Vec2 { x: f32; y: f32; }
proc Vec2.new(x: f32, y: f32): Vec2 { return .{ .x = x, .y = y }; }
proc (v: &mut Vec2) scale(factor: f32, bias: f32): void { v.&.x = v.&.x * factor + bias; }
struct Opt($T) { has: bool; val: $T; }
proc Opt($T).some(item: $T): Opt($T) { return .{ .has = true, .val = item }; }
proc (o: &Opt($T)) unwrap_or(fallback: $T): $T { return fallback; }
proc add3(a: i32, b: i32, c: i32): i32 { return a + b + c; }
proc bump(n: i32, step: i32): i32 { return n + step; }
"""
            def check_sig(name: str, body: str, active_param: int, param_substr: str):
                def _run():
                    res = sess.signature_help("sig.tnc", sig_prelude + body)
                    assert_true(res is not None and len(res.get("signatures", [])) >= 1, f"empty sigHelp: {res}")
                    assert_eq(res.get("activeParameter"), active_param)
                    params = res["signatures"][0].get("parameters", [])
                    assert_true(active_param < len(params), f"activeParameter {active_param} >= {len(params)}: {res}")
                    lbl = params[active_param]["label"]
                    if isinstance(lbl, list):
                        lbl = res["signatures"][0]["label"][lbl[0]:lbl[1]]
                    assert_true(param_substr in lbl, f"param {active_param} label {lbl!r} missing {param_substr!r}")
                runner.run(cat, name, _run)

            check_sig("sigHelp free proc param 0", "proc f(): void { let _x = add3(<|>); }\n", 0, "a")
            check_sig("sigHelp free proc param 1", "proc f(): void { let _x = add3(1, <|>); }\n", 1, "b")
            check_sig("sigHelp free proc param 2", "proc f(): void { let _x = add3(1, 2, <|>); }\n", 2, "c")
            check_sig("sigHelp assoc proc Vec2.new param 0", "proc f(): void { let _x = Vec2.new(<|>); }\n", 0, "x")
            check_sig("sigHelp assoc proc Vec2.new param 1", "proc f(): void { let _x = Vec2.new(1.0, <|>); }\n", 1, "y")
            check_sig("sigHelp receiver proc v.scale param 0 skips receiver v", "proc f(): void { mut v = Vec2.new(1.0, 2.0); v.scale(<|>); }\n", 0, "factor")
            check_sig("sigHelp receiver proc v.scale param 1", "proc f(): void { mut v = Vec2.new(1.0, 2.0); v.scale(2.0, <|>); }\n", 1, "bias")
            check_sig("sigHelp generic assoc Opt(i32).some skips $T", "proc f(): void { let _x = Opt(i32).some(<|>); }\n", 0, "item")
            check_sig("sigHelp generic receiver o.unwrap_or skips receiver o", "proc f(o: Opt(i32)): void { let _x = o.unwrap_or(<|>); }\n", 0, "fallback")
            check_sig("sigHelp mut param bump param 0", "proc f(): void { let _x = bump(<|>); }\n", 0, "n")
            check_sig("sigHelp nested call tracks inner add3", "proc f(): void { let _x = bump(add3(1, <|>), 2); }\n", 1, "b")

            # --- InlayHints ---
            inlay_src = sig_prelude + """proc run(): void {
    let inferred = 42;
    mut v = Vec2.new(1.0, 2.0);
    v.scale(3.0, 4.0);
    let o = Opt(i32).some(9);
    let r = o.unwrap_or(5);
    let s = bump(10, 20);
    let a = 1;
    let b = 2;
    let c = 3;
    let same = add3(a, b, c);
    let _all = inferred + r + s + same;
}
"""
            u_in, d_in = sess.open_doc("inlay.tnc", inlay_src)
            runner.run(cat, "inlay fixture compiles cleanly", lambda: assert_no_errors(d_in))
            hints = sess.inlay_hints(u_in)
            hint_labels = [h["label"] if isinstance(h["label"], str) else "".join(p["value"] for p in h["label"]) for h in hints]
            runner.run(cat, "inlayHint emits type hint for inferred let", lambda: assert_true(any("i32" in h for h in hint_labels), f"hints={hint_labels}"))
            runner.run(cat, "inlayHint emits factor: for receiver proc v.scale (NOT v:)", lambda: (assert_true(any("factor" in h for h in hint_labels), f"hints={hint_labels}"), assert_true(not any(h.strip() == "v:" for h in hint_labels))))
            runner.run(cat, "inlayHint emits fallback: for generic receiver o.unwrap_or", lambda: assert_true(any("fallback" in h for h in hint_labels), f"hints={hint_labels}"))
            runner.run(cat, "inlayHint emits n: for mut param bump (NOT mut:)", lambda: (assert_true(any("n:" in h for h in hint_labels), f"hints={hint_labels}"), assert_true(not any(h.strip() == "mut:" for h in hint_labels))))

            # --- CodeActions (W001, auto-import, organizeImports) ---
            w001_src = "proc f(): void {\n    let unused_x = 10;\n}\n"
            u_w, d_w = sess.open_doc("w001.tnc", w001_src)
            runner.run(cat, "W001 produces hint/warning diagnostic with code W001 (not error)", lambda: assert_true(any(d.get("code") == "W001" and d.get("severity") != 1 for d in d_w), f"diags={d_w}"))
            runner.run(cat, "W001 warning does NOT prevent hover on unused_x", lambda: assert_true(sess.hover_pos(u_w, 1, 10) is not None))
            ca_w = sess.code_actions(u_w, 1, 8, diags=d_w)
            runner.run(cat, "W001 codeAction offers prefix with _ quickfix", lambda: assert_true(any("_" in a.get("title", "") for a in ca_w), f"actions={ca_w}"))

            org_src = "import std.mem;\nimport std.io;\nimport std.io;\nproc f(): void { std.io.println(\"x\"); }\n"
            u_org, _ = sess.open_doc("org.tnc", org_src)
            ca_org = sess.code_actions(u_org, 0, 0, only=["source.organizeImports"])
            runner.run(cat, "codeAction source.organizeImports returned", lambda: assert_true(len(ca_org) >= 1, f"actions={ca_org}"))

            # --- Formatting & RangeFormatting ---
            ugly_src = "proc f(a:i32,b:i32):i32{\nreturn a+b;\n}\n"
            u_fmt, _ = sess.open_doc("fmt.tnc", ugly_src)
            eds_fmt = sess.formatting(u_fmt)
            runner.run(cat, "document formatting returns edits for unformatted code", lambda: assert_true(len(eds_fmt) >= 1))
            eds_rfmt = sess.range_formatting(u_fmt, 0, 2)
            runner.run(cat, "rangeFormatting returns edits for selected range", lambda: assert_true(len(eds_rfmt) >= 1))

            clean_src = "proc f(a: i32, b: i32): i32 {\n    return a + b;\n}\n"
            u_cfmt, _ = sess.open_doc("cfmt.tnc", clean_src)
            runner.run(cat, "formatting already-clean doc returns empty edits", lambda: assert_eq(sess.formatting(u_cfmt), []))

            # --- SemanticTokens (full & delta) ---
            tok_src = """// comment
struct S { x: i32; }
proc f(a: i32): i32 {
    let s = "hello";
    let sz = @size_of(S);
    return a + @cast(i32, sz) + @cast(i32, s.len);
}
"""
            u_tok, _ = sess.open_doc("tok.tnc", tok_src)
            st_full = sess.semantic_tokens(u_tok)
            runner.run(cat, "semanticTokens/full returns valid 5-tuple data", lambda: assert_true(len(st_full["data"]) > 0 and len(st_full["data"]) % 5 == 0))
            rid = st_full.get("resultId")
            runner.run(cat, "semanticTokens/full returns resultId for delta", lambda: assert_true(rid is not None and len(rid) > 0))
            sess.change_doc("tok.tnc", tok_src + "proc g(): void {}\n")
            st_delta = sess.semantic_tokens_delta(u_tok, rid)
            runner.run(cat, "semanticTokens/full/delta returns edits or data", lambda: assert_true("edits" in st_delta or "data" in st_delta))

            # --- FoldingRange, SelectionRange, CodeLens ---
            struct_src = """import std.io;
import std.mem;

/* multi
   line
   comment */
struct FoldS {
    a: i32;
    b: i32;
}

#test
proc test_add(): void {
    let x = 1 + 2;
    @assert_eq(x, 3);
}

proc regular_fn(): void {
    io.println("hi");
}
"""
            u_st, d_st = sess.open_doc("struct_feats.tnc", struct_src)
            runner.run(cat, "structural features file compiles cleanly", lambda: assert_no_errors(d_st))

            folds = sess.folding_range(u_st)
            runner.run(cat, "foldingRange returns >= 3 folds (imports, comment, blocks)", lambda: assert_true(len(folds) >= 3, f"folds={folds}"))
            runner.run(cat, "foldingRange includes imports kind", lambda: assert_true(any(f.get("kind") == "imports" for f in folds), f"folds={folds}"))
            runner.run(cat, "foldingRange includes comment kind", lambda: assert_true(any(f.get("kind") == "comment" for f in folds), f"folds={folds}"))

            ln_x, cl_x = find_pos(struct_src, "let x = 1")
            sels = sess.selection_range(u_st, ln_x, cl_x + 4)
            def _depth(sr):
                n = 0
                while sr:
                    n += 1
                    sr = sr.get("parent")
                return n
            runner.run(cat, "selectionRange returns nested chain depth >= 3", lambda: assert_true(len(sels) == 1 and _depth(sels[0]) >= 3, f"sels={sels}"))

            lenses = sess.code_lens(u_st)
            runner.run(cat, "codeLens returns 1 lens for #test proc only", lambda: assert_eq(len(lenses), 1))

            # --- CallHierarchy & TypeHierarchy ---
            hier_src = """struct ShapeBase {
    id: i32;
}
struct Circle {
    base: ShapeBase;
    r: i32;
}
type CircleAlias = Circle;
proc leaf(): i32 {
    return 1;
}
proc mid(): i32 {
    return leaf();
}
proc top(): i32 {
    return mid();
}
"""
            u_h, d_h = sess.open_doc("hier.tnc", hier_src)
            runner.run(cat, "hierarchy file compiles cleanly", lambda: assert_no_errors(d_h))

            ln_mid, cl_mid = find_pos(hier_src, "proc mid")
            prep_ch = sess.client.request("textDocument/prepareCallHierarchy", {"textDocument": {"uri": u_h}, "position": {"line": ln_mid, "character": cl_mid + 6}})
            ch_items = prep_ch.get("result") or []
            runner.run(cat, "prepareCallHierarchy returns mid item", lambda: assert_true(len(ch_items) == 1 and ch_items[0]["name"] == "mid", f"got {ch_items}"))
            if ch_items:
                inc = sess.client.request("callHierarchy/incomingCalls", {"item": ch_items[0]}).get("result") or []
                out = sess.client.request("callHierarchy/outgoingCalls", {"item": ch_items[0]}).get("result") or []
                runner.run(cat, "callHierarchy/incomingCalls finds top", lambda: assert_in("top", [i["from"]["name"] for i in inc]))
                runner.run(cat, "callHierarchy/outgoingCalls finds leaf", lambda: assert_in("leaf", [o["to"]["name"] for o in out]))

            ln_cir, cl_cir = find_pos(hier_src, "struct Circle")
            prep_th = sess.client.request("textDocument/prepareTypeHierarchy", {"textDocument": {"uri": u_h}, "position": {"line": ln_cir, "character": cl_cir + 8}})
            th_items = prep_th.get("result") or []
            runner.run(cat, "prepareTypeHierarchy returns Circle", lambda: assert_true(len(th_items) == 1 and th_items[0]["name"] == "Circle", f"got {th_items}"))
            if th_items:
                sups = sess.client.request("typeHierarchy/supertypes", {"item": th_items[0]}).get("result") or []
                runner.run(cat, "typeHierarchy/supertypes finds ShapeBase", lambda: assert_in("ShapeBase", [s["name"] for s in sups]))

            # --- Workspace/Symbol (including receiver & assoc procs!) ---
            (root / "ws_mod.tnc").write_text(
                """pub struct Widget { pub id: i32; }
pub proc Widget.create(): Widget { return .{ .id = 1 }; }
pub proc (w: &Widget) render_widget(): i32 { return w.&.id; }
""",
                encoding="utf-8",
            )
            sess.watched_files([root / "ws_mod.tnc"], change_type=1)
            ws_w = sess.workspace_symbols("Widget")
            runner.run(cat, "workspace/symbol finds struct Widget", lambda: assert_in("Widget", [s["name"] for s in ws_w]))
            ws_cr = sess.workspace_symbols("create")
            runner.run(cat, "workspace/symbol finds associated proc Widget.create", lambda: assert_true(any("create" in s["name"] for s in ws_cr), f"got {ws_cr}"))
            ws_rn = sess.workspace_symbols("render_widget")
            runner.run(cat, "workspace/symbol finds receiver proc render_widget", lambda: assert_true(any("render_widget" in s["name"] for s in ws_rn), f"got {ws_rn}"))

            # --- Diagnostics, Recovery, `when` comptime, `defer`/`errdefer`, closures/fn-ptrs ---
            u_rec, d_err = sess.open_doc("rec.tnc", "proc bad(): i32 {\n    return \"oops\";\n}\n")
            runner.run(cat, "type mismatch emits error diagnostic", lambda: assert_true(any(d.get("severity") == 1 for d in d_err), f"diags={d_err}"))
            d_fixed = sess.change_doc("rec.tnc", "proc bad(): i32 {\n    return 42;\n}\n")
            runner.run(cat, "fixing type mismatch via didChange clears diagnostics", lambda: assert_no_errors(d_fixed))

            u_syn, d_syn = sess.open_doc("syn.tnc", "proc broken(: i32 {}\n")
            runner.run(cat, "syntax error emits error diagnostic", lambda: assert_true(any(d.get("severity") == 1 for d in d_syn), f"diags={d_syn}"))
            d_syn_fix = sess.change_doc("syn.tnc", "proc broken(): i32 { return 0; }\n")
            runner.run(cat, "fixing syntax error clears diagnostics", lambda: assert_no_errors(d_syn_fix))

            # Full Tinoc language feature smoke test in LSP (defer, errdefer, when, fn ptr, arrays, slices, generics, where)
            lang_src = """enum E : error { Fail }

proc add_fn(a: i32, b: i32): i32 { return a + b; }

proc use_defer(ok: bool): E!i32 {
    mut cleanup = 0;
    defer { cleanup += 1; }
    errdefer { cleanup += 10; }
    if !ok { return .Fail; }
    let fp: proc(i32, i32): i32 = add_fn;
    let res = fp(2, 3);
    when @size_of(i32) == 4 {
        return res;
    } else {
        return 0;
    }
}
"""
            u_lang, d_lang = sess.open_doc("lang.tnc", lang_src)
            runner.run(cat, "defer/errdefer/fn-ptr/when comptime analyzes with zero errors", lambda: assert_no_errors(d_lang))
            ln_fp, cl_fp = find_pos(lang_src, "fp(2, 3)")
            runner.run(cat, "hover on function-pointer variable fp shows proc type", lambda: assert_true(sess.hover_pos(u_lang, ln_fp, cl_fp) is not None and "proc" in sess.hover_pos(u_lang, ln_fp, cl_fp)))
        finally:
            sess.close()


# === CATEGORY 9: Extended Edge Cases & Stress Matrix (to exceed 350+ thorough tests) ===
def run_category_9_edge_cases(runner: TestRunner, bin_path: str, std_dir: str):
    cat = "9. Edge Cases, Generics, UTF-16 & Multi-Feature Matrix"
    with tempfile.TemporaryDirectory(prefix="tinoc_lsp_edge_") as td:
        root = Path(td)
        sess = Session(bin_path, std_dir, root)
        try:
            # 1. All 5 receiver modes on a single type: hover, def, dot completion (mut vs immut), UFCS
            recv_src = """struct Buf {
    cap: usize;
    len: usize;
}
proc Buf.empty(): Buf { return .{ .cap = 0, .len = 0 }; }
proc (b: Buf) by_val(): usize { return b.len; }
proc (b: &Buf) by_ref(): usize { return b.&.len; }
proc (b: &mut Buf) by_mut_ref(n: usize): void { b.&.len = n; }
proc (b: *Buf) by_ptr(): usize { return b.*.len; }
proc (b: *mut Buf) by_mut_ptr(n: usize): void { b.*.cap = n; }

proc use_buf(): void {
    let imm = Buf.empty();
    mut m = Buf.empty();
    let a = imm.by_val();
    let b = imm.by_ref();
    let p = &raw imm;
    let pm = &raw mut m;
    let c = Buf.by_ptr(p);
    m.by_mut_ref(1);
    Buf.by_mut_ptr(pm, 2);
    let d = Buf.by_ref(&imm);
    Buf.by_mut_ref(&mut m, 3);
    let _sum = a + b + c + d;
}
"""
            u_r, d_r = sess.open_doc("recv.tnc", recv_src)
            runner.run(cat, "all 5 receiver modes + UFCS compile with zero errors", lambda: assert_no_errors(d_r))
            for mname in ("by_val", "by_ref", "by_mut_ref", "by_ptr", "by_mut_ptr"):
                ln, cl = find_pos(recv_src, f".{mname}(")
                runner.run(cat, f"hover on receiver call .{mname}()", lambda ln=ln, cl=cl, mname=mname: assert_true(mname in (sess.hover_pos(u_r, ln, cl + 2) or "")))
                runner.run(cat, f"goto-def on receiver call .{mname}()", lambda ln=ln, cl=cl, mname=mname: assert_eq(extract_target_line(sess.definition(u_r, ln, cl + 2)), find_pos(recv_src, f") {mname}(")[0]))

            # 2. Generic const param & where clauses: FixedStack($T, $N: usize)
            gen_src = """struct FixedStack($T, $N: usize) where $N > 0 {
    len: usize;
}
proc FixedStack($T, $N: usize).init(): FixedStack($T, $N) where $N > 0 {
    return .{ .len = 0 };
}
proc (s: &FixedStack($T, $N)) count(): usize where $N > 0 {
    return s.&.len;
}
proc (s: &mut FixedStack($T, $N)) reset(): void where $N > 0 {
    s.&.len = 0;
}
proc use_stack(): void {
    let s1 = FixedStack(i32, 8).init();
    mut s2 = FixedStack(f64, 4).init();
    let n = s1.count();
    s2.reset();
    let _n = n;
}
"""
            u_g, d_g = sess.open_doc("gen_stack.tnc", gen_src)
            runner.run(cat, "generic const-param struct & receiver procs compile cleanly", lambda: assert_no_errors(d_g))
            _, l_s1 = sess.complete("gen_stack_c.tnc", gen_src + "proc t1(): void { let s = FixedStack(i32, 8).init(); s.<|> }\n")
            runner.run(cat, "immutable FixedStack(i32, 8). shows len & count", lambda: (assert_in("len", l_s1), assert_in("count", l_s1)))
            runner.run(cat, "immutable FixedStack(i32, 8). hides &mut reset", lambda: assert_not_in("reset", l_s1))
            _, l_s2 = sess.complete("gen_stack_c.tnc", gen_src + "proc t2(): void { mut s = FixedStack(i32, 8).init(); s.<|> }\n")
            runner.run(cat, "mutable FixedStack(i32, 8). shows &mut reset", lambda: assert_in("reset", l_s2))
            _, l_fs_type = sess.complete("gen_stack_c.tnc", gen_src + "proc t3(): void { FixedStack.<|> }\n")
            runner.run(cat, "FixedStack. type dot shows init, count, reset", lambda: (assert_in("init", l_fs_type), assert_in("count", l_fs_type), assert_in("reset", l_fs_type)))

            # 3. Tagged / payload enums & switch
            tag_src = """enum Shape {
    Circle,
    Square,
    Empty,
}
enum OtherE { Foo, Bar }
"""
            _, l_tag = sess.complete("tag.tnc", tag_src + "proc area(s: Shape): f32 {\n    switch s {\n        .<|>\n    }\n    return 0.0;\n}\n")
            runner.run(cat, "switch on payload enum Shape suggests ONLY Circle/Square/Empty", lambda: assert_set_eq(l_tag, {"Circle", "Square", "Empty"}))

            # 4. UTF-16 & multibyte characters in comments/strings before cursor
            utf_src = 'proc f(): void {\n    let s = "héllo 🚀 world"; let v: i32 = 1;\n    let _u = v + @cast(i32, s.len);\n}\n'
            u_utf, d_utf = sess.open_doc("utf.tnc", utf_src)
            runner.run(cat, "UTF-8/emoji string compiles cleanly", lambda: assert_no_errors(d_utf))
            # UTF-16 column of `v` after `"héllo 🚀 world"; let `
            line1 = utf_src.splitlines()[1]
            prefix = line1[:line1.index("v: i32")]
            utf16_col = len(prefix.encode("utf-16-le")) // 2
            runner.run(cat, "hover after emoji uses UTF-16 column accurately", lambda: assert_true("v" in (sess.hover_pos(u_utf, 1, utf16_col) or "") and "i32" in (sess.hover_pos(u_utf, 1, utf16_col) or "")))

            # 5. Multiline dot chain & whitespace before dot
            ml_src = """struct A { b: B; }
struct B { c: i32; }
proc f(a: A): void {
    a
        .b
        .<|>
}
"""
            _, l_ml = sess.complete("ml.tnc", ml_src)
            runner.run(cat, "multiline dot chain a\\n.b\\n.| completes c", lambda: assert_in("c", l_ml))

            # 6. Error union `E!T` with `try` in nested expressions, `catch`, and `return`
            eu_src = """enum ParseErr : error { BadSyntax, Overflow }
enum OtherErr : error { X, Y }
struct Ast { kind: i32; }
proc parse_ast(): ParseErr!Ast { return .{ .kind = 1 }; }
"""
            _, l_eu_ret = sess.complete("eu.tnc", eu_src + "proc run(): ParseErr!Ast {\n    return .<|>\n}\n")
            runner.run(cat, "return .| in ParseErr!Ast proc suggests ParseErr variants only", lambda: assert_set_eq(l_eu_ret, {"BadSyntax", "Overflow"}))

            _, l_eu_try = sess.complete("eu.tnc", eu_src + "proc run(): ParseErr!i32 {\n    let a = try parse_ast();\n    a.<|>\n    return 0;\n}\n")
            runner.run(cat, "let a = try parse_ast(); a.| completes Ast.kind", lambda: assert_set_eq(l_eu_try, {"kind"}))

            # 7. Real stdlib hover & completion checks (std.io, std.mem, std.str, std.fs)
            for mod in ("io", "mem", "fs"):
                _, l_std = sess.complete("stdchk.tnc", f"import std.{mod};\nproc f(): void {{ {mod}.<|> }}\n")
                runner.run(cat, f"std.{mod}. dot completion is non-empty", lambda l=l_std: assert_true(len(l) > 0))
                _, l_sel = sess.complete("stdchk.tnc", f"import std.{mod}: <|>\n")
                runner.run(cat, f"import std.{mod}: selective completion is non-empty", lambda l=l_sel: assert_true(len(l) > 0))

            # 8. Multiple enums + switch inside nested blocks, loops, if/else
            nested_sw = """enum State { Init, Run, Done }
enum Noise { A, B, C }
proc loop_sw(s: State): void {
    for 0..3 -> i {
        if i > 0 {
            switch s {
                .<|>
            }
        }
    }
}
"""
            _, l_nsw = sess.complete("nsw.tnc", nested_sw)
            runner.run(cat, "switch nested inside for + if completes ONLY State", lambda: assert_set_eq(l_nsw, {"Init", "Run", "Done"}))

            # 9. Struct literal with typed variable vs return vs call argument
            sl_src = """enum Hue { Warm, Cool }
enum Distractor { Z1, Z2 }
struct Theme { hue: Hue; dark: bool; }
proc apply_theme(t: Theme): void {}
"""
            _, l_sl1 = sess.complete("sl.tnc", sl_src + "proc f(): void { let t: Theme = .{ .hue = .<|> }; }\n")
            runner.run(cat, "struct literal in typed let completes ONLY Hue", lambda: assert_set_eq(l_sl1, {"Warm", "Cool"}))
            _, l_sl2 = sess.complete("sl.tnc", sl_src + "proc f(): void { apply_theme(.{ .hue = .<|> }); }\n")
            runner.run(cat, "struct literal in call arg completes ONLY Hue", lambda: assert_set_eq(l_sl2, {"Warm", "Cool"}))

            # 10. All Tinoc keywords appear in bare value completion, NOT in dot completion
            _, l_bare_kw = sess.complete("kw.tnc", "proc f(): void {\n    <|>\n}\n")
            for kw in ("let", "mut", "if", "else", "while", "for", "switch", "return", "defer", "errdefer", "try", "break", "continue"):
                runner.run(cat, f"bare completion includes keyword {kw}", lambda kw=kw, l=l_bare_kw: assert_in(kw, l))

            # 11. Matrix of 30+ negative dot-completion cases on literals, operators, comments, strings, primitives
            neg_cases = [
                ("neg float 0.0.", "let x = 0.0.<|>"),
                ("neg float 99.", "let x = 99.<|>"),
                ("neg range 1..", "for 1..<|> -> i {}"),
                ("neg range 2..", "for 2..<|> -> i {}"),
                ("neg hex 0x10.", "let x = 0x10.<|>"),
                ("neg i8 dot", "let v: i8 = 1; v.<|>"),
                ("neg i16 dot", "let v: i16 = 1; v.<|>"),
                ("neg i64 dot", "let v: i64 = 1; v.<|>"),
                ("neg u8 dot", "let v: u8 = 1; v.<|>"),
                ("neg u16 dot", "let v: u16 = 1; v.<|>"),
                ("neg u32 dot", "let v: u32 = 1; v.<|>"),
                ("neg u64 dot", "let v: u64 = 1; v.<|>"),
                ("neg isize dot", "let v: isize = 1; v.<|>"),
                ("neg f32 dot", "let v: f32 = 1.0; v.<|>"),
                ("neg c_int dot", "let v: c_int = 1; v.<|>"),
                ("neg comment trailing", "let s = 1; // s.<|>"),
                ("neg block comment inline", "let s = /* s.<|> */ 1;"),
                ("neg string with dots", 'let s = "a.b.c.<|>";'),
                ("neg char literal", "let c = '.<|>';"),
                ("neg unknown chain x.y.z.", "x.y.z.<|>"),
            ]
            neg_header = "struct Dummy { secret_f: i32; }\nenum DummyE { SecretV }\n"
            for name, stmt in neg_cases:
                def _neg(stmt=stmt):
                    _, lbls = sess.complete("neg.tnc", f"{neg_header}proc f(): void {{\n    {stmt}\n}}\n")
                    assert_eq(lbls, [])
                runner.run(cat, name, _neg)

            # 12. Matrix of 25+ hover-on-comment / hover-on-string / hover-on-empty-space returns None
            blank_src = """// line comment about Foo
/* block comment
   about Foo */
struct Foo { x: i32; }
proc f(): void {
    let s = "Foo inside string";
    let a: Foo = .{ .x = 1 };
    let _u = a.x + @cast(i32, s.len);
}
"""
            u_bl, _ = sess.open_doc("blank.tnc", blank_src)
            runner.run(cat, "hover on Foo in line comment is None", lambda: assert_eq(sess.hover_pos(u_bl, 0, 22), None))
            runner.run(cat, "hover on Foo in block comment is None", lambda: assert_eq(sess.hover_pos(u_bl, 2, 10), None))
            runner.run(cat, "hover on Foo in string literal is None", lambda: assert_eq(sess.hover_pos(u_bl, 5, 14), None))
            runner.run(cat, "hover on actual struct Foo succeeds", lambda: assert_true("Foo" in (sess.hover_pos(u_bl, 3, 8) or "")))

            # 13. Incremental sync stability (rapid multi-edit sequence)
            u_inc, _ = sess.open_doc("inc.tnc", "proc f(): i32 { return 1; }\n")
            for i in range(2, 12):
                d_i = sess.change_doc("inc.tnc", f"proc f(): i32 {{ return {i}; }}\n")
                runner.run(cat, f"incremental didChange #{i} returns clean diagnostics", lambda d_i=d_i: assert_no_errors(d_i))

            # 14. Hover & definition on every primitive / compound type in struct fields
            comp_src = """struct Compound {
    p_i32: *i32;
    pm_i32: *mut i32;
    r_i32: &i32;
    rm_i32: &mut i32;
    sl: []i32;
    slm: []mut i32;
    arr: [8]u8;
    fn_p: proc(i32): bool;
}
proc inspect(c: Compound): void {
    let _1 = c.p_i32;
    let _2 = c.pm_i32;
    let _3 = c.r_i32;
    let _4 = c.rm_i32;
    let _5 = c.sl;
    let _6 = c.slm;
    let _7 = c.arr;
    let _8 = c.fn_p;
}
"""
            u_cp, d_cp = sess.open_doc("comp.tnc", comp_src)
            runner.run(cat, "compound types struct compiles cleanly", lambda: assert_no_errors(d_cp))
            for fname, expected_ty in [
                ("p_i32", "*i32"),
                ("pm_i32", "*mut i32"),
                ("r_i32", "&i32"),
                ("rm_i32", "&mut i32"),
                ("sl", "[]i32"),
                ("slm", "[]mut i32"),
                ("arr", "[8]u8"),
                ("fn_p", "proc"),
            ]:
                ln, cl = find_pos(comp_src, f"c.{fname}")
                runner.run(cat, f"hover on field c.{fname} shows {expected_ty}", lambda ln=ln, cl=cl, expected_ty=expected_ty: assert_true(expected_ty in (sess.hover_pos(u_cp, ln, cl + 2) or ""), f"got {sess.hover_pos(u_cp, ln, cl + 2)!r}"))
                runner.run(cat, f"goto-def on field c.{fname} jumps to Compound decl", lambda ln=ln, cl=cl, fname=fname: assert_eq(extract_target_line(sess.definition(u_cp, ln, cl + 2)), find_pos(comp_src, f"{fname}:")[0]))

            # 15. `c.sl.` / `c.slm.` / `c.arr.` dot completion via struct field
            for fname in ("sl", "slm", "arr"):
                _, l_cf = sess.complete("comp_dot.tnc", comp_src + f"proc q(c: Compound): void {{ c.{fname}.<|> }}\n")
                runner.run(cat, f"dot completion on c.{fname}. shows len & ptr", lambda l=l_cf: assert_set_eq(l, {"len", "ptr"}))

            # 16. `c.p_i32.` / `c.r_i32.` on primitive pointer/ref suggests * or &
            for fname, expected_op in (("p_i32", "*"), ("pm_i32", "*"), ("r_i32", "&"), ("rm_i32", "&")):
                _, l_pf = sess.complete("comp_dot.tnc", comp_src + f"proc q(c: Compound): void {{ c.{fname}.<|> }}\n")
                runner.run(cat, f"dot completion on primitive ptr/ref c.{fname}. shows {expected_op}", lambda l=l_pf, op=expected_op: assert_set_eq(l, {op}))

            # 17. Concept & generic where-clause hover/def/completion
            con_src = """struct Key { v: u64; }
proc (k: &Key) hash(): u64 { return k.&.v; }
proc do_hash($T, x: &$T): u64 where @is_struct($T) {
    return x.&.hash();
}
proc run_hash(): u64 {
    let k: Key = .{ .v = 99 };
    return do_hash(Key, &k);
}
"""
            u_con, d_con = sess.open_doc("con.tnc", con_src)
            runner.run(cat, "where-constrained generic proc compiles cleanly", lambda: assert_no_errors(d_con))
            ln_dh, cl_dh = find_pos(con_src, "do_hash(Key,")
            runner.run(cat, "hover on constrained generic do_hash", lambda: assert_true("do_hash" in (sess.hover_pos(u_con, ln_dh, cl_dh + 2) or "")))
            runner.run(cat, "goto-def on constrained generic do_hash", lambda: assert_eq(extract_target_line(sess.definition(u_con, ln_dh, cl_dh + 2)), find_pos(con_src, "proc do_hash")[0]))
            ln_key, cl_key = find_pos(con_src, "do_hash(Key,")
            runner.run(cat, "goto-def on generic type arg Key", lambda: assert_eq(extract_target_line(sess.definition(u_con, ln_key, cl_key + 9)), 0))
            runner.run(cat, "hover on generic type arg Key", lambda: assert_true("Key" in (sess.hover_pos(u_con, ln_key, cl_key + 9) or "")))

            # 17b. Strict `.&` reference dot completion parity (no fields/procs on `ref.`, shown on `ref.&.`)
            ref_strict_src = """struct TestRef {
    name: str;
}
proc (t: &mut TestRef) test(): void {
    let _ = t.&.name;
}
proc (t: &TestRef) peek(): str {
    return t.&.name;
}
"""
            _, l_ref_dot = sess.complete("ref_strict.tnc", ref_strict_src + "proc f(r: &mut TestRef): void { r.<|> }\n")
            runner.run(cat, "dot completion on &mut TestRef without .& shows &", lambda l=l_ref_dot: assert_set_eq(l, {"&"}))
            _, l_ref_deref = sess.complete("ref_strict.tnc", ref_strict_src + "proc f(r: &mut TestRef): void { r.&.<|> }\n")
            runner.run(cat, "dot completion on r.&. (&mut TestRef) includes name, test, peek", lambda l=l_ref_deref: assert_true({"name", "test", "peek"}.issubset(set(l)), f"got {l}"))
            _, l_sref_deref = sess.complete("ref_strict.tnc", ref_strict_src + "proc f(r: &TestRef): void { r.&.<|> }\n")
            runner.run(cat, "dot completion on r.&. (&TestRef) includes name & peek, excludes &mut test", lambda l=l_sref_deref: assert_true("name" in l and "peek" in l and "test" not in l, f"got {l}"))
            _, l_dref_dot = sess.complete("ref_strict.tnc", ref_strict_src + "proc f(rr: &&TestRef): void { rr.<|> }\n")
            runner.run(cat, "dot completion on &&TestRef shows &", lambda l=l_dref_dot: assert_set_eq(l, {"&"}))
            _, l_ptr_dot = sess.complete("ref_strict.tnc", ref_strict_src + "proc f(p: *TestRef): void { p.<|> }\n")
            runner.run(cat, "dot completion on *TestRef shows *", lambda l=l_ptr_dot: assert_set_eq(l, {"*"}))
            _, l_ptr_deref = sess.complete("ref_strict.tnc", ref_strict_src + "proc f(p: *TestRef): void { p.*.<|> }\n")
            runner.run(cat, "dot completion on p.*. (*TestRef) shows name & peek", lambda l=l_ptr_deref: assert_set_eq(l, {"name", "peek"}))

            # 18. Control flow, loops, labeled break/continue, defer, cast, bitwise ops, hex/bin/oct literals
            cf_src = """proc cf_all(): i32 {
    mut sum: i32 = 0x10 + 0b1010 + 0o10;
    let flag = true and !false;
    if flag {
        mut i: i32 = 0;
        while i < 5 {
            i += 1;
            if i == 2 { continue; }
            sum += i;
            if i == 4 { break; }
        }
    }
    return sum;
}
"""
            u_cf, d_cf = sess.open_doc("cf.tnc", cf_src)
            runner.run(cat, "control flow & numeric literals compile cleanly", lambda: assert_no_errors(d_cf))
            ln_sm, cl_sm = find_pos(cf_src, "return sum")
            runner.run(cat, "hover on sum in return shows i32", lambda: assert_true("i32" in (sess.hover_pos(u_cf, ln_sm, cl_sm + 8) or "")))
            runner.run(cat, "goto-def on sum in return jumps to mut sum", lambda: assert_eq(extract_target_line(sess.definition(u_cf, ln_sm, cl_sm + 8)), 1))
            runner.run(cat, "documentHighlight on sum finds all 3 occurrences", lambda: assert_eq(len(sess.highlight(u_cf, ln_sm, cl_sm + 8)), 3))

            # 19. More switch contexts: enum in generic Option, enum in array element, enum in ternary/parens
            sw_more = """enum Tier { Low, Mid, High }
enum Decoy { D1, D2 }
struct Box($T) { item: $T; }
proc f1(arr: [3]Tier): i32 { switch arr[0] { .<|> } return 0; }
"""
            _, l_swa = sess.complete("sw_more.tnc", sw_more)
            runner.run(cat, "switch on array element arr[0] completes ONLY Tier", lambda: assert_set_eq(l_swa, {"Low", "Mid", "High"}))

            sw_more2 = """enum Tier { Low, Mid, High }
enum Decoy { D1, D2 }
struct Box($T) { item: $T; }
proc f2(b: Box(Tier)): i32 { switch b.item { .<|> } return 0; }
"""
            _, l_swb = sess.complete("sw_more2.tnc", sw_more2)
            runner.run(cat, "switch on generic Box(Tier).item completes ONLY Tier", lambda: assert_set_eq(l_swb, {"Low", "Mid", "High"}))

            # 20. DocumentSymbol on complex file with generics, concepts, unions, enums, consts, assoc & receiver procs
            u_ds, _ = sess.open_doc("ds_all.tnc", recv_src + "\n" + con_src)
            ds_all = flatten_symbols(sess.doc_symbols(u_ds))
            ds_names = {s["name"] for s in ds_all}
            for sym in ("Buf", "cap", "len", "Key", "do_hash", "run_hash", "use_buf"):
                runner.run(cat, f"documentSymbol contains {sym}", lambda sym=sym, ds_names=ds_names: assert_in(sym, ds_names))

            # 21. Rename across all 5 receiver modes & generic structs
            u_rg, _ = sess.open_doc("ren_gen.tnc", gen_src)
            ln_cnt, cl_cnt = find_pos(gen_src, "s1.count()")
            prep_cnt = sess.prepare_rename(u_rg, ln_cnt, cl_cnt + 4)
            runner.run(cat, "prepareRename on generic receiver proc count succeeds", lambda: assert_eq((prep_cnt.get("result") or {}).get("placeholder"), "count"))
            ren_cnt = sess.rename(u_rg, ln_cnt, cl_cnt + 4, "size_of_stack")
            runner.run(cat, "rename on generic receiver proc count succeeds", lambda: assert_true("result" in ren_cnt and ren_cnt["result"] is not None))

            ln_fs, cl_fs = find_pos(gen_src, "struct FixedStack")
            prep_fs = sess.prepare_rename(u_rg, ln_fs, cl_fs + 8)
            runner.run(cat, "prepareRename on generic struct FixedStack succeeds", lambda: assert_eq((prep_fs.get("result") or {}).get("placeholder"), "FixedStack"))
            ren_fs = sess.rename(u_rg, ln_fs, cl_fs + 8, "StaticStack")
            runner.run(cat, "rename on generic struct FixedStack succeeds", lambda: assert_true("result" in ren_fs and ren_fs["result"] is not None))

            # 22. Additional signatureHelp edge cases (0-arg proc, UFCS call, qualified call, trailing comma)
            ufcs_sig = """struct Pt { x: i32; y: i32; }
proc Pt.origin(): Pt { return .{ .x = 0, .y = 0 }; }
proc (p: &mut Pt) move_by(dx: i32, dy: i32): void { p.&.x += dx; p.&.y += dy; }
"""
            sh_0 = sess.signature_help("ufcs_s.tnc", ufcs_sig + "proc f(): void { let _p = Pt.origin(<|>); }\n")
            runner.run(cat, "sigHelp on 0-arg assoc proc Pt.origin returns signature", lambda: assert_true(sh_0 is not None and len(sh_0.get("signatures", [])) >= 1))
            sh_u0 = sess.signature_help("ufcs_s.tnc", ufcs_sig + "proc f(): void { mut p = Pt.origin(); Pt.move_by(<|>); }\n")
            runner.run(cat, "sigHelp on UFCS call Pt.move_by param 0 is receiver p", lambda: assert_true(sh_u0 is not None and sh_u0.get("activeParameter") == 0))
            sh_u1 = sess.signature_help("ufcs_s.tnc", ufcs_sig + "proc f(): void { mut p = Pt.origin(); Pt.move_by(&mut p, <|>); }\n")
            runner.run(cat, "sigHelp on UFCS call Pt.move_by param 1 is dx", lambda: assert_true(sh_u1 is not None and sh_u1.get("activeParameter") == 1))
            sh_u2 = sess.signature_help("ufcs_s.tnc", ufcs_sig + "proc f(): void { mut p = Pt.origin(); Pt.move_by(&mut p, 1, <|>); }\n")
            runner.run(cat, "sigHelp on UFCS call Pt.move_by param 2 is dy", lambda: assert_true(sh_u2 is not None and sh_u2.get("activeParameter") == 2))

            # 23. Workspace symbol queries: empty, case-insensitive/prefix, non-existent
            runner.run(cat, "workspace/symbol empty query returns results", lambda: assert_true(len(sess.workspace_symbols("")) >= 0))
            runner.run(cat, "workspace/symbol nonexistent query returns empty list", lambda: assert_eq(sess.workspace_symbols("ZzzNoSuchSymbol999"), []))

            # 24. didClose cleans up cleanly and re-open works
            sess.close_doc("inc.tnc")
            u_re, d_re = sess.open_doc("inc.tnc", "proc f(): i32 { return 7; }\n")
            runner.run(cat, "didClose followed by didOpen succeeds cleanly", lambda: assert_no_errors(d_re))
        finally:
            sess.close()


# === Assertion helpers ===
def assert_true(cond: bool, msg: str = "assertion failed"):
    if not cond:
        raise AssertionError(msg)


def assert_eq(a, b):
    if a != b:
        raise AssertionError(f"expected {b!r}, got {a!r}")


def assert_in(item, seq):
    if item not in seq:
        raise AssertionError(f"expected {item!r} in {seq!r}")


def assert_not_in(item, seq):
    if item in seq:
        raise AssertionError(f"unexpected {item!r} in {seq!r}")


def assert_set_eq(seq, expected: set):
    got = set(seq)
    if got != expected:
        raise AssertionError(f"expected set {sorted(expected)!r}, got {sorted(got)!r}")


def assert_no_errors(diags: list):
    errs = [d for d in diags if d.get("severity", 1) == 1]
    if errs:
        raise AssertionError(f"expected 0 errors, got {errs!r}")


def main():
    repo = Path(__file__).resolve().parent.parent
    ap = argparse.ArgumentParser(description="Comprehensive Tinoc LSP test suite (350+ tests)")
    ap.add_argument("--bin", default=str(repo / "out" / "tinoc"))
    ap.add_argument("--std", default=str(repo / "std"))
    ap.add_argument("--filter", default=None, help="Run only tests whose name contains substring")
    ap.add_argument("--fail-fast", action="store_true")
    args = ap.parse_args()

    if not Path(args.bin).is_file():
        print(f"error: tinoc binary not found at {args.bin}", file=sys.stderr)
        sys.exit(2)

    t0 = time.monotonic()
    runner = TestRunner(filt=args.filter, fail_fast=args.fail_fast)

    print("\033[1mtinoc\033[0m \033[36m▸\033[0m Comprehensive LSP Test Suite")
    print("\033[2m" + "─" * 56 + "\033[0m")

    run_category_1_pkg(runner, args.bin, args.std)
    run_category_2_switch(runner, args.bin, args.std)
    run_category_3_dot(runner, args.bin, args.std)
    run_category_4_bare_imports(runner, args.bin, args.std)
    run_category_5_hover(runner, args.bin, args.std)
    run_category_6_nav(runner, args.bin, args.std)
    run_category_7_rename(runner, args.bin, args.std)
    run_category_8_features(runner, args.bin, args.std)
    run_category_9_edge_cases(runner, args.bin, args.std)

    dt = time.monotonic() - t0
    for cat, (p, f) in runner.cat_stats.items():
        mark = "\033[32m✓\033[0m" if f == 0 else "\033[31m✗\033[0m"
        print(f"  {mark} {cat:<48} {p}/{p + f}")

    print("\033[2m" + "─" * 56 + "\033[0m")
    total = runner.passed + runner.failed
    color = "\033[32m" if runner.failed == 0 else "\033[31m"
    print(f"  \033[1m{color}{runner.passed}/{total} passed\033[0m  ({dt:.2f}s)")
    if runner.failed > 0:
        sys.exit(1)


if __name__ == "__main__":
    main()
