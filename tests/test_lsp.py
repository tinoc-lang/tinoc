#!/usr/bin/env python3
"""End-to-end functional, crash-recovery, and scale test suite for tinoc lsp."""

import argparse
import json
import os
import select
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from urllib.parse import quote


def path_to_uri(p: Path) -> str:
    return "file://" + quote(str(p.resolve()), safe="/:")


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
                self.proc.terminate()
                self.proc.wait(timeout=2.0)
        except Exception:
            self.proc.kill()
            self.proc.wait()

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

    def send_raw(self, raw_bytes: bytes):
        self.proc.stdin.write(raw_bytes)
        self.proc.stdin.flush()

    def send_framed_bytes(self, body: bytes):
        frame = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
        self.send_raw(frame)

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

    def wait_for_diag(self, uri: str, predicate=None, timeout: float = 5.0) -> dict:
        # Check already-buffered notifications first
        for i, n in enumerate(self.notifications):
            if (
                n.get("method") == "textDocument/publishDiagnostics"
                and n.get("params", {}).get("uri") == uri
            ):
                if predicate is None or predicate(n["params"]["diagnostics"]):
                    return self.notifications.pop(i)

        deadline = time.monotonic() + timeout
        while True:
            rem = max(0.05, deadline - time.monotonic())
            msg = self._read_exact_msg(timeout=rem)
            if (
                msg.get("method") == "textDocument/publishDiagnostics"
                and msg.get("params", {}).get("uri") == uri
                and (predicate is None or predicate(msg["params"]["diagnostics"]))
            ):
                return msg
            self.notifications.append(msg)

    def drain_notifications(self, wait_ms: int = 80):
        fd = self.proc.stdout.fileno()
        deadline = time.monotonic() + wait_ms / 1000.0
        while True:
            if b"\r\n\r\n" in self._buf:
                try:
                    self.notifications.append(self._read_exact_msg(timeout=0.05))
                    continue
                except TimeoutError:
                    break
            rem = deadline - time.monotonic()
            if rem <= 0:
                break
            rlist, _, _ = select.select([fd], [], [], rem)
            if not rlist:
                break
            chunk = os.read(fd, 65536)
            if not chunk:
                break
            self._buf.extend(chunk)


def run_test(name, fn):
    t0 = time.monotonic()
    try:
        detail = fn()
        dt = (time.monotonic() - t0) * 1000.0
        extra = f"  ({detail})" if detail else ""
        print(f"  \033[32m✓\033[0m {name:<36} \033[2m{dt:6.1f} ms{extra}\033[0m")
        return True
    except Exception as e:
        dt = (time.monotonic() - t0) * 1000.0
        print(f"  \033[31m✗\033[0m {name:<36} \033[2m{dt:6.1f} ms\033[0m")
        print(f"      \033[31m{type(e).__name__}: {e}\033[0m")
        return False


def test_lifecycle_and_capabilities(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        c = LspClient(bin_path)
        try:
            # Request before initialize -> -32002
            err = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": "file:///x.tnc"},
                    "position": {"line": 0, "character": 0},
                },
            )
            assert err.get("error", {}).get("code") == -32002, (
                f"Expected -32002, got {err}"
            )

            init = c.request(
                "initialize",
                {
                    "processId": os.getpid(),
                    "rootUri": path_to_uri(root),
                    "capabilities": {},
                },
            )
            caps = init["result"]["capabilities"]
            assert caps["textDocumentSync"] == 2, (
                f"Expected incremental sync (2), got {caps['textDocumentSync']}"
            )
            assert caps["hoverProvider"] is True
            assert caps["definitionProvider"] is True
            assert caps["inlayHintProvider"] is True

            c.notify("initialized", {})
            c.notify("$/cancelRequest", {"id": 9999})
            c.notify("$/setTrace", {"value": "off"})

            sh = c.request("shutdown", {})
            assert sh["result"] is None
            c.notify("exit", {})
            rc = c.proc.wait(timeout=3.0)
            assert rc == 0, f"Expected clean exit 0, got {rc}"
        finally:
            c.close()


def test_incremental_sync_and_debounce(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "inc.tnc"
        uri = path_to_uri(f)
        src0 = "proc main(): c_int {\n    let x: i32 = 10;\n    return x;\n}\n"
        f.write_text(src0)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src0,
                    }
                },
            )
            d0 = c.wait_for_diag(uri)
            assert d0["params"]["diagnostics"] == [], f"Unexpected initial diags: {d0}"

            # Rapid burst of incremental edits: introduce typo `y` -> `x` -> `bad_sym`
            # Line 2: "    return x;" -> replace "x" (col 11..12) with "bad_sym"
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [
                        {
                            "range": {
                                "start": {"line": 2, "character": 11},
                                "end": {"line": 2, "character": 12},
                            },
                            "text": "bad_1",
                        }
                    ],
                },
            )
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [
                        {
                            "range": {
                                "start": {"line": 2, "character": 11},
                                "end": {"line": 2, "character": 16},
                            },
                            "text": "bad_sym",
                        }
                    ],
                },
            )
            # Wait for debounced diagnostic (~40ms)
            d1 = c.wait_for_diag(uri, predicate=lambda ds: len(ds) > 0, timeout=2.0)
            assert any(
                "bad_sym" in d["message"] for d in d1["params"]["diagnostics"]
            ), d1

            # Fix incrementally back to `x` and immediately issue hover (must flush dirty doc!)
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 4},
                    "contentChanges": [
                        {
                            "range": {
                                "start": {"line": 2, "character": 11},
                                "end": {"line": 2, "character": 18},
                            },
                            "text": "x",
                        }
                    ],
                },
            )
            hov = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 2, "character": 11},
                },
            )
            assert hov["result"] is not None
            assert "let x: i32" in hov["result"]["contents"]["value"], hov
            d2 = c.wait_for_diag(uri, predicate=lambda ds: len(ds) == 0, timeout=2.0)
            assert d2["params"]["diagnostics"] == []
        finally:
            c.close()


def test_workspace_root_and_multi_foreign_diags(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / "math").mkdir()
        (root / "src" / "app").mkdir(parents=True)

        vec_f = root / "math" / "vec.tnc"
        bad_a = root / "math" / "bad_a.tnc"
        bad_b = root / "math" / "bad_b.tnc"
        main_f = root / "src" / "app" / "main.tnc"

        vec_f.write_text(
            "/// 2D vector\n"
            "pub struct Vec2 {\n"
            "    pub x: i32;\n"
            "    pub y: i32;\n"
            "}\n"
            "/// Adds two vectors\n"
            "pub proc add_vec(a: Vec2, b: Vec2): Vec2 {\n"
            "    return .{ .x = a.x + b.x, .y = a.y + b.y };\n"
            "}\n"
        )
        bad_a.write_text("pub proc fa(): i32 { return nope_a; }\n")
        bad_b.write_text("pub proc fb(): i32 { return nope_b; }\n")
        main_src = (
            "import math.vec;\n"
            "import math.bad_a;\n"
            "import math.bad_b;\n"
            "proc main(): c_int {\n"
            "    let a = vec.add_vec(.{ .x = 1, .y = 2 }, .{ .x = 3, .y = 4 });\n"
            "    return a.x + bad_a.fa() + bad_b.fb();\n"
            "}\n"
        )
        main_f.write_text(main_src)

        c = LspClient(bin_path)
        try:
            c.request(
                "initialize",
                {
                    "workspaceFolders": [{"uri": path_to_uri(root), "name": "proj"}],
                    "capabilities": {},
                },
            )
            c.notify("initialized", {})

            main_uri = path_to_uri(main_f)
            a_uri = path_to_uri(bad_a)
            b_uri = path_to_uri(bad_b)

            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": main_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": main_src,
                    }
                },
            )

            # Both foreign files should get diagnostics (Phase 5 multi-foreign tracking)
            da = c.wait_for_diag(a_uri, predicate=lambda ds: len(ds) > 0)
            db = c.wait_for_diag(b_uri, predicate=lambda ds: len(ds) > 0)
            assert any("nope_a" in d["message"] for d in da["params"]["diagnostics"])
            assert any("nope_b" in d["message"] for d in db["params"]["diagnostics"])

            # Fix both foreign files on disk and re-save main -> both foreign URIs must clear to []
            bad_a.write_text("pub proc fa(): i32 { return 1; }\n")
            bad_b.write_text("pub proc fb(): i32 { return 2; }\n")
            c.notify("textDocument/didSave", {"textDocument": {"uri": main_uri}})

            da_clr = c.wait_for_diag(a_uri, predicate=lambda ds: len(ds) == 0)
            db_clr = c.wait_for_diag(b_uri, predicate=lambda ds: len(ds) == 0)
            assert da_clr["params"]["diagnostics"] == []
            assert db_clr["params"]["diagnostics"] == []

            # Cross-file definition on `add_vec` (line 4, col 16)
            defn = c.request(
                "textDocument/definition",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 4, "character": 16},
                },
            )
            assert defn["result"] is not None
            assert defn["result"]["uri"] == path_to_uri(vec_f), defn
            assert defn["result"]["range"]["start"]["line"] == 6, defn
        finally:
            c.close()


def test_lsp_queries_and_code_actions(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "queries.tnc"
        uri = path_to_uri(f)
        src = (
            "struct Point {\n"
            "    x: i32;\n"
            "    y: i32;\n"
            "}\n"
            "\n"
            "proc make_pt(px: i32, py: i32): Point {\n"
            "    return .{ .x = px, .y = py };\n"
            "}\n"
            "\n"
            "proc main(): c_int {\n"
            "    let pt = make_pt(3, 4);\n"
            "    let sum = pt.x + pt.y;\n"
            "    return sum;\n"
            "}\n"
        )
        f.write_text(src)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            d = c.wait_for_diag(uri)
            assert d["params"]["diagnostics"] == [], d

            # 1. Hover on `pt`
            hov = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 10, "character": 8},
                },
            )
            assert "let pt: Point" in hov["result"]["contents"]["value"], hov

            # 2. Type definition on `pt` -> Point (line 0)
            tdef = c.request(
                "textDocument/typeDefinition",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 10, "character": 8},
                },
            )
            assert tdef["result"]["range"]["start"]["line"] == 0, tdef

            # 3. Document symbols
            syms = c.request(
                "textDocument/documentSymbol", {"textDocument": {"uri": uri}}
            )
            names = {s["name"] for s in syms["result"]}
            assert {"Point", "make_pt", "main"}.issubset(names), names

            # 4. References on `pt`
            refs = c.request(
                "textDocument/references",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 10, "character": 8},
                    "context": {"includeDeclaration": True},
                },
            )
            assert len(refs["result"]) >= 3, refs

            # 5. Document highlight on `pt`
            hl = c.request(
                "textDocument/documentHighlight",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 10, "character": 8},
                },
            )
            assert len(hl["result"]) >= 3, hl

            # 6. Prepare rename + rename `pt` -> `origin`
            pr = c.request(
                "textDocument/prepareRename",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 10, "character": 8},
                },
            )
            assert pr["result"]["placeholder"] == "pt", pr
            rn = c.request(
                "textDocument/rename",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 10, "character": 8},
                    "newName": "origin",
                },
            )
            assert len(rn["result"]["changes"][uri]) >= 3, rn

            # 7. Signature help inside `make_pt(3, 4)` at second arg
            sh = c.request(
                "textDocument/signatureHelp",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 10, "character": 24},
                },
            )
            assert sh["result"]["activeParameter"] == 1, sh

            # 8. Inlay hints: inferred `: Point`, `: i32`, struct `.x: i32` / `.y: i32`, `px:`, `py:`
            ih = c.request(
                "textDocument/inlayHint",
                {
                    "textDocument": {"uri": uri},
                    "range": {
                        "start": {"line": 5, "character": 0},
                        "end": {"line": 13, "character": 0},
                    },
                },
            )
            labels = [h["label"] for h in ih["result"]]
            assert ": Point" in labels and "px:" in labels and "py:" in labels, labels
            # Struct init `.x` and `.y` on line 6 should get `: i32` hints
            line6_hints = [
                h["label"] for h in ih["result"] if h["position"]["line"] == 6
            ]
            assert line6_hints.count(": i32") >= 2, line6_hints

            # 8b. Capture (`-> i`, `-> v`), array index (`[0]=`, `[1]=`), & redundant param suppression
            f2 = root / "inlays_ext.tnc"
            uri2 = path_to_uri(f2)
            src2 = (
                "proc take_xy(x: i32, y: i32): i32 { return x + y; }\n"
                "proc main(): c_int {\n"
                "    let nums = [10, 20, 30];\n"
                "    mut acc: i32 = 0;\n"
                "    for 0..3 -> idx {\n"
                "        acc += idx;\n"
                "    }\n"
                "    for nums -> val {\n"
                "        acc += val;\n"
                "    }\n"
                "    let x: i32 = 1;\n"
                "    return acc + take_xy(x, 2);\n"
                "}\n"
            )
            f2.write_text(src2)
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri2,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src2,
                    }
                },
            )
            d2 = c.wait_for_diag(uri2)
            assert d2["params"]["diagnostics"] == [], d2
            ih2 = c.request(
                "textDocument/inlayHint",
                {
                    "textDocument": {"uri": uri2},
                    "range": {
                        "start": {"line": 0, "character": 0},
                        "end": {"line": 12, "character": 0},
                    },
                },
            )
            l2 = ih2["result"]
            arr_hints = [h["label"] for h in l2 if h["position"]["line"] == 2]
            assert (
                "[0]=" in arr_hints and "[1]=" in arr_hints and "[2]=" in arr_hints
            ), arr_hints
            cap_idx = [h["label"] for h in l2 if h["position"]["line"] == 4]
            cap_val = [h["label"] for h in l2 if h["position"]["line"] == 7]
            assert ": i32" in cap_idx and ": i32" in cap_val, (cap_idx, cap_val)
            call_hints = [h["label"] for h in l2 if h["position"]["line"] == 11]
            assert "y:" in call_hints and "x:" not in call_hints, call_hints

            # 9. Dot completion on `pt.` -> `x`, `y`
            comp = c.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 11, "character": 17},
                },
            )
            clabels = {it["label"] for it in comp["result"]["items"]}
            assert "x" in clabels and "y" in clabels, clabels

            # 10. Formatting
            fmt = c.request(
                "textDocument/formatting",
                {
                    "textDocument": {"uri": uri},
                    "options": {"tabSize": 4, "insertSpaces": True},
                },
            )
            assert isinstance(fmt["result"], list), fmt

            # 11. CodeAction quickfix on typo (`did you mean 'sum'?`)
            bad_src = src.replace("return sum;", "return smu;")
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": bad_src}],
                },
            )
            ca = c.request(
                "textDocument/codeAction",
                {
                    "textDocument": {"uri": uri},
                    "range": {
                        "start": {"line": 12, "character": 0},
                        "end": {"line": 12, "character": 20},
                    },
                    "context": {"diagnostics": []},
                },
            )
            assert any("sum" in a["title"] for a in ca["result"]), ca
        finally:
            c.close()


def test_crash_recovery(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "crash.tnc"
        uri = path_to_uri(f)
        src0 = "proc main(): c_int {\n    let alive: i32 = 1;\n    return alive;\n}\n"
        f.write_text(src0)

        c = LspClient(bin_path, env_extra={"TINOC_LSP_TEST": "1"})
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src0,
                    }
                },
            )
            c.wait_for_diag(uri)

            # Incremental edit before crash: rename `alive` -> `still_here`
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [
                        {
                            "range": {
                                "start": {"line": 1, "character": 8},
                                "end": {"line": 1, "character": 13},
                            },
                            "text": "still_here",
                        },
                        {
                            "range": {
                                "start": {"line": 2, "character": 11},
                                "end": {"line": 2, "character": 16},
                            },
                            "text": "still_here",
                        },
                    ],
                },
            )

            # Trigger hard worker crash -> supervisor should restart & replay incremental mirror
            c.notify("$/tinoc/testHardCrash", {})
            c.wait_for_diag(uri, timeout=5.0)

            hov = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 2, "character": 12},
                },
            )
            assert hov["result"] is not None
            assert "still_here" in hov["result"]["contents"]["value"], hov
        finally:
            c.close()


def test_workspace_symbols_and_pipelined_crash(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / "extra").mkdir()
        # Closed file (never opened via didOpen) should still appear in workspace/symbol
        closed_f = root / "extra" / "hidden_mod.tnc"
        closed_f.write_text(
            "pub struct SecretWidget { pub id: i32; }\npub proc secret_fn(): void {}\n"
        )

        open_f = root / "main.tnc"
        open_uri = path_to_uri(open_f)
        src = "proc main(): c_int { return 0; }\n"
        open_f.write_text(src)

        c = LspClient(bin_path, env_extra={"TINOC_LSP_TEST": "1"})
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": open_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            c.wait_for_diag(open_uri)

            ws = c.request("workspace/symbol", {"query": "Secret"})
            names = {s["name"] for s in ws["result"]}
            assert "SecretWidget" in names and "secret_fn" in names, ws

            # Pipeline a crash followed immediately by two requests (multi-ID recovery)
            c.notify("$/tinoc/testHardCrash", {})
            id1 = c._next_id
            c._next_id += 1
            id2 = c._next_id
            c._next_id += 1
            c.send(
                {
                    "jsonrpc": "2.0",
                    "id": id1,
                    "method": "textDocument/hover",
                    "params": {
                        "textDocument": {"uri": open_uri},
                        "position": {"line": 0, "character": 5},
                    },
                }
            )
            c.send(
                {
                    "jsonrpc": "2.0",
                    "id": id2,
                    "method": "textDocument/documentSymbol",
                    "params": {"textDocument": {"uri": open_uri}},
                }
            )

            # Both IDs must get a response (either -32603 from crash or normal result after restart)
            got = {}
            deadline = time.monotonic() + 5.0
            while len(got) < 2 and time.monotonic() < deadline:
                msg = c._read_exact_msg(timeout=2.0)
                if "id" in msg and msg["id"] in (id1, id2):
                    got[msg["id"]] = msg
            assert id1 in got and id2 in got, f"Missing pipelined responses: {got}"

            # Server remains healthy after restart
            ok = c.request(
                "textDocument/documentSymbol", {"textDocument": {"uri": open_uri}}
            )
            assert any(s["name"] == "main" for s in ok["result"]), ok
        finally:
            c.close()


def test_smart_completions(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / "std").mkdir()
        (root / "std" / "mod.tnc").write_text("pub import .io;\n")
        (root / "std" / "io.tnc").write_text(
            "/// Prints a line\npub proc println(s: str): void {}\n"
        )
        (root / "std" / "mem.tnc").write_text(
            "pub proc alloc_sz(): usize { return 0; }\n"
        )

        f = root / "comp.tnc"
        uri = path_to_uri(f)
        src = (
            "import std {\n"
            "    io;\n"
            "};\n"
            "struct Inner { val: i32; }\n"
            "struct Outer { inn: Inner; tag: i32; }\n"
            "enum Color { Red, Blue }\n"
            "proc make_outer(): Outer { return .{ .inn = .{ .val = 1 }, .tag = 2 }; }\n"
            "proc main(): c_int {\n"
            "    let o = make_outer();\n"
            "    let c: Color = .Red;\n"
            "    return o.inn.val;\n"
            "}\n"
        )
        f.write_text(src)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            d0 = c.wait_for_diag(uri)
            assert [
                d for d in d0["params"]["diagnostics"] if d.get("severity", 1) == 1
            ] == [], d0

            # 1. Grouped import completion inside `import std { \n    me` -> `mem`
            s_grp = src.replace("    io;\n", "    io;\n    me\n")
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": s_grp}],
                },
            )
            r_grp = c.request(
                "textDocument/completion",
                {"textDocument": {"uri": uri}, "position": {"line": 2, "character": 6}},
            )
            assert any(it["label"] == "mem" for it in r_grp["result"]["items"]), r_grp

            # 2. Selective import completion: `import std { io : pr` -> `println`
            s_sel = src.replace("    io;\n", "    io : pr\n")
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": s_sel}],
                },
            )
            r_sel = c.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 1, "character": 11},
                },
            )
            assert any(it["label"] == "println" for it in r_sel["result"]["items"]), (
                r_sel
            )

            # 3. Struct init `.` completion (filters out already-set `.tag`)
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 4},
                    "contentChanges": [{"text": src}],
                },
            )
            c.wait_for_diag(
                uri, predicate=lambda ds: all(d.get("severity", 1) != 1 for d in ds)
            )
            s_st = src.replace(
                "let o = make_outer();", "let o2 = Outer { .tag = 1, . };"
            )
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 5},
                    "contentChanges": [{"text": s_st}],
                },
            )
            r_st = c.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 8, "character": 32},
                },
            )
            st_labels = {it["label"] for it in r_st["result"]["items"]}
            assert (
                "inn" in st_labels and "tag" not in st_labels and "Red" not in st_labels
            ), st_labels

            # 4. Chained dot completion: `o.inn.` -> `val` (not `tag`)
            s_ch = src.replace("return o.inn.val;", "return o.inn.;")
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 6},
                    "contentChanges": [{"text": s_ch}],
                },
            )
            r_ch = c.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 10, "character": 17},
                },
            )
            ch_labels = {it["label"] for it in r_ch["result"]["items"]}
            assert "val" in ch_labels and "tag" not in ch_labels, ch_labels

            # 5. Tag completion `#al` -> `align`
            s_tg = "#al\n" + src
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 7},
                    "contentChanges": [{"text": s_tg}],
                },
            )
            r_tg = c.request(
                "textDocument/completion",
                {"textDocument": {"uri": uri}, "position": {"line": 0, "character": 3}},
            )
            assert any(it["label"] == "align" for it in r_tg["result"]["items"]), r_tg

            # 6. String literal dot completion (`"name".`), `++` const hover, `[]`, `[val; N]`
            s_lit = (
                'const FULL: str = "Name: " ++ "Prathmesh";\n'
                "proc main(): c_int {\n"
                '    let p = "name".ptr;\n'
                "    let zeros: [4]i32 = [];\n"
                "    let empty: []u8 = [];\n"
                "    let ones: [4]i32 = [1; 4];\n"
                "    let _p = p;\n"
                "    return zeros[0] + ones[3] + @cast(i32, empty.len);\n"
                "}\n"
            )
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 8},
                    "contentChanges": [{"text": s_lit}],
                },
            )
            d_lit = c.wait_for_diag(uri, predicate=lambda ds: len(ds) == 0)
            assert d_lit["params"]["diagnostics"] == []

            hov_full = c.request(
                "textDocument/hover",
                {"textDocument": {"uri": uri}, "position": {"line": 0, "character": 7}},
            )
            assert "Name: Prathmesh" in hov_full["result"]["contents"]["value"], (
                hov_full
            )

            s_lit_dot = s_lit.replace('"name".ptr;', '"name".;')
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 9},
                    "contentChanges": [{"text": s_lit_dot}],
                },
            )
            r_sdot = c.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 2, "character": 19},
                },
            )
            sdot_labels = {it["label"] for it in r_sdot["result"]["items"]}
            assert "ptr" in sdot_labels and "len" in sdot_labels, sdot_labels

        finally:
            c.close()


def test_semantic_tokens_and_signature_help(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / "moda.tnc").write_text("pub proc compute(x: i32): i32 { return x; }\n")
        (root / "modb.tnc").write_text(
            "pub proc compute(msg: str, count: usize): i32 { return 0; }\n"
        )

        f = root / "sem.tnc"
        uri = path_to_uri(f)
        src = (
            "import moda;\n"
            "import modb;\n"
            "struct Box { val: i32; }\n"
            "enum Mode { Fast, Safe }\n"
            "const LIMIT: i32 = 10;\n"
            "proc main(): c_int {\n"
            "    let b = Box { .val = moda.compute(LIMIT) };\n"
            "    let m = Mode.Fast;\n"
            '    mut r: i32 = modb.compute("hi", 2);\n'
            "    return b.val + r;\n"
            "}\n"
        )
        f.write_text(src)

        c = LspClient(bin_path)
        try:
            init = c.request(
                "initialize", {"rootUri": path_to_uri(root), "capabilities": {}}
            )
            st_cap = init["result"]["capabilities"]["semanticTokensProvider"]
            assert st_cap["full"] == {"delta": True} and st_cap["range"] is True, st_cap
            legend_types = st_cap["legend"]["tokenTypes"]
            assert "struct" in legend_types and "enumMember" in legend_types, st_cap
            c.notify("initialized", {})

            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            d0 = c.wait_for_diag(uri)
            assert [
                d for d in d0["params"]["diagnostics"] if d.get("severity", 1) == 1
            ] == [], d0

            # 1. Full semantic tokens
            toks = c.request(
                "textDocument/semanticTokens/full", {"textDocument": {"uri": uri}}
            )
            data = toks["result"]["data"]
            assert len(data) > 0 and len(data) % 5 == 0, data
            seen_types = set()
            seen_mods = set()
            for i in range(0, len(data), 5):
                assert data[i + 2] > 0, f"Zero-length token at {i}: {data[i : i + 5]}"
                seen_types.add(legend_types[data[i + 3]])
                seen_mods.add(data[i + 4])
            for req in (
                "struct",
                "enum",
                "enumMember",
                "function",
                "variable",
                "property",
                "namespace",
            ):
                assert req in seen_types, f"Missing token type {req} in {seen_types}"
            # Expect readonly+static+declaration on `LIMIT` (1 | 2 | 4 = 7)
            assert 7 in seen_mods, (
                f"Expected static+readonly+declaration modifier (7) in {seen_mods}"
            )

            # 2. Range semantic tokens (lines 2..4 only)
            rtoks = c.request(
                "textDocument/semanticTokens/range",
                {
                    "textDocument": {"uri": uri},
                    "range": {
                        "start": {"line": 2, "character": 0},
                        "end": {"line": 4, "character": 0},
                    },
                },
            )
            rdata = rtoks["result"]["data"]
            assert 0 < len(rdata) < len(data) and len(rdata) % 5 == 0, (
                len(rdata),
                len(data),
            )

            # 3. Module-qualified signature help disambiguates `modb.compute` vs `moda.compute`
            sh_b = c.request(
                "textDocument/signatureHelp",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 8, "character": 37},
                },
            )
            assert "msg: str" in sh_b["result"]["signatures"][0]["label"], sh_b
            assert sh_b["result"]["activeParameter"] == 1, sh_b

            sh_a = c.request(
                "textDocument/signatureHelp",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 6, "character": 40},
                },
            )
            assert "x: i32" in sh_a["result"]["signatures"][0]["label"], sh_a
        finally:
            c.close()


def test_generics_lsp(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "gen.tnc"
        uri = path_to_uri(f)
        src = (
            "/// Numeric concept\n"
            "pub const Numeric($T): bool = @is_int($T) or @is_float($T);\n"
            "/// Fixed ring buffer\n"
            "pub struct RingBuf($T, $N: usize = 16) where $N > 0 {\n"
            "    pub data: [$N]$T;\n"
            "    pub len: usize;\n"
            "}\n"
            "/// Sums fixed array elements\n"
            "pub proc sum_checked(arr: [$N]$T): $T where Numeric($T), $N > 0 {\n"
            "    mut total: $T = 0;\n"
            "    for 0..$N -> i {\n"
            "        total += arr[i];\n"
            "    }\n"
            "    return total;\n"
            "}\n"
            "proc main(): c_int {\n"
            "    let rb: RingBuf(u8) = .{};\n"
            "    let nums: [3]i32 = [1, 2, 3];\n"
            "    let s = sum_checked(nums);\n"
            "    let ok = Numeric(i32);\n"
            "    when @is_int(i32) {\n"
            "        if ok and rb.len == 0 {\n"
            "            return s;\n"
            "        }\n"
            "    }\n"
            "    return 0;\n"
            "}\n"
        )
        f.write_text(src)

        c = LspClient(bin_path)
        try:
            init = c.request(
                "initialize", {"rootUri": path_to_uri(root), "capabilities": {}}
            )
            legend = init["result"]["capabilities"]["semanticTokensProvider"]["legend"][
                "tokenTypes"
            ]
            assert "typeParameter" in legend, legend
            c.notify("initialized", {})

            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            d0 = c.wait_for_diag(uri)
            assert d0["params"]["diagnostics"] == [], d0

            # 1. Document symbols include templates and omit monomorphized clones
            syms = c.request(
                "textDocument/documentSymbol", {"textDocument": {"uri": uri}}
            )
            names = [s["name"] for s in syms["result"]]
            for req in ("Numeric", "RingBuf", "sum_checked", "main"):
                assert req in names, names
            assert not any("tnc_m" in n for n in names), names

            # 2. Hover & goto-def on `RingBuf` (line 16, col 13)
            hov_rb = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 16, "character": 13},
                },
            )
            assert "RingBuf(u8, 16)" in hov_rb["result"]["contents"]["value"], hov_rb
            def_rb = c.request(
                "textDocument/definition",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 16, "character": 13},
                },
            )
            assert def_rb["result"]["range"]["start"]["line"] == 3, def_rb

            # 3. Hover & goto-def on generic proc call `sum_checked` (line 18, col 14)
            hov_fn = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 18, "character": 14},
                },
            )
            assert "where Numeric($T)" in hov_fn["result"]["contents"]["value"], hov_fn
            def_fn = c.request(
                "textDocument/definition",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 18, "character": 14},
                },
            )
            assert def_fn["result"]["range"]["start"]["line"] == 8, def_fn

            # 4. Hover & goto-def on generic const concept `Numeric` (line 19, col 15)
            hov_nc = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 19, "character": 15},
                },
            )
            assert "=> true" in hov_nc["result"]["contents"]["value"], hov_nc
            def_nc = c.request(
                "textDocument/definition",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 19, "character": 15},
                },
            )
            assert def_nc["result"]["range"]["start"]["line"] == 1, def_nc

            # 5. Semantic tokens emit `typeParameter` for `$T` / `$N`
            toks = c.request(
                "textDocument/semanticTokens/full", {"textDocument": {"uri": uri}}
            )
            data = toks["result"]["data"]
            seen_types = {legend[data[i + 3]] for i in range(0, len(data), 5)}
            assert "typeParameter" in seen_types, seen_types

            # 6. Signature help on `sum_checked(` and `RingBuf(`
            sh_fn = c.request(
                "textDocument/signatureHelp",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 18, "character": 25},
                },
            )
            assert "[$N]$T" in sh_fn["result"]["signatures"][0]["label"], sh_fn

            sh_rb = c.request(
                "textDocument/signatureHelp",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 16, "character": 20},
                },
            )
            assert "$N: usize = 16" in sh_rb["result"]["signatures"][0]["label"], sh_rb

            # 7. Dot completion on generic struct instance `rb.` -> `data`, `len`
            comp_dot = c.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 21, "character": 21},
                },
            )

            dot_labels = {it["label"] for it in comp_dot["result"]["items"]}
            assert "data" in dot_labels and "len" in dot_labels, dot_labels

            # 8. `@is_` builtin completion + `$` generic param completion
            s_edit = src.replace("when @is_int(i32)", "when @is_")
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": s_edit}],
                },
            )
            comp_blt = c.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 20, "character": 13},
                },
            )
            blt_labels = {it["label"] for it in comp_blt["result"]["items"]}
            assert "is_int" in blt_labels and "is_struct" in blt_labels, blt_labels

            s_genp = src.replace("mut total: $T = 0;", "mut total: $ = 0;")
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": s_genp}],
                },
            )
            comp_gp = c.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 9, "character": 16},
                },
            )
            gp_labels = {it["label"] for it in comp_gp["result"]["items"]}
            assert "T" in gp_labels and "N" in gp_labels, gp_labels
        finally:
            c.close()


def test_scale_benchmark(bin_path: str, num_files: int, lines_per_file: int):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        pkg = root / "mods"
        pkg.mkdir()

        # Generate `num_files` modules, each ~`lines_per_file` lines
        procs_per_file = max(1, (lines_per_file - 6) // 4)
        for i in range(num_files):
            lines = [f"pub struct S{i} {{ pub a: i32; pub b: i32; }}"]
            for j in range(procs_per_file):
                lines.append(f"pub proc f{i}_{j}(x: i32): i32 {{")
                lines.append(f"    let v: i32 = x + {j};")
                lines.append(f"    return v * 2;")
                lines.append("}")
            (pkg / f"m{i}.tnc").write_text("\n".join(lines) + "\n")

        # Entry file imports all generated modules
        imp_lines = [f"import mods.m{i};" for i in range(num_files)]
        body_lines = [
            "proc main(): c_int {",
            "    mut acc: i32 = 0;",
        ]
        for i in range(num_files):
            body_lines.append(f"    acc += m{i}.f{i}_0(acc);")
        body_lines.append("    return acc;")
        body_lines.append("}")
        main_src = "\n".join(imp_lines + [""] + body_lines) + "\n"
        main_f = root / "main.tnc"
        main_f.write_text(main_src)
        main_uri = path_to_uri(main_f)

        c = LspClient(bin_path, extra_args=[f"-std={root / 'std'}"])
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})

            t0 = time.monotonic()
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": main_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": main_src,
                    }
                },
            )
            d0 = c.wait_for_diag(main_uri, timeout=30.0)
            cold_ms = (time.monotonic() - t0) * 1000.0
            assert d0["params"]["diagnostics"] == [], d0["params"]["diagnostics"][:3]

            # Warm incremental edit in main.tnc (imports should hit lex cache)
            acc_line = num_files + 2
            t1 = time.monotonic()
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": main_uri, "version": 2},
                    "contentChanges": [
                        {
                            "range": {
                                "start": {"line": acc_line, "character": 19},
                                "end": {"line": acc_line, "character": 20},
                            },
                            "text": "1",
                        }
                    ],
                },
            )
            # Immediate hover flushes dirty doc without waiting 40ms debounce
            hov = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": acc_line, "character": 9},
                },
                timeout=30.0,
            )
            warm_ms = (time.monotonic() - t1) * 1000.0
            assert (
                hov["result"] is not None
                and "mut acc: i32" in hov["result"]["contents"]["value"]
            ), hov

            # Pure cached hover latency
            t2 = time.monotonic()
            hov2 = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": acc_line, "character": 9},
                },
            )
            hover_ms = (time.monotonic() - t2) * 1000.0
            assert hov2["result"] is not None

            return f"{num_files}f×{lines_per_file}L: cold={cold_ms:.0f}ms warm={warm_ms:.0f}ms hover={hover_ms:.1f}ms"
        finally:
            c.close()


def test_doc_store_realloc_and_swap_remove(bin_path: str):
    """[LSP-01] Open 22 docs (forcing realloc past cap=16), close middle docs, query remaining."""
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})

            docs = []
            for i in range(22):
                f = root / f"doc_{i}.tnc"
                uri = path_to_uri(f)
                text = (
                    f"struct Item{i} {{\n"
                    f"    val{i}: i32;\n"
                    f"}}\n"
                    f"proc main(): c_int {{\n"
                    f"    let it{i}: Item{i} = .{{ .val{i} = {i} }};\n"
                    f"    return it{i}.val{i};\n"
                    f"}}\n"
                )
                f.write_text(text)
                docs.append((i, f, uri, text))
                c.notify(
                    "textDocument/didOpen",
                    {
                        "textDocument": {
                            "uri": uri,
                            "languageId": "tinoc",
                            "version": 1,
                            "text": text,
                        }
                    },
                )
                d = c.wait_for_diag(uri)
                assert d["params"]["diagnostics"] == [], f"doc_{i} diags: {d}"

            # Close several middle documents to trigger doc_remove swap-remove
            closed_indices = {2, 5, 10, 15, 17}
            for idx in sorted(closed_indices):
                c.notify("textDocument/didClose", {"textDocument": {"uri": docs[idx][2]}})

            # Verify hover, definition, and completion on remaining docs (including swapped tail docs)
            for idx in (0, 1, 11, 16, 18, 19, 20, 21):
                _, _, uri, _ = docs[idx]
                hov = c.request(
                    "textDocument/hover",
                    {
                        "textDocument": {"uri": uri},
                        "position": {"line": 4, "character": 9},
                    },
                )
                assert hov["result"] is not None, f"doc_{idx} hover None: {hov}"
                assert f"let it{idx}: Item{idx}" in hov["result"]["contents"]["value"], hov

                type_col = len(f"    let it{idx}: ") + 1
                defn = c.request(
                    "textDocument/definition",
                    {
                        "textDocument": {"uri": uri},
                        "position": {"line": 4, "character": type_col},
                    },
                )
                assert defn["result"] is not None, f"doc_{idx} def None: {defn}"
                assert defn["result"]["range"]["start"]["line"] == 0, defn

                dot_col = len(f"    return it{idx}.")
                comp = c.request(
                    "textDocument/completion",
                    {
                        "textDocument": {"uri": uri},
                        "position": {"line": 5, "character": dot_col},
                    },
                )
                labels = {it["label"] for it in comp["result"]["items"]}
                assert f"val{idx}" in labels, f"doc_{idx} completion missing val{idx}: {labels}"
        finally:
            c.close()


def test_reinit_and_root_path(bin_path: str):
    """[LSP-02] Initialize with rootPath and re-initialize safely without UAF/double-free."""
    with tempfile.TemporaryDirectory() as td:
        root1 = Path(td) / "ws1"
        root2 = Path(td) / "ws2"
        root1.mkdir()
        root2.mkdir()
        (root1 / "alpha.tnc").write_text("pub proc alpha_root_sym(): i32 { return 7; }\n")
        f2 = root2 / "beta.tnc"
        f2_src = "pub proc beta_root_sym(): i32 { let b: i32 = 9; return b; }\n"
        f2.write_text(f2_src)

        c = LspClient(bin_path)
        try:
            init1 = c.request(
                "initialize",
                {"processId": os.getpid(), "rootPath": str(root1), "capabilities": {}},
            )
            assert "capabilities" in init1["result"], init1
            c.notify("initialized", {})

            ws1 = c.request("workspace/symbol", {"query": "alpha_root_sym"})
            names1 = {s["name"] for s in ws1["result"]}
            assert "alpha_root_sym" in names1, ws1

            # Re-initialize with a different rootPath
            init2 = c.request(
                "initialize",
                {"processId": os.getpid(), "rootPath": str(root2), "capabilities": {}},
            )
            assert "capabilities" in init2["result"] or "error" in init2, init2

            uri2 = path_to_uri(f2)
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri2,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": f2_src,
                    }
                },
            )
            d2 = c.wait_for_diag(uri2)
            assert d2["params"]["diagnostics"] == [], d2

            sh = c.request("shutdown", {})
            assert sh["result"] is None
            c.notify("exit", {})
            rc = c.proc.wait(timeout=3.0)
            assert rc == 0, f"Expected clean exit 0 after re-init, got {rc}"
        finally:
            c.close()


def test_jsonrpc_framing_and_parser_hardening(bin_path: str):
    """[LSP-06..17] Malformed JSON, non-object JSON, bad numbers/control chars, bad framing."""
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        c = LspClient(bin_path)
        try:
            # 1. Malformed JSON -> -32700 Parse error
            c.send_framed_bytes(b"{bad json")
            r_bad = c._read_exact_msg(timeout=3.0)
            assert r_bad.get("error", {}).get("code") == -32700, f"Expected -32700, got {r_bad}"

            # 2. Non-object JSON ([1,2]) -> -32600 Invalid Request
            c.send_framed_bytes(b"[1,2]")
            r_arr = c._read_exact_msg(timeout=3.0)
            assert r_arr.get("error", {}).get("code") == -32600, f"Expected -32600, got {r_arr}"

            # 3. Invalid JSON numbers & unescaped control char -> rejected cleanly (-32700)
            bad_payloads = [
                b'{"jsonrpc":"2.0","id":101,"method":"x","params":{"a":-}}',
                b'{"jsonrpc":"2.0","id":102,"method":"x","params":{"a":1.}}',
                b'{"jsonrpc":"2.0","id":103,"method":"x","params":{"a":01}}',
                b'{"jsonrpc":"2.0","id":104,"method":"x","params":{"a":1e}}',
                b'{"jsonrpc":"2.0","id":105,"method":"x\x01y"}',
            ]
            for payload in bad_payloads:
                c.send_framed_bytes(payload)
                resp = c._read_exact_msg(timeout=3.0)
                assert resp.get("error", {}).get("code") == -32700, (
                    f"Expected -32700 for {payload!r}, got {resp}"
                )

            # Server remains alive and functional after malformed inputs
            init = c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            assert "capabilities" in init["result"], init
            c.notify("initialized", {})
            sh = c.request("shutdown", {})
            assert sh["result"] is None
            c.notify("exit", {})
            rc = c.proc.wait(timeout=3.0)
            assert rc == 0, f"Expected clean exit 0, got {rc}"
        finally:
            c.close()

        # 4. Duplicate Content-Length on dedicated fresh process -> rejected cleanly
        c_dup = LspClient(bin_path)
        try:
            c_dup.send_raw(b"Content-Length: 2\r\nContent-Length: 2\r\n\r\n{}")
            c_dup.proc.stdin.close()
            rc_dup = c_dup.proc.wait(timeout=3.0)
            err_dup = c_dup.stderr_text()
            assert rc_dup >= 0, f"Duplicate Content-Length crashed server (rc={rc_dup}): {err_dup}"
            assert "Sanitizer" not in err_dup, err_dup
        finally:
            c_dup.close()

        # 5. Trailing garbage in Content-Length on dedicated fresh process -> rejected cleanly
        c_tr = LspClient(bin_path)
        try:
            c_tr.send_raw(b"Content-Length: 2 trailing_junk\r\n\r\n{}")
            c_tr.proc.stdin.close()
            rc_tr = c_tr.proc.wait(timeout=3.0)
            err_tr = c_tr.stderr_text()
            assert rc_tr >= 0, f"Trailing garbage crashed server (rc={rc_tr}): {err_tr}"
            assert "Sanitizer" not in err_tr, err_tr
        finally:
            c_tr.close()


def test_uri_and_import_path_traversal(bin_path: str):
    """[LSP-18..19] file://localhost/ resolution, %00 URI rejection, import ../../../../etc/ traversal."""
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "local_ok.tnc"
        src = "proc main(): c_int {\n    let local_v: i32 = 42;\n    return local_v;\n}\n"
        f.write_text(src)

        trav_f = root / "trav.tnc"
        trav_src = "import ../../../../etc/\nproc main(): c_int { return 0; }\n"
        trav_f.write_text(trav_src)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})

            # 1. file://localhost/... URI resolves properly
            localhost_uri = "file://localhost" + quote(str(f.resolve()), safe="/:")
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": localhost_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            d_loc = c.wait_for_diag(localhost_uri)
            assert d_loc["params"]["diagnostics"] == [], d_loc
            hov = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": localhost_uri},
                    "position": {"line": 2, "character": 12},
                },
            )
            assert hov["result"] is not None
            assert "let local_v: i32" in hov["result"]["contents"]["value"], hov

            # 2. %00 in URI rejected safely without crashing
            nul_uri = "file://" + quote(str((root / "bad").resolve()), safe="/:") + "%00.tnc"
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": nul_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": "proc main(): c_int { return 0; }\n",
                    }
                },
            )
            nul_hov = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": nul_uri},
                    "position": {"line": 0, "character": 5},
                },
            )
            assert nul_hov.get("result") is None or "error" in nul_hov, nul_hov

            # 3. Import completion on `import ../../../../etc/` leaks no system directory entries
            trav_uri = path_to_uri(trav_f)
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": trav_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": trav_src,
                    }
                },
            )
            comp = c.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": trav_uri},
                    "position": {"line": 0, "character": 23},
                },
            )
            items = comp.get("result", {}).get("items", []) if isinstance(comp.get("result"), dict) else []
            labels = {it["label"] for it in items}
            leaked = labels & {"passwd", "hosts", "group", "shadow", "fstab", "hostname", "os-release"}
            assert not leaked, f"Import completion leaked system /etc entries: {leaked}"
        finally:
            c.close()


def test_utf16_crlf_and_foreign_diag_lifecycle(bin_path: str):
    """[LSP-20..25] UTF-16 offsets, CRLF incremental edit, didClose foreign diag clear, open-doc shadow."""
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)

        # 1. Multi-byte UTF-8 + emoji file for UTF-16 workspace/symbol column check
        utf16_f = root / "utf16.tnc"
        utf16_src = "/* café 🚀 */ pub proc greet(): i32 { return 1; }\n"
        utf16_f.write_text(utf16_src, encoding="utf-8")

        # 2. CRLF file for incremental didChange
        crlf_f = root / "crlf.tnc"
        crlf_src = "proc main(): c_int {\r\n    let x: i32 = 1;\r\n    return x;\r\n}\r\n"
        crlf_f.write_bytes(crlf_src.encode("utf-8"))

        # 3. Foreign diag files for didClose clearing
        bad_dep = root / "bad_dep.tnc"
        bad_dep.write_text("pub proc broken(): i32 { return missing_ident; }\n")
        caller = root / "caller.tnc"
        caller_src = "import bad_dep;\nproc main(): c_int { return bad_dep.broken(); }\n"
        caller.write_text(caller_src)

        # 4. Stale disk symbol shadowing
        shadow_f = root / "shadow.tnc"
        shadow_disk = "pub proc old_disk_sym(): i32 { return 1; }\n"
        shadow_live = "pub proc new_live_sym(): i32 { return 2; }\n"
        shadow_f.write_text(shadow_disk)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})

            # Check 1: UTF-16 workspace/symbol column offset for `greet`
            prefix = "/* café 🚀 */ pub proc "
            expected_col = len(prefix.encode("utf-16-le")) // 2  # 23 (not 26 UTF-8 bytes)
            ws_greet = c.request("workspace/symbol", {"query": "greet"})
            greet_syms = [s for s in ws_greet["result"] if s["name"] == "greet"]
            assert greet_syms, f"Missing greet in workspace/symbol: {ws_greet}"
            start_col = greet_syms[0]["location"]["range"]["start"]["character"]
            end_col = greet_syms[0]["location"]["range"]["end"]["character"]
            assert start_col == expected_col and end_col == expected_col + len("greet"), (
                f"Expected UTF-16 range {expected_col}..{expected_col + 5}, got {start_col}..{end_col}"
            )

            # Check 2: Incremental didChange at end of CRLF line does not split \r\n
            crlf_uri = path_to_uri(crlf_f)
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": crlf_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": crlf_src,
                    }
                },
            )
            d_crlf0 = c.wait_for_diag(crlf_uri)
            assert d_crlf0["params"]["diagnostics"] == [], d_crlf0

            # Insert at end of line 1 (`    let x: i32 = 1;` has length 19, followed by \r\n)
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": crlf_uri, "version": 2},
                    "contentChanges": [
                        {
                            "range": {
                                "start": {"line": 1, "character": 19},
                                "end": {"line": 1, "character": 19},
                            },
                            "text": " // ok",
                        }
                    ],
                },
            )
            # Also try inserting at col 26 (clamped at line end before \r\n, must not split \r\n)
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": crlf_uri, "version": 3},
                    "contentChanges": [
                        {
                            "range": {
                                "start": {"line": 1, "character": 26},
                                "end": {"line": 1, "character": 26},
                            },
                            "text": "!",
                        }
                    ],
                },
            )
            hov_crlf = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": crlf_uri},
                    "position": {"line": 2, "character": 11},
                },
            )
            assert hov_crlf["result"] is not None
            assert "let x: i32" in hov_crlf["result"]["contents"]["value"], hov_crlf
            d_crlf1 = c.wait_for_diag(crlf_uri, predicate=lambda ds: len(ds) == 0, timeout=2.0)
            assert d_crlf1["params"]["diagnostics"] == []

            # Check 3: didClose clears published foreign diagnostics
            caller_uri = path_to_uri(caller)
            bad_dep_uri = path_to_uri(bad_dep)
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": caller_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": caller_src,
                    }
                },
            )
            d_for = c.wait_for_diag(bad_dep_uri, predicate=lambda ds: len(ds) > 0)
            assert any("missing_ident" in d["message"] for d in d_for["params"]["diagnostics"]), d_for

            c.notify("textDocument/didClose", {"textDocument": {"uri": caller_uri}})
            d_for_clr = c.wait_for_diag(bad_dep_uri, predicate=lambda ds: len(ds) == 0)
            assert d_for_clr["params"]["diagnostics"] == []

            # Check 4: Open document edits shadow stale disk workspace/symbol entries
            shadow_uri = path_to_uri(shadow_f)
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": shadow_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": shadow_disk,
                    }
                },
            )
            c.wait_for_diag(shadow_uri)
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": shadow_uri, "version": 2},
                    "contentChanges": [{"text": shadow_live}],
                },
            )
            # Trigger flush on shadow_uri
            c.wait_for_diag(shadow_uri, predicate=lambda ds: len(ds) == 0, timeout=2.0)

            ws_old = c.request("workspace/symbol", {"query": "old_disk_sym"})
            old_names = {s["name"] for s in ws_old["result"]}
            assert "old_disk_sym" not in old_names, f"Stale disk symbol leaked: {ws_old}"

            ws_new = c.request("workspace/symbol", {"query": "new_live_sym"})
            new_names = {s["name"] for s in ws_new["result"]}
            assert "new_live_sym" in new_names, f"Missing live edited symbol: {ws_new}"
        finally:
            c.close()



def test_nonblocking_large_burst(bin_path: str):
    """[P1] >150 KiB didOpen + rapid pipelined requests without draining stdout -> zero deadlock."""
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "burst.tnc"
        uri = path_to_uri(f)

        # Generate >150 KiB of valid tinoc source (~185 KiB)
        n_procs = 2600
        lines = [
            f"proc filler_{i}(a: i32): i32 {{ let v: i32 = a + {i}; return v; }}"
            for i in range(n_procs)
        ]
        lines.extend(
            [
                "proc main(): c_int {",
                "    let target: i32 = filler_0(1);",
                "    return target;",
                "}",
            ]
        )
        big_src = "\n".join(lines) + "\n"
        assert len(big_src.encode("utf-8")) > 150 * 1024, len(big_src)
        f.write_text(big_src)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})

            # Send >150 KiB didOpen + 10 pipelined requests WITHOUT draining stdout first
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": big_src,
                    }
                },
            )
            req_ids = []
            target_line = n_procs + 2
            for k in range(10):
                rid = c._next_id
                c._next_id += 1
                req_ids.append(rid)
                if k % 2 == 0:
                    c.send(
                        {
                            "jsonrpc": "2.0",
                            "id": rid,
                            "method": "textDocument/hover",
                            "params": {
                                "textDocument": {"uri": uri},
                                "position": {"line": target_line, "character": 12},
                            },
                        }
                    )
                else:
                    c.send(
                        {
                            "jsonrpc": "2.0",
                            "id": rid,
                            "method": "textDocument/documentSymbol",
                            "params": {"textDocument": {"uri": uri}},
                        }
                    )

            got = {}
            deadline = time.monotonic() + 20.0
            while len(got) < len(req_ids) and time.monotonic() < deadline:
                msg = c._read_exact_msg(timeout=max(0.5, deadline - time.monotonic()))
                if "id" in msg and msg["id"] in req_ids:
                    got[msg["id"]] = msg
                else:
                    c.notifications.append(msg)

            assert len(got) == len(req_ids), (
                f"Expected {len(req_ids)} pipelined responses, got {len(got)}"
            )
            for idx, rid in enumerate(req_ids):
                resp = got[rid]
                assert "error" not in resp, f"Pipelined req {rid} failed: {resp}"
                if idx % 2 == 0:
                    assert resp["result"] is not None, resp
                    assert "let target: i32" in resp["result"]["contents"]["value"], resp
                else:
                    assert isinstance(resp["result"], list) and len(resp["result"]) > n_procs, (
                        len(resp.get("result", []))
                    )
            return f"{len(big_src) // 1024} KiB + {len(req_ids)} pipelined"
        finally:
            c.close()


def test_cancel_request(bin_path: str):
    """[P1] $/cancelRequest returns -32800 and leaves server healthy."""
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "cancel.tnc"
        uri = path_to_uri(f)
        src = "proc main(): c_int {\n    let val: i32 = 7;\n    return val;\n}\n"
        f.write_text(src)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            c.wait_for_diag(uri)

            # 1. Pre-cancel request ID before sending the request
            cancel_id1 = c._next_id
            c._next_id += 1
            c.notify("$/cancelRequest", {"id": cancel_id1})
            c.send(
                {
                    "jsonrpc": "2.0",
                    "id": cancel_id1,
                    "method": "textDocument/hover",
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": {"line": 2, "character": 12},
                    },
                }
            )
            resp1 = None
            deadline = time.monotonic() + 5.0
            while resp1 is None and time.monotonic() < deadline:
                msg = c._read_exact_msg(timeout=2.0)
                if msg.get("id") == cancel_id1:
                    resp1 = msg
                else:
                    c.notifications.append(msg)
            assert resp1 is not None and resp1.get("error", {}).get("code") == -32800, (
                f"Expected -32800 for cancelled hover, got {resp1}"
            )

            # 2. Pre-cancel a second request (references)
            cancel_id2 = c._next_id
            c._next_id += 1
            c.notify("$/cancelRequest", {"id": cancel_id2})
            c.send(
                {
                    "jsonrpc": "2.0",
                    "id": cancel_id2,
                    "method": "textDocument/references",
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": {"line": 2, "character": 12},
                        "context": {"includeDeclaration": True},
                    },
                }
            )
            resp2 = None
            deadline = time.monotonic() + 5.0
            while resp2 is None and time.monotonic() < deadline:
                msg = c._read_exact_msg(timeout=2.0)
                if msg.get("id") == cancel_id2:
                    resp2 = msg
                else:
                    c.notifications.append(msg)
            assert resp2 is not None and resp2.get("error", {}).get("code") == -32800, (
                f"Expected -32800 for cancelled references, got {resp2}"
            )

            # 3. Server stays healthy for subsequent requests
            ok = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 2, "character": 12},
                },
            )
            assert ok.get("result") is not None
            assert "let val: i32" in ok["result"]["contents"]["value"], ok

            sh = c.request("shutdown", {})
            assert sh["result"] is None
            c.notify("exit", {})
            assert c.proc.wait(timeout=3.0) == 0
        finally:
            c.close()


def test_position_encoding_negotiation(bin_path: str):
    """[P1] initialize advertises positionEncoding: utf-16."""
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        for client_caps in (
            {"general": {"positionEncodings": ["utf-8", "utf-16"]}},
            {},
        ):
            c = LspClient(bin_path)
            try:
                init = c.request(
                    "initialize",
                    {"rootUri": path_to_uri(root), "capabilities": client_caps},
                )
                caps = init["result"]["capabilities"]
                assert caps.get("positionEncoding") == "utf-16", (
                    f"Expected positionEncoding='utf-16' for caps={client_caps}, got {caps.get('positionEncoding')!r}"
                )
                c.notify("initialized", {})
                sh = c.request("shutdown", {})
                assert sh["result"] is None
                c.notify("exit", {})
                assert c.proc.wait(timeout=3.0) == 0
            finally:
                c.close()


def test_rich_diagnostics_and_related_info(bin_path: str):
    """[P1] Rich diagnostics: W001 severity=4, tags=[1], version, _-prefix suppression, relatedInformation."""
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "rich_diag.tnc"
        uri = path_to_uri(f)
        src_v1 = (
            "proc main(): c_int {\n"
            "    let unused_val: i32 = 42;\n"
            "    let _ignored: i32 = 99;\n"
            "    let used_val: i32 = 1;\n"
            "    return used_val;\n"
            "}\n"
        )
        f.write_text(src_v1)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src_v1,
                    }
                },
            )
            d1 = c.wait_for_diag(uri)
            assert d1["params"].get("version") == 1, d1
            diags1 = d1["params"]["diagnostics"]
            assert [d for d in diags1 if d.get("severity", 1) == 1] == [], diags1

            w001 = [d for d in diags1 if d.get("code") == "W001"]
            assert len(w001) == 1, f"Expected exactly 1 W001 diagnostic, got {diags1}"
            assert w001[0]["severity"] == 4, w001[0]
            assert w001[0].get("tags") == [1], w001[0]
            assert "unused_val" in w001[0]["message"], w001[0]
            assert not any("_ignored" in d["message"] for d in diags1), diags1
            assert not any("'used_val'" in d["message"] for d in diags1), diags1

            # Version 2: duplicate definition -> error with relatedInformation pointing to first decl
            src_v2 = (
                "proc main(): c_int {\n"
                "    let dup: i32 = 1;\n"
                "    let dup: i32 = 2;\n"
                "    return dup;\n"
                "}\n"
            )
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": src_v2}],
                },
            )
            d2 = c.wait_for_diag(
                uri,
                predicate=lambda ds: any(d.get("severity") == 1 for d in ds),
                timeout=3.0,
            )
            assert d2["params"].get("version") == 2, d2
            rel_diags = [
                d
                for d in d2["params"]["diagnostics"]
                if d.get("severity") == 1 and d.get("relatedInformation")
            ]
            assert rel_diags, f"Expected relatedInformation on duplicate decl: {d2}"
            rel0 = rel_diags[0]["relatedInformation"][0]
            assert rel0["location"]["uri"] == uri, rel0
            rng = rel0["location"]["range"]
            assert rng["start"]["line"] == 1 and rng["end"]["character"] >= rng["start"]["character"], rel0
            assert isinstance(rel0.get("message"), str) and len(rel0["message"]) > 0, rel0
        finally:
            c.close()


def test_foreign_diag_ownership(bin_path: str):
    """[P1] Foreign-diagnostic ownership: open dep protection & multi-importer refcounting."""
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)

        # Part A: Open broken dep.tnc + open main.tnc importing it
        dep_f = root / "dep.tnc"
        dep_src = "pub proc broken(): i32 { return undef_dep; }\n"
        dep_f.write_text(dep_src)
        dep_uri = path_to_uri(dep_f)

        main_f = root / "main.tnc"
        main_src = "import dep;\nproc main(): c_int { return dep.broken(); }\n"
        main_f.write_text(main_src)
        main_uri = path_to_uri(main_f)

        # Part B: Unopened broken c.tnc imported by two open importers a.tnc & b.tnc
        c_f = root / "c.tnc"
        c_f.write_text("pub proc fail_c(): i32 { return undef_c; }\n")
        c_uri = path_to_uri(c_f)

        a_f = root / "a.tnc"
        a_src = "import c;\nproc main(): c_int { return c.fail_c(); }\n"
        a_f.write_text(a_src)
        a_uri = path_to_uri(a_f)

        b_f = root / "b.tnc"
        b_src = "import c;\nproc main(): c_int { return c.fail_c(); }\n"
        b_f.write_text(b_src)
        b_uri = path_to_uri(b_f)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})

            # Part A: open dep.tnc first, then open main.tnc, then close main.tnc
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": dep_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": dep_src,
                    }
                },
            )
            d_dep = c.wait_for_diag(dep_uri, predicate=lambda ds: len(ds) > 0)
            assert any("undef_dep" in d["message"] for d in d_dep["params"]["diagnostics"]), d_dep

            c.notifications.clear()
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": main_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": main_src,
                    }
                },
            )
            c.wait_for_diag(main_uri)
            c.drain_notifications(120)
            # main.tnc must not overwrite open dep.tnc diagnostics
            dep_overwrites = [
                n
                for n in c.notifications
                if n.get("method") == "textDocument/publishDiagnostics"
                and n.get("params", {}).get("uri") == dep_uri
            ]
            assert not dep_overwrites, f"main.tnc overwrote open dep.tnc diags: {dep_overwrites}"

            # Closing main.tnc must NOT clear open dep.tnc diagnostics
            c.notifications.clear()
            c.notify("textDocument/didClose", {"textDocument": {"uri": main_uri}})
            c.drain_notifications(120)
            dep_clears = [
                n
                for n in c.notifications
                if n.get("method") == "textDocument/publishDiagnostics"
                and n.get("params", {}).get("uri") == dep_uri
                and n.get("params", {}).get("diagnostics") == []
            ]
            assert not dep_clears, f"Closing main.tnc cleared open dep.tnc diags: {dep_clears}"

            # Part B: a.tnc and b.tnc both import unopened broken c.tnc
            c.notifications.clear()
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": a_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": a_src,
                    }
                },
            )
            dc1 = c.wait_for_diag(c_uri, predicate=lambda ds: len(ds) > 0)
            assert any("undef_c" in d["message"] for d in dc1["params"]["diagnostics"]), dc1

            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": b_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": b_src,
                    }
                },
            )
            c.wait_for_diag(b_uri)
            c.drain_notifications(100)

            # Closing a.tnc must NOT clear c.tnc (b.tnc still imports it)
            c.notifications.clear()
            c.notify("textDocument/didClose", {"textDocument": {"uri": a_uri}})
            c.drain_notifications(150)
            c_premature_clr = [
                n
                for n in c.notifications
                if n.get("method") == "textDocument/publishDiagnostics"
                and n.get("params", {}).get("uri") == c_uri
                and n.get("params", {}).get("diagnostics") == []
            ]
            assert not c_premature_clr, (
                f"Closing a.tnc prematurely cleared c.tnc while b.tnc still open: {c_premature_clr}"
            )

            # Closing b.tnc MUST clear c.tnc to []
            c.notify("textDocument/didClose", {"textDocument": {"uri": b_uri}})
            dc_clr = c.wait_for_diag(c_uri, predicate=lambda ds: len(ds) == 0, timeout=3.0)
            assert dc_clr["params"]["diagnostics"] == []
        finally:
            c.close()


def test_generic_proc_body_indexing(bin_path: str):
    """[P2] Uninstantiated generic proc body supports hover, def, refs, semanticTokens with 0 errors."""
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "uninst_gen.tnc"
        uri = path_to_uri(f)
        src = (
            "pub proc identity(val: $T): $T {\n"
            "    let copy: $T = val;\n"
            "    return copy;\n"
            "}\n"
            "proc main(): c_int {\n"
            "    return 0;\n"
            "}\n"
        )
        f.write_text(src)

        c = LspClient(bin_path)
        try:
            init = c.request(
                "initialize", {"rootUri": path_to_uri(root), "capabilities": {}}
            )
            legend = init["result"]["capabilities"]["semanticTokensProvider"]["legend"][
                "tokenTypes"
            ]
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            d0 = c.wait_for_diag(uri)
            errs = [d for d in d0["params"]["diagnostics"] if d.get("severity", 1) == 1]
            assert errs == [], f"Unexpected errors in uninstantiated generic proc: {errs}"

            # 1. Hover on `copy` inside `return copy;` (line 2, col 12)
            hov_copy = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 2, "character": 12},
                },
            )
            assert hov_copy["result"] is not None, hov_copy
            assert "copy" in hov_copy["result"]["contents"]["value"], hov_copy

            # 2. Go-to-definition on `copy` -> line 1
            def_copy = c.request(
                "textDocument/definition",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 2, "character": 12},
                },
            )
            assert def_copy["result"] is not None, def_copy
            assert def_copy["result"]["range"]["start"]["line"] == 1, def_copy

            # 3. References on `copy` -> decl (line 1) + use (line 2)
            refs_copy = c.request(
                "textDocument/references",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 2, "character": 12},
                    "context": {"includeDeclaration": True},
                },
            )
            ref_lines = {r["range"]["start"]["line"] for r in refs_copy["result"]}
            assert {1, 2}.issubset(ref_lines), refs_copy

            # 4. Hover on `val` inside `let copy: $T = val;` (line 1, col 20)
            hov_val = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 1, "character": 20},
                },
            )
            assert hov_val["result"] is not None, hov_val
            assert "val" in hov_val["result"]["contents"]["value"], hov_val

            # 5. Semantic tokens include typeParameter + variable + parameter
            toks = c.request(
                "textDocument/semanticTokens/full", {"textDocument": {"uri": uri}}
            )
            data = toks["result"]["data"]
            seen = {legend[data[i + 3]] for i in range(0, len(data), 5)}
            assert {"typeParameter", "variable", "parameter"}.issubset(seen), seen
        finally:
            c.close()


def test_lexical_block_scope_precision(bin_path: str):
    """[P2] Shadowed locals in nested and sibling {} blocks are distinguished in hover and rename."""
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "scopes.tnc"
        uri = path_to_uri(f)
        src = (
            "proc main(): c_int {\n"
            "    let x: i32 = 1;\n"
            "    mut acc: i32 = x;\n"
            "    {\n"
            "        let x: bool = true;\n"
            "        if x {\n"
            "            acc += 1;\n"
            "        }\n"
            "    }\n"
            "    {\n"
            "        let x: i64 = 100;\n"
            "        acc += @cast(i32, x);\n"
            "    }\n"
            "    return acc + x;\n"
            "}\n"
        )
        f.write_text(src)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            d0 = c.wait_for_diag(uri)
            assert d0["params"]["diagnostics"] == [], d0

            # Hover on outer `x` (line 13, col 17) -> i32
            h_outer = c.request(
                "textDocument/hover",
                {"textDocument": {"uri": uri}, "position": {"line": 13, "character": 17}},
            )
            assert "let x: i32" in h_outer["result"]["contents"]["value"], h_outer

            # Hover on first inner `x` (line 5, col 11) -> bool
            h_inner1 = c.request(
                "textDocument/hover",
                {"textDocument": {"uri": uri}, "position": {"line": 5, "character": 11}},
            )
            assert "let x: bool" in h_inner1["result"]["contents"]["value"], h_inner1

            # Hover on second inner `x` (line 11, col 26) -> i64
            h_inner2 = c.request(
                "textDocument/hover",
                {"textDocument": {"uri": uri}, "position": {"line": 11, "character": 26}},
            )
            assert "let x: i64" in h_inner2["result"]["contents"]["value"], h_inner2

            # Rename first inner `x` -> touches ONLY lines 4 and 5
            rn1 = c.request(
                "textDocument/rename",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 5, "character": 11},
                    "newName": "flag",
                },
            )
            rn1_lines = {e["range"]["start"]["line"] for e in rn1["result"]["changes"][uri]}
            assert rn1_lines == {4, 5}, f"Expected rename on lines {{4, 5}}, got {rn1_lines}"

            # Rename outer `x` -> touches ONLY lines 1, 2, 13
            rn_out = c.request(
                "textDocument/rename",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 13, "character": 17},
                    "newName": "outer_x",
                },
            )
            rn_out_lines = {
                e["range"]["start"]["line"] for e in rn_out["result"]["changes"][uri]
            }
            assert rn_out_lines == {1, 2, 13}, (
                f"Expected outer rename on lines {{1, 2, 13}}, got {rn_out_lines}"
            )
        finally:
            c.close()


def test_resilient_parser_and_sema_recovery(bin_path: str):
    """[P2] Type error in stmt 1 and syntax error in proc 1 still allow hover/def/completion after."""
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})

            # Part A: Sema type-error recovery within the same proc
            f_sema = root / "sema_rec.tnc"
            uri_sema = path_to_uri(f_sema)
            src_sema = (
                "struct Pair { first: i32; second: i32; }\n"
                "proc main(): c_int {\n"
                '    let bad: i32 = "wrong_type";\n'
                "    let good: i32 = 42;\n"
                "    let p: Pair = .{ .first = good, .second = 7 };\n"
                "    return p.first + bad;\n"
                "}\n"
            )
            f_sema.write_text(src_sema)
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri_sema,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src_sema,
                    }
                },
            )
            ds = c.wait_for_diag(uri_sema, predicate=lambda d: len(d) > 0)
            assert any(d.get("severity") == 1 for d in ds["params"]["diagnostics"]), ds

            hov_g = c.request(
                "textDocument/hover",
                {"textDocument": {"uri": uri_sema}, "position": {"line": 4, "character": 31}},
            )
            assert hov_g["result"] is not None
            assert "let good: i32" in hov_g["result"]["contents"]["value"], hov_g

            def_g = c.request(
                "textDocument/definition",
                {"textDocument": {"uri": uri_sema}, "position": {"line": 4, "character": 31}},
            )
            assert def_g["result"] is not None
            assert def_g["result"]["range"]["start"]["line"] == 3, def_g

            comp_p = c.request(
                "textDocument/completion",
                {"textDocument": {"uri": uri_sema}, "position": {"line": 5, "character": 13}},
            )
            plabels = {it["label"] for it in comp_p["result"]["items"]}
            assert "first" in plabels and "second" in plabels, plabels

            # Part B: Parser syntax-error recovery across procs
            f_parse = root / "parse_rec.tnc"
            uri_parse = path_to_uri(f_parse)
            src_parse = (
                "proc broken_fn(): i32 {\n"
                "    let a = ;\n"
                "    return 0;\n"
                "}\n"
                "proc healthy_fn(n: i32): i32 {\n"
                "    let res: i32 = n + 1;\n"
                "    return res;\n"
                "}\n"
            )
            f_parse.write_text(src_parse)
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri_parse,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src_parse,
                    }
                },
            )
            dp = c.wait_for_diag(uri_parse, predicate=lambda d: len(d) > 0)
            assert any(d.get("severity") == 1 for d in dp["params"]["diagnostics"]), dp

            hov_r = c.request(
                "textDocument/hover",
                {"textDocument": {"uri": uri_parse}, "position": {"line": 6, "character": 12}},
            )
            assert hov_r["result"] is not None
            assert "let res: i32" in hov_r["result"]["contents"]["value"], hov_r

            def_r = c.request(
                "textDocument/definition",
                {"textDocument": {"uri": uri_parse}, "position": {"line": 6, "character": 12}},
            )
            assert def_r["result"] is not None
            assert def_r["result"]["range"]["start"]["line"] == 5, def_r
        finally:
            c.close()


def test_reverse_dep_invalidation_and_export_cache(bin_path: str):
    """[P2] Body-only edit keeps importer clean; interface edit dirties importer; didClose reverts."""
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        dep_f = root / "dep.tnc"
        dep_disk = "pub proc calc(x: i32): i32 {\n    return x + 1;\n}\n"
        dep_f.write_text(dep_disk)
        dep_uri = path_to_uri(dep_f)

        main_f = root / "main.tnc"
        main_src = "import dep;\nproc main(): c_int {\n    return dep.calc(5);\n}\n"
        main_f.write_text(main_src)
        main_uri = path_to_uri(main_f)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})

            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": dep_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": dep_disk,
                    }
                },
            )
            assert c.wait_for_diag(dep_uri)["params"]["diagnostics"] == []

            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": main_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": main_src,
                    }
                },
            )
            assert c.wait_for_diag(main_uri)["params"]["diagnostics"] == []

            # 1. Body-only edit in dep.tnc -> main.tnc stays clean (no cascading errors)
            c.notifications.clear()
            dep_body = "pub proc calc(x: i32): i32 {\n    return x + 2;\n}\n"
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": dep_uri, "version": 2},
                    "contentChanges": [{"text": dep_body}],
                },
            )
            d_dep2 = c.wait_for_diag(dep_uri, timeout=3.0)
            assert d_dep2["params"]["diagnostics"] == [], d_dep2
            c.drain_notifications(120)
            main_errs = [
                n
                for n in c.notifications
                if n.get("method") == "textDocument/publishDiagnostics"
                and n.get("params", {}).get("uri") == main_uri
                and any(d.get("severity", 1) == 1 for d in n["params"]["diagnostics"])
            ]
            assert not main_errs, f"Body-only edit triggered errors in main.tnc: {main_errs}"

            # 2. Interface-changing edit in dep.tnc -> main.tnc automatically gets type error
            dep_iface = "pub proc calc(x: str): i32 {\n    return 0;\n}\n"
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": dep_uri, "version": 3},
                    "contentChanges": [{"text": dep_iface}],
                },
            )
            d_main_err = c.wait_for_diag(
                main_uri,
                predicate=lambda ds: any(d.get("severity", 1) == 1 for d in ds),
                timeout=3.0,
            )
            assert any(d.get("severity", 1) == 1 for d in d_main_err["params"]["diagnostics"]), (
                d_main_err
            )

            # 3. Closing dep.tnc reverts main.tnc to on-disk dep.tnc -> errors clear
            c.notify("textDocument/didClose", {"textDocument": {"uri": dep_uri}})
            d_main_ok = c.wait_for_diag(
                main_uri,
                predicate=lambda ds: all(d.get("severity", 1) != 1 for d in ds),
                timeout=3.0,
            )
            assert [
                d for d in d_main_ok["params"]["diagnostics"] if d.get("severity", 1) == 1
            ] == [], d_main_ok
        finally:
            c.close()


def test_pkg_visibility_completions(bin_path: str):
    """[P2] Same-package pkg procs/fields appear in completion while private ones do not."""
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        helper_f = root / "helper.tnc"
        helper_f.write_text(
            "pub proc pub_fn(): i32 { return 1; }\n"
            "pkg proc pkg_fn(): i32 { return 2; }\n"
            "proc priv_fn(): i32 { return 3; }\n"
            "pub struct Bag {\n"
            "    pub pub_f: i32;\n"
            "    pkg pkg_f: i32;\n"
            "    priv_f: i32;\n"
            "}\n"
            "pub proc make_bag(): Bag {\n"
            "    return .{ .pub_f = 1, .pkg_f = 2, .priv_f = 3 };\n"
            "}\n"
        )
        main_f = root / "main.tnc"
        main_src = (
            "import helper;\n"
            "proc main(): c_int {\n"
            "    let b = helper.make_bag();\n"
            "    let a = helper.pub_fn();\n"
            "    return a + b.pub_f;\n"
            "}\n"
        )
        main_f.write_text(main_src)
        main_uri = path_to_uri(main_f)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": main_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": main_src,
                    }
                },
            )
            d0 = c.wait_for_diag(main_uri)
            assert [
                d for d in d0["params"]["diagnostics"] if d.get("severity", 1) == 1
            ] == [], d0

            # 1. Module completion `helper.` -> includes pub_fn & pkg_fn, excludes priv_fn
            comp_mod = c.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 3, "character": 19},
                },
            )
            mod_labels = {it["label"] for it in comp_mod["result"]["items"]}
            assert "pub_fn" in mod_labels and "pkg_fn" in mod_labels, mod_labels
            assert "priv_fn" not in mod_labels, f"Private proc leaked: {mod_labels}"

            # 2. Struct field completion `b.` -> includes pub_f & pkg_f, excludes priv_f
            comp_st = c.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 4, "character": 17},
                },
            )
            st_labels = {it["label"] for it in comp_st["result"]["items"]}
            assert "pub_f" in st_labels and "pkg_f" in st_labels, st_labels
            assert "priv_f" not in st_labels, f"Private field leaked: {st_labels}"
        finally:
            c.close()


def test_root_jail_symlink_and_mod_sym_id(bin_path: str):
    """[P2] Root-jail path traversal/symlink safety + module sym_id vs line-0 symbol."""
    with tempfile.TemporaryDirectory() as td:
        base = Path(td)
        outside = base / "outside"
        outside.mkdir()
        secret_f = outside / "secret.tnc"
        secret_f.write_text("pub proc outside_secret(): i32 { return 99; }\n")

        root = base / "ws"
        root.mkdir()
        (root / "escape_link.tnc").symlink_to(secret_f)
        (root / "escape_dir").symlink_to(outside)

        util_f = root / "util.tnc"
        util_src = "pub proc first_fn(): i32 { return 7; }\n"
        util_f.write_text(util_src)
        util_uri = path_to_uri(util_f)

        main_f = root / "main.tnc"
        main_src = (
            "import util;\n"
            "proc main(): c_int {\n"
            "    return util.first_fn();\n"
            "}\n"
        )
        main_f.write_text(main_src)
        main_uri = path_to_uri(main_f)

        trav_f = root / "trav.tnc"
        trav_src = (
            "import .escape_dir.\n"
            "import ..\n"
            "import escape_link : \n"
            "proc main(): c_int { return 0; }\n"
        )
        trav_f.write_text(trav_src)
        trav_uri = path_to_uri(trav_f)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})

            # 1. Symlink / traversal outside workspace root must not leak or crash
            ws_sec = c.request("workspace/symbol", {"query": "outside_secret"})
            sec_names = {s["name"] for s in ws_sec["result"]}
            assert "outside_secret" not in sec_names, (
                f"Symlink escaped workspace root in workspace/symbol: {ws_sec}"
            )

            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": trav_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": trav_src,
                    }
                },
            )
            # 1a. Relative symlink dir `import .escape_dir.`
            comp_esc = c.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": trav_uri},
                    "position": {"line": 0, "character": 19},
                },
            )
            esc_items = (
                comp_esc.get("result", {}).get("items", [])
                if isinstance(comp_esc.get("result"), dict)
                else []
            )
            esc_labels = {it["label"] for it in esc_items}
            assert "secret" not in esc_labels and "outside_secret" not in esc_labels, (
                f"Relative symlink dir leaked outside files: {esc_labels}"
            )

            # 1b. Relative parent traversal `import ..` above workspace root
            comp_up = c.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": trav_uri},
                    "position": {"line": 1, "character": 9},
                },
            )
            up_items = (
                comp_up.get("result", {}).get("items", [])
                if isinstance(comp_up.get("result"), dict)
                else []
            )
            up_labels = {it["label"] for it in up_items}
            assert "outside" not in up_labels and "secret" not in up_labels, (
                f"Parent traversal leaked outside workspace root: {up_labels}"
            )

            # 1c. Selective import through symlink file `import escape_link : `
            comp_sel = c.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": trav_uri},
                    "position": {"line": 2, "character": 21},
                },
            )
            sel_items = (
                comp_sel.get("result", {}).get("items", [])
                if isinstance(comp_sel.get("result"), dict)
                else []
            )
            sel_labels = {it["label"] for it in sel_items}
            assert "outside_secret" not in sel_labels, (
                f"Symlink file leaked outside symbol: {sel_labels}"
            )

            # 2. Module sym_id must not collide with line-0 symbol in util.tnc
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": util_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": util_src,
                    }
                },
            )
            assert c.wait_for_diag(util_uri)["params"]["diagnostics"] == []

            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": main_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": main_src,
                    }
                },
            )
            assert c.wait_for_diag(main_uri)["params"]["diagnostics"] == []

            # References on module `util` in `util.first_fn()` (line 2, col 12)
            refs_mod = c.request(
                "textDocument/references",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 2, "character": 12},
                    "context": {"includeDeclaration": True},
                },
            )
            # Must NOT include `first_fn` definition at util.tnc line 0 col 9
            for loc in refs_mod["result"]:
                if loc["uri"] == util_uri:
                    assert loc["range"]["start"]["character"] != 9, (
                        f"Module sym_id collided with line-0 symbol first_fn: {refs_mod}"
                    )

            # References on `first_fn` in `util.first_fn()` (line 2, col 18)
            refs_fn = c.request(
                "textDocument/references",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 2, "character": 18},
                    "context": {"includeDeclaration": True},
                },
            )
            # Must include util.tnc line 0 and main.tnc line 2, and NOT `import util;` (main line 0)
            fn_locs = [(r["uri"], r["range"]["start"]["line"]) for r in refs_fn["result"]]
            assert (util_uri, 0) in fn_locs and (main_uri, 2) in fn_locs, fn_locs
            assert (main_uri, 0) not in fn_locs, (
                f"first_fn refs collided with module import: {fn_locs}"
            )
        finally:
            c.close()


def test_multi_root_workspace_folders(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        base = Path(td)
        root_a = base / "root_a"
        root_b = base / "root_b"
        root_c = base / "root_c"
        root_a.mkdir()
        root_b.mkdir()
        root_c.mkdir()

        (root_a / "alpha.tnc").write_text("pub proc alpha_fn(): i32 { return 1; }\n")
        (root_b / "beta.tnc").write_text("pub proc beta_fn(): i32 { return 2; }\n")
        (root_c / "gamma.tnc").write_text("pub proc gamma_fn(): i32 { return 3; }\n")

        c = LspClient(bin_path)
        try:
            init = c.request(
                "initialize",
                {
                    "workspaceFolders": [
                        {"uri": path_to_uri(root_a), "name": "root_a"},
                        {"uri": path_to_uri(root_b), "name": "root_b"},
                    ],
                    "capabilities": {},
                },
            )
            ws_cap = init["result"]["capabilities"].get("workspace", {})
            assert ws_cap.get("workspaceFolders", {}).get("supported") is True, init
            c.notify("initialized", {})

            ws1 = c.request("workspace/symbol", {"query": ""})
            names1 = {s["name"] for s in ws1["result"]}
            assert "alpha_fn" in names1 and "beta_fn" in names1, names1
            assert "gamma_fn" not in names1, names1

            # Add root_c and remove root_b
            c.notify(
                "workspace/didChangeWorkspaceFolders",
                {
                    "event": {
                        "added": [{"uri": path_to_uri(root_c), "name": "root_c"}],
                        "removed": [{"uri": path_to_uri(root_b), "name": "root_b"}],
                    }
                },
            )

            ws2 = c.request("workspace/symbol", {"query": ""})
            names2 = {s["name"] for s in ws2["result"]}
            assert "alpha_fn" in names2 and "gamma_fn" in names2, names2
            assert "beta_fn" not in names2, names2
        finally:
            c.close()


def test_lexer_ws_indexer_and_watched_files(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        tricky = root / "tricky.tnc"
        tricky.write_text(
            "// pub proc fake_line_comment(): void {}\n"
            "/* pub proc fake_block_comment(): void {} */\n"
            'pub proc real_sym(): i32 {\n'
            '    let s: str = "pub proc fake_in_string(): void {}";\n'
            "    return 1;\n"
            "}\n"
        )

        c = LspClient(bin_path)
        try:
            c.request(
                "initialize",
                {
                    "workspaceFolders": [{"uri": path_to_uri(root), "name": "proj"}],
                    "capabilities": {},
                },
            )
            c.notify("initialized", {})

            ws0 = c.request("workspace/symbol", {"query": ""})
            names0 = {s["name"] for s in ws0["result"]}
            assert "real_sym" in names0, names0
            assert "fake_line_comment" not in names0, names0
            assert "fake_block_comment" not in names0, names0
            assert "fake_in_string" not in names0, names0

            # 1. Created (type=1)
            watched = root / "watched.tnc"
            watched.write_text("pub proc watched_v1(): i32 { return 10; }\n")
            c.notify(
                "workspace/didChangeWatchedFiles",
                {"changes": [{"uri": path_to_uri(watched), "type": 1}]},
            )
            ws1 = c.request("workspace/symbol", {"query": "watched"})
            names1 = {s["name"] for s in ws1["result"]}
            assert "watched_v1" in names1, names1

            # 2. Changed (type=2)
            watched.write_text("pub proc watched_v2(x: i32): i32 { return x + 20; }\n")
            c.notify(
                "workspace/didChangeWatchedFiles",
                {"changes": [{"uri": path_to_uri(watched), "type": 2}]},
            )
            ws2 = c.request("workspace/symbol", {"query": "watched"})
            names2 = {s["name"] for s in ws2["result"]}
            assert "watched_v2" in names2 and "watched_v1" not in names2, names2

            # 3. Deleted (type=3)
            watched.unlink()
            c.notify(
                "workspace/didChangeWatchedFiles",
                {"changes": [{"uri": path_to_uri(watched), "type": 3}]},
            )
            ws3 = c.request("workspace/symbol", {"query": "watched"})
            names3 = {s["name"] for s in ws3["result"]}
            assert "watched_v2" not in names3 and "watched_v1" not in names3, names3
        finally:
            c.close()


def test_workspace_wide_references_unopened(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        lib_f = root / "lib.tnc"
        caller_f = root / "caller.tnc"

        lib_src = "pub proc compute(x: i32): i32 { return x * 2; }\n"
        caller_src = (
            "import lib;\n"
            "proc main(): c_int {\n"
            "    let a = lib.compute(5);\n"
            "    let b = lib.compute(a);\n"
            "    return b;\n"
            "}\n"
        )
        lib_f.write_text(lib_src)
        caller_f.write_text(caller_src)

        lib_uri = path_to_uri(lib_f)
        caller_uri = path_to_uri(caller_f)

        c = LspClient(bin_path)
        try:
            c.request(
                "initialize",
                {
                    "workspaceFolders": [{"uri": path_to_uri(root), "name": "proj"}],
                    "capabilities": {},
                },
            )
            c.notify("initialized", {})

            # Open ONLY lib.tnc; leave caller.tnc unopened on disk
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": lib_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": lib_src,
                    }
                },
            )
            d = c.wait_for_diag(lib_uri)
            assert d["params"]["diagnostics"] == [], d

            refs = c.request(
                "textDocument/references",
                {
                    "textDocument": {"uri": lib_uri},
                    "position": {"line": 0, "character": 10},
                    "context": {"includeDeclaration": True},
                },
            )
            locs = [(r["uri"], r["range"]["start"]["line"]) for r in refs["result"]]
            assert (lib_uri, 0) in locs, locs
            assert (caller_uri, 2) in locs and (caller_uri, 3) in locs, locs
        finally:
            c.close()


def test_workspace_wide_rename_versioned_doc_changes(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        lib_f = root / "lib.tnc"
        open_f = root / "open_caller.tnc"
        disk_f = root / "disk_caller.tnc"

        lib_src = "pub proc helper(n: i32): i32 { return n + 1; }\n"
        open_src = "import lib;\nproc use_open(): i32 { return lib.helper(1); }\n"
        disk_src = "import lib;\nproc use_disk(): i32 { return lib.helper(2); }\n"

        lib_f.write_text(lib_src)
        open_f.write_text(open_src)
        disk_f.write_text(disk_src)

        lib_uri = path_to_uri(lib_f)
        open_uri = path_to_uri(open_f)
        disk_uri = path_to_uri(disk_f)

        c = LspClient(bin_path)
        try:
            c.request(
                "initialize",
                {
                    "workspaceFolders": [{"uri": path_to_uri(root), "name": "proj"}],
                    "capabilities": {
                        "workspace": {"workspaceEdit": {"documentChanges": True}}
                    },
                },
            )
            c.notify("initialized", {})

            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": lib_uri,
                        "languageId": "tinoc",
                        "version": 3,
                        "text": lib_src,
                    }
                },
            )
            c.wait_for_diag(lib_uri)
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": open_uri,
                        "languageId": "tinoc",
                        "version": 7,
                        "text": open_src,
                    }
                },
            )
            c.wait_for_diag(open_uri)

            rn = c.request(
                "textDocument/rename",
                {
                    "textDocument": {"uri": lib_uri},
                    "position": {"line": 0, "character": 10},
                    "newName": "assist",
                },
            )
            res = rn["result"]
            assert "documentChanges" in res and "changes" not in res, rn
            by_uri = {dc["textDocument"]["uri"]: dc for dc in res["documentChanges"]}
            assert lib_uri in by_uri and open_uri in by_uri and disk_uri in by_uri, by_uri

            assert by_uri[lib_uri]["textDocument"]["version"] == 3, by_uri[lib_uri]
            assert by_uri[open_uri]["textDocument"]["version"] == 7, by_uri[open_uri]
            assert by_uri[disk_uri]["textDocument"]["version"] is None, by_uri[disk_uri]

            for u in (lib_uri, open_uri, disk_uri):
                edits = by_uri[u]["edits"]
                assert len(edits) >= 1 and all(e["newText"] == "assist" for e in edits), (
                    u,
                    edits,
                )
        finally:
            c.close()


def test_rename_collision_detection(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "collide.tnc"
        src = (
            "struct Pair {\n"
            "    first: i32;\n"
            "    second: i32;\n"
            "}\n"
            "proc alpha(): i32 { return 1; }\n"
            "proc beta(): i32 { return 2; }\n"
            "proc main(): c_int {\n"
            "    let x: i32 = 1;\n"
            "    let y: i32 = 2;\n"
            "    let p: Pair = .{ .first = x, .second = y };\n"
            "    return p.first + p.second + alpha() + beta();\n"
            "}\n"
        )
        f.write_text(src)
        uri = path_to_uri(f)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            d = c.wait_for_diag(uri)
            assert d["params"]["diagnostics"] == [], d

            # 1. Local variable collision: rename `x` (line 7, col 8) -> `y`
            err_local = c.request(
                "textDocument/rename",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 7, "character": 8},
                    "newName": "y",
                },
            )
            assert err_local.get("error", {}).get("code") == -32602, err_local

            # 2. Struct field collision: rename `first` (line 1, col 4) -> `second`
            err_field = c.request(
                "textDocument/rename",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 1, "character": 4},
                    "newName": "second",
                },
            )
            assert err_field.get("error", {}).get("code") == -32602, err_field

            # 3. Module-level proc collision: rename `alpha` (line 4, col 5) -> `beta`
            err_proc = c.request(
                "textDocument/rename",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 4, "character": 5},
                    "newName": "beta",
                },
            )
            assert err_proc.get("error", {}).get("code") == -32602, err_proc

            # 4. Non-colliding rename succeeds: `x` -> `z`
            ok_rn = c.request(
                "textDocument/rename",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 7, "character": 8},
                    "newName": "z",
                },
            )
            assert "result" in ok_rn and ok_rn["result"] is not None, ok_rn
            assert len(ok_rn["result"]["changes"][uri]) >= 2, ok_rn
        finally:
            c.close()


def test_will_rename_files(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / "math").mkdir()
        vec_f = root / "math" / "vec.tnc"
        vec2_f = root / "math" / "vec2.tnc"
        open_f = root / "open_app.tnc"
        closed_f = root / "closed_app.tnc"

        vec_f.write_text("pub proc dot(): i32 { return 1; }\n")
        open_src = "import math.vec;\nproc run_open(): i32 { return vec.dot(); }\n"
        closed_src = "import math.vec;\nproc run_closed(): i32 { return vec.dot(); }\n"
        open_f.write_text(open_src)
        closed_f.write_text(closed_src)

        open_uri = path_to_uri(open_f)
        closed_uri = path_to_uri(closed_f)

        c = LspClient(bin_path)
        try:
            c.request(
                "initialize",
                {
                    "workspaceFolders": [{"uri": path_to_uri(root), "name": "proj"}],
                    "capabilities": {},
                },
            )
            c.notify("initialized", {})

            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": open_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": open_src,
                    }
                },
            )
            c.wait_for_diag(open_uri)

            wr = c.request(
                "workspace/willRenameFiles",
                {
                    "files": [
                        {
                            "oldUri": path_to_uri(vec_f),
                            "newUri": path_to_uri(vec2_f),
                        }
                    ]
                },
            )
            changes = wr["result"]["changes"]
            assert open_uri in changes and closed_uri in changes, wr
            for u in (open_uri, closed_uri):
                edits = changes[u]
                assert len(edits) == 1, (u, edits)
                assert edits[0]["newText"] == "math.vec2", edits[0]
                assert edits[0]["range"]["start"] == {"line": 0, "character": 7}, edits[0]
                assert edits[0]["range"]["end"] == {"line": 0, "character": 15}, edits[0]
        finally:
            c.close()


def test_hierarchical_document_symbol(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "hier.tnc"
        src = (
            "struct Rect {\n"
            "    width: i32;\n"
            "    height: i32;\n"
            "}\n"
            "union Data {\n"
            "    as_i: i32;\n"
            "    as_f: f64;\n"
            "}\n"
            "enum Status {\n"
            "    Ok,\n"
            "    Err,\n"
            "    Pending\n"
            "}\n"
            "proc main(): c_int { return 0; }\n"
        )
        f.write_text(src)
        uri = path_to_uri(f)

        c = LspClient(bin_path)
        try:
            c.request(
                "initialize",
                {
                    "rootUri": path_to_uri(root),
                    "capabilities": {
                        "textDocument": {
                            "documentSymbol": {
                                "hierarchicalDocumentSymbolSupport": True
                            }
                        }
                    },
                },
            )
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            d = c.wait_for_diag(uri)
            assert d["params"]["diagnostics"] == [], d

            syms = c.request(
                "textDocument/documentSymbol", {"textDocument": {"uri": uri}}
            )["result"]
            by_name = {s["name"]: s for s in syms}
            assert {"Rect", "Data", "Status", "main"}.issubset(by_name.keys()), by_name
            # Fields / variants must be nested, not top-level
            assert "width" not in by_name and "as_i" not in by_name and "Ok" not in by_name, (
                by_name
            )

            expected = [
                ("Rect", {"width", "height"}, 0, 3),
                ("Data", {"as_i", "as_f"}, 4, 7),
                ("Status", {"Ok", "Err", "Pending"}, 8, 12),
            ]
            for name, exp_children, start_ln, end_ln in expected:
                s = by_name[name]
                children = {ch["name"] for ch in s.get("children", [])}
                assert children == exp_children, (name, s)
                assert s["range"]["start"]["line"] == start_ln, (name, s["range"])
                assert s["range"]["end"]["line"] == end_ln, (name, s["range"])
                sr = s["selectionRange"]
                assert sr["start"]["line"] == start_ln and sr["end"]["line"] == start_ln, (
                    name,
                    sr,
                )
                assert sr["end"]["character"] - sr["start"]["character"] == len(name), (
                    name,
                    sr,
                )
        finally:
            c.close()


def test_abi_layout_hover(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "layout.tnc"
        src = (
            "struct Padded {\n"
            "    a: u8;\n"
            "    b: u64;\n"
            "    c: u16;\n"
            "}\n"
            "union Mix {\n"
            "    byte: u8;\n"
            "    word: u64;\n"
            "}\n"
            "proc main(): c_int {\n"
            "    let p: Padded = .{ .a = 1, .b = 2, .c = 3 };\n"
            "    let m: Mix = .{ .word = 4 };\n"
            "    return @cast(c_int, p.a) + @cast(c_int, m.byte);\n"
            "}\n"
        )
        f.write_text(src)
        uri = path_to_uri(f)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            d = c.wait_for_diag(uri)
            assert d["params"]["diagnostics"] == [], d

            def hover_val(line: int, col: int) -> str:
                h = c.request(
                    "textDocument/hover",
                    {
                        "textDocument": {"uri": uri},
                        "position": {"line": line, "character": col},
                    },
                )
                assert h["result"] is not None, (line, col, h)
                return h["result"]["contents"]["value"]

            # Struct Padded: { a: u8 (0..1), pad 7, b: u64 (8..16), c: u16 (16..18), pad 6 } -> size=24, align=8
            assert "Layout: size = 24 bytes, align = 8 bytes" in hover_val(0, 7)
            # Union Mix: max(1, 8) -> size=8, align=8
            assert "Layout: size = 8 bytes, align = 8 bytes" in hover_val(5, 6)
            # Fields of Padded
            assert (
                "Layout: offset = 0 bytes, size = 1 bytes, align = 1 bytes"
                in hover_val(1, 4)
            )
            assert (
                "Layout: offset = 8 bytes, size = 8 bytes, align = 8 bytes"
                in hover_val(2, 4)
            )
            assert (
                "Layout: offset = 16 bytes, size = 2 bytes, align = 2 bytes"
                in hover_val(3, 4)
            )
            # Field of Mix
            assert (
                "Layout: offset = 0 bytes, size = 8 bytes, align = 8 bytes"
                in hover_val(7, 4)
            )
        finally:
            c.close()


def test_auto_import_completions_and_resolve(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / "util").mkdir()
        (root / "util" / "math_ops.tnc").write_text(
            "pub proc super_clamp(v: i32): i32 { return v; }\n"
        )
        main_f = root / "main.tnc"
        main_src = "proc main(): c_int {\n    let x = super_cl\n    return 0;\n}\n"
        main_f.write_text(main_src)
        main_uri = path_to_uri(main_f)

        # Case A: client advertises resolveSupport -> completionItem/resolve adds additionalTextEdits
        c1 = LspClient(bin_path)
        try:
            c1.request(
                "initialize",
                {
                    "workspaceFolders": [{"uri": path_to_uri(root), "name": "proj"}],
                    "capabilities": {
                        "textDocument": {
                            "completion": {
                                "completionItem": {
                                    "resolveSupport": {
                                        "properties": ["additionalTextEdits"]
                                    }
                                }
                            }
                        }
                    },
                },
            )
            c1.notify("initialized", {})
            c1.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": main_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": main_src,
                    }
                },
            )
            c1.wait_for_diag(main_uri)

            comp = c1.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 1, "character": 20},
                },
            )
            items = [it for it in comp["result"]["items"] if it["label"] == "super_clamp"]
            assert len(items) == 1, comp
            item = items[0]
            assert "additionalTextEdits" not in item, item
            assert item.get("data", {}).get("mod") == "util.math_ops", item

            resolved = c1.request("completionItem/resolve", item)["result"]
            edits = resolved.get("additionalTextEdits", [])
            assert len(edits) == 1, resolved
            assert edits[0]["newText"] == "import util.math_ops : super_clamp;\n", edits

            # Verify the inserted Tinoc import syntax compiles with 0 diagnostics
            fixed_src = (
                edits[0]["newText"]
                + "proc main(): c_int {\n    let x = super_clamp(7);\n    return x;\n}\n"
            )
            c1.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": main_uri, "version": 2},
                    "contentChanges": [{"text": fixed_src}],
                },
            )
            d_ok = c1.wait_for_diag(
                main_uri, predicate=lambda ds: len(ds) == 0, timeout=2.0
            )
            assert d_ok["params"]["diagnostics"] == [], d_ok
        finally:
            c1.close()

        # Case B: client does NOT advertise resolveSupport -> inline additionalTextEdits
        c2 = LspClient(bin_path)
        try:
            c2.request(
                "initialize",
                {
                    "workspaceFolders": [{"uri": path_to_uri(root), "name": "proj"}],
                    "capabilities": {},
                },
            )
            c2.notify("initialized", {})
            c2.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": main_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": main_src,
                    }
                },
            )
            c2.wait_for_diag(main_uri)

            comp2 = c2.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 1, "character": 20},
                },
            )
            items2 = [
                it for it in comp2["result"]["items"] if it["label"] == "super_clamp"
            ]
            assert len(items2) == 1, comp2
            edits2 = items2[0].get("additionalTextEdits", [])
            assert len(edits2) == 1, items2[0]
            assert edits2[0]["newText"] == "import util.math_ops : super_clamp;\n", edits2
        finally:
            c2.close()


def test_code_action_w001_and_auto_import(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / "helpers").mkdir()
        (root / "helpers" / "calc.tnc").write_text(
            "pub proc magic_val(): i32 { return 42; }\n"
        )
        app_f = root / "app.tnc"
        app_src = (
            "proc main(): c_int {\n"
            "    let unused_var: i32 = 10;\n"
            "    return magic_val();\n"
            "}\n"
        )
        app_f.write_text(app_src)
        app_uri = path_to_uri(app_f)

        c = LspClient(bin_path)
        try:
            c.request(
                "initialize",
                {
                    "workspaceFolders": [{"uri": path_to_uri(root), "name": "proj"}],
                    "capabilities": {},
                },
            )
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": app_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": app_src,
                    }
                },
            )
            d = c.wait_for_diag(app_uri, predicate=lambda ds: len(ds) > 0)
            diags = d["params"]["diagnostics"]
            assert any(diag.get("code") == "W001" for diag in diags), diags

            # 1. W001 `_`-prefix quickfix on line 1
            ca_w = c.request(
                "textDocument/codeAction",
                {
                    "textDocument": {"uri": app_uri},
                    "range": {
                        "start": {"line": 1, "character": 0},
                        "end": {"line": 1, "character": 30},
                    },
                    "context": {"diagnostics": []},
                },
            )["result"]
            w_actions = [
                a
                for a in ca_w
                if a.get("kind") == "quickfix" and "'_'" in a.get("title", "")
            ]
            assert len(w_actions) == 1, ca_w
            w_edits = w_actions[0]["edit"]["changes"][app_uri]
            assert len(w_edits) == 1 and w_edits[0]["newText"] == "_", w_edits
            assert w_edits[0]["range"]["start"]["line"] == 1, w_edits

            # 2. Auto-import quickfix on line 2 (`magic_val`)
            ca_i = c.request(
                "textDocument/codeAction",
                {
                    "textDocument": {"uri": app_uri},
                    "range": {
                        "start": {"line": 2, "character": 0},
                        "end": {"line": 2, "character": 30},
                    },
                    "context": {"diagnostics": []},
                },
            )["result"]
            i_actions = [
                a
                for a in ca_i
                if a.get("kind") == "quickfix"
                and "magic_val" in a.get("title", "")
                and "helpers.calc" in a.get("title", "")
            ]
            assert len(i_actions) == 1, ca_i
            i_edits = i_actions[0]["edit"]["changes"][app_uri]
            assert len(i_edits) == 1, i_edits
            assert i_edits[0]["newText"] == "import helpers.calc : magic_val;\n", i_edits
        finally:
            c.close()


def test_code_action_organize_imports(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / "std").mkdir()
        (root / "std" / "io.tnc").write_text("pub proc i(): i32 { return 1; }\n")
        (root / "std" / "mem.tnc").write_text("pub proc m(): i32 { return 2; }\n")
        (root / "alpha.tnc").write_text("pub proc a(): i32 { return 3; }\n")
        (root / "zeta.tnc").write_text("pub proc z(): i32 { return 4; }\n")

        main_f = root / "main.tnc"
        main_src = (
            "import zeta;\n"
            "import std.mem;\n"
            "import alpha;\n"
            "import std.io;\n"
            "import zeta;\n"
            "import std.io;\n"
            "\n"
            "proc main(): c_int {\n"
            "    return zeta.z() + alpha.a() + mem.m() + io.i();\n"
            "}\n"
        )
        main_f.write_text(main_src)
        main_uri = path_to_uri(main_f)

        c = LspClient(bin_path, extra_args=[f"-std={root / 'std'}"])
        try:
            c.request(
                "initialize",
                {
                    "workspaceFolders": [{"uri": path_to_uri(root), "name": "proj"}],
                    "capabilities": {},
                },
            )
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": main_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": main_src,
                    }
                },
            )
            d = c.wait_for_diag(main_uri)
            assert d["params"]["diagnostics"] == [], f"Expected clean file, got {d}"

            ca = c.request(
                "textDocument/codeAction",
                {
                    "textDocument": {"uri": main_uri},
                    "range": {
                        "start": {"line": 0, "character": 0},
                        "end": {"line": 9, "character": 1},
                    },
                    "context": {"diagnostics": []},
                },
            )["result"]
            org = [a for a in ca if a.get("kind") == "source.organizeImports"]
            assert len(org) == 1, ca
            edits = org[0]["edit"]["changes"][main_uri]
            assert len(edits) == 1, edits
            expected_block = (
                "import std.io;\n"
                "import std.mem;\n"
                "import alpha;\n"
                "import zeta;"
            )
            assert edits[0]["newText"] == expected_block, edits[0]
            assert edits[0]["range"]["start"] == {"line": 0, "character": 0}, edits[0]
            assert edits[0]["range"]["end"]["line"] == 5, edits[0]

            # Applying the organized imports yields no further organizeImports action
            clean_src = (
                expected_block
                + "\n\nproc main(): c_int {\n"
                "    return zeta.z() + alpha.a() + mem.m() + io.i();\n"
                "}\n"
            )
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": main_uri, "version": 2},
                    "contentChanges": [{"text": clean_src}],
                },
            )
            ca2 = c.request(
                "textDocument/codeAction",
                {
                    "textDocument": {"uri": main_uri},
                    "range": {
                        "start": {"line": 0, "character": 0},
                        "end": {"line": 7, "character": 1},
                    },
                    "context": {"diagnostics": []},
                },
            )["result"]
            assert not any(a.get("kind") == "source.organizeImports" for a in ca2), ca2
        finally:
            c.close()


def test_minimal_diff_formatting_and_range_formatting(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "fmt_diff.tnc"
        # Lines 0..2: first_fn (line 1 messy)
        # Lines 4..6: second_fn (already clean)
        # Lines 8..10: third_fn (line 9 messy)
        src = (
            "proc first_fn(): i32 {\n"
            "    let a:i32=1+2;\n"
            "    return a;\n"
            "}\n"
            "\n"
            "proc second_fn(): i32 {\n"
            "    let b: i32 = 3 + 4;\n"
            "    return b;\n"
            "}\n"
            "\n"
            "proc third_fn(): i32 {\n"
            "    let c:i32=5+6;\n"
            "    return c;\n"
            "}\n"
        )
        f.write_text(src)
        uri = path_to_uri(f)

        c = LspClient(bin_path)
        try:
            c.request("initialize", {"rootUri": path_to_uri(root), "capabilities": {}})
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            d = c.wait_for_diag(uri)
            assert d["params"]["diagnostics"] == [], d

            # 1. Full formatting emits minimal line hunks (does NOT touch line 0, second_fn 5..8, or line 13)
            fmt = c.request(
                "textDocument/formatting",
                {
                    "textDocument": {"uri": uri},
                    "options": {"tabSize": 4, "insertSpaces": True},
                },
            )["result"]
            assert len(fmt) >= 2, fmt
            for ed in fmt:
                s_ln = ed["range"]["start"]["line"]
                e_ln = ed["range"]["end"]["line"]
                assert s_ln != 0, f"Should not touch untouched line 0: {fmt}"
                # None of the minimal hunks should cover untouched second_fn (lines 5..8)
                assert not (s_ln <= 6 and e_ln >= 6), (
                    f"Minimal diff touched clean middle function: {fmt}"
                )

            # 2. rangeFormatting on first_fn (lines 0..3) only emits edits overlapping 0..3
            rf1 = c.request(
                "textDocument/rangeFormatting",
                {
                    "textDocument": {"uri": uri},
                    "range": {
                        "start": {"line": 0, "character": 0},
                        "end": {"line": 3, "character": 1},
                    },
                    "options": {"tabSize": 4, "insertSpaces": True},
                },
            )["result"]
            assert len(rf1) >= 1, rf1
            for ed in rf1:
                assert ed["range"]["start"]["line"] <= 3, rf1
                assert "let a: i32 = 1 + 2;" in ed["newText"], rf1

            # 3. rangeFormatting on clean middle function (lines 5..8) emits no edits
            rf_mid = c.request(
                "textDocument/rangeFormatting",
                {
                    "textDocument": {"uri": uri},
                    "range": {
                        "start": {"line": 5, "character": 0},
                        "end": {"line": 8, "character": 1},
                    },
                    "options": {"tabSize": 4, "insertSpaces": True},
                },
            )["result"]
            assert rf_mid == [], rf_mid
        finally:
            c.close()


def test_semantic_tokens_full_delta(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "delta.tnc"
        uri = path_to_uri(f)
        src1 = (
            "struct Point { x: i32; y: i32; }\n"
            "const LIMIT: i32 = 42;\n"
            "proc add(a: i32, b: i32): i32 {\n"
            "    return a + b;\n"
            "}\n"
            "proc main(): c_int {\n"
            "    let p = Point { .x = 1, .y = 2 };\n"
            "    return add(p.x, LIMIT);\n"
            "}\n"
        )
        f.write_text(src1)

        c = LspClient(bin_path)
        try:
            init = c.request(
                "initialize", {"rootUri": path_to_uri(root), "capabilities": {}}
            )
            st_cap = init["result"]["capabilities"]["semanticTokensProvider"]
            assert st_cap["full"] == {"delta": True}, st_cap
            c.notify("initialized", {})

            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src1,
                    }
                },
            )
            d0 = c.wait_for_diag(uri)
            assert [
                d for d in d0["params"]["diagnostics"] if d.get("severity", 1) == 1
            ] == [], d0

            # 1. Initial full request returns resultId + data
            full1 = c.request(
                "textDocument/semanticTokens/full",
                {"textDocument": {"uri": uri}},
            )["result"]
            rid1 = full1.get("resultId")
            data1 = full1.get("data")
            assert isinstance(rid1, str) and len(rid1) > 0, full1
            assert isinstance(data1, list) and len(data1) > 0 and len(data1) % 5 == 0, full1

            # 2. Delta on unchanged doc returns empty edits and a fresh resultId
            delta_same = c.request(
                "textDocument/semanticTokens/full/delta",
                {"textDocument": {"uri": uri}, "previousResultId": rid1},
            )["result"]
            rid2 = delta_same.get("resultId")
            assert isinstance(rid2, str) and rid2 != rid1, delta_same
            assert delta_same.get("edits") == [], delta_same
            assert "data" not in delta_same, delta_same

            # 3. Edit document via didChange and verify minimal diff edit reconstructs exact new tokens
            src2 = (
                "struct Point { x: i32; y: i32; }\n"
                "const LIMIT: i32 = 42;\n"
                "proc add(a: i32, b: i32): i32 {\n"
                "    let sum: i32 = a + b;\n"
                "    return sum;\n"
                "}\n"
                "proc main(): c_int {\n"
                "    let p = Point { .x = 1, .y = 2 };\n"
                "    return add(p.x, LIMIT);\n"
                "}\n"
            )
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": src2}],
                },
            )
            c.request("$/tinoc/sync", {})

            delta_changed = c.request(
                "textDocument/semanticTokens/full/delta",
                {"textDocument": {"uri": uri}, "previousResultId": rid2},
            )["result"]
            rid3 = delta_changed.get("resultId")
            edits = delta_changed.get("edits")
            assert isinstance(rid3, str) and rid3 != rid2, delta_changed
            assert isinstance(edits, list) and len(edits) == 1, delta_changed
            assert "data" not in delta_changed, delta_changed

            # Apply delta edit to data1 and compare against fresh full semantic tokens
            reconstructed = list(data1)
            ed = edits[0]
            assert ed["start"] > 0, f"Expected minimal diff preserving common prefix: {ed}"
            reconstructed[ed["start"] : ed["start"] + ed["deleteCount"]] = ed.get(
                "data", []
            )

            full2 = c.request(
                "textDocument/semanticTokens/full",
                {"textDocument": {"uri": uri}},
            )["result"]
            assert reconstructed == full2["data"], (
                f"Delta reconstruction mismatch: len {len(reconstructed)} vs {len(full2['data'])}"
            )

            # 4. Stale previousResultId falls back to full data payload
            delta_stale = c.request(
                "textDocument/semanticTokens/full/delta",
                {"textDocument": {"uri": uri}, "previousResultId": "999999"},
            )["result"]
            assert isinstance(delta_stale.get("resultId"), str), delta_stale
            assert "edits" not in delta_stale, delta_stale
            assert delta_stale.get("data") == full2["data"], delta_stale
        finally:
            c.close()


def test_folding_range(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / "a.tnc").write_text("pub const A: i32 = 1;\n")
        (root / "b.tnc").write_text("pub const B: i32 = 2;\n")
        (root / "c.tnc").write_text("pub const C: i32 = 3;\n")

        f = root / "folds.tnc"
        uri = path_to_uri(f)
        src = (
            "import a;\n"                  # 0
            "import b;\n"                  # 1
            "import c;\n"                  # 2
            "\n"                           # 3
            "/* Multi-line\n"              # 4
            " * block comment\n"           # 5
            " */\n"                        # 6
            "// Line comment one\n"        # 7
            "// Line comment two\n"        # 8
            "// Line comment three\n"      # 9
            "struct Pair {\n"              # 10
            "    first: i32;\n"            # 11
            "    second: i32;\n"           # 12
            "}\n"                          # 13
            "proc main(): c_int {\n"       # 14
            '    let s1: str = "// fake comment 1";\n'       # 15
            '    let s2: str = "// fake comment 2";\n'       # 16
            '    let s3: str = "/* fake block\\n still";\n'  # 17
            "    if a.A > 0 {\n"           # 18
            "        return b.B + c.C;\n"  # 19
            "    }\n"                      # 20
            "    return 0;\n"              # 21
            "}\n"                          # 22
        )
        f.write_text(src)

        c = LspClient(bin_path)
        try:
            init = c.request(
                "initialize", {"rootUri": path_to_uri(root), "capabilities": {}}
            )
            assert init["result"]["capabilities"].get("foldingRangeProvider") is True, (
                init["result"]["capabilities"]
            )
            c.notify("initialized", {})

            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            c.request("$/tinoc/sync", {})

            folds = c.request(
                "textDocument/foldingRange",
                {"textDocument": {"uri": uri}},
            )["result"]
            fold_set = {
                (fr["startLine"], fr["endLine"], fr.get("kind")) for fr in folds
            }

            assert (0, 2, "imports") in fold_set, fold_set
            assert (4, 6, "comment") in fold_set, fold_set
            assert (7, 9, "comment") in fold_set, fold_set
            assert (10, 13, "region") in fold_set, fold_set
            assert (14, 22, "region") in fold_set, fold_set
            assert (18, 20, "region") in fold_set, fold_set

            # Ensure // and /* inside string literals (lines 15..17) did not produce comment folds
            for fr in folds:
                if fr.get("kind") == "comment":
                    assert not (15 <= fr["startLine"] <= 17 or 15 <= fr["endLine"] <= 17), (
                        f"String literal produced spurious comment fold: {fr}"
                    )
        finally:
            c.close()


def test_selection_range(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "sel.tnc"
        uri = path_to_uri(f)
        src = (
            "proc helper(v: i32): i32 {\n"          # 0
            "    return v + 1;\n"                   # 1
            "}\n"                                   # 2
            "proc main(): c_int {\n"                # 3
            "    let val: i32 = 10;\n"              # 4
            "    if val > 0 {\n"                    # 5
            "        let res = helper(val + 2);\n"  # 6
            "        return res;\n"                 # 7
            "    }\n"                               # 8
            "    return 0;\n"                       # 9
            "}\n"                                   # 10
        )
        f.write_text(src)

        c = LspClient(bin_path)
        try:
            init = c.request(
                "initialize", {"rootUri": path_to_uri(root), "capabilities": {}}
            )
            assert (
                init["result"]["capabilities"].get("selectionRangeProvider") is True
            ), init["result"]["capabilities"]
            c.notify("initialized", {})

            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            c.request("$/tinoc/sync", {})

            # Position 0: inside `val` inside `helper(val + 2)` on line 6
            # Position 1: inside `helper` declaration name on line 0
            pos0 = {"line": 6, "character": 26}
            pos1 = {"line": 0, "character": 7}
            res = c.request(
                "textDocument/selectionRange",
                {"textDocument": {"uri": uri}, "positions": [pos0, pos1]},
            )["result"]
            assert isinstance(res, list) and len(res) == 2, res

            def pos_le(a, b):
                return (a["line"], a["character"]) <= (b["line"], b["character"])

            def walk_chain(sr):
                chain = []
                cur = sr
                while cur is not None:
                    chain.append(cur["range"])
                    cur = cur.get("parent")
                return chain

            lines = src.split("\n")
            doc_end = {"line": len(lines) - 1, "character": len(lines[-1])}

            for idx, (pos, sr) in enumerate(zip([pos0, pos1], res)):
                chain = walk_chain(sr)
                assert len(chain) >= 3, f"Chain {idx} too short: {chain}"
                # Innermost range contains the requested position
                inner = chain[0]
                assert pos_le(inner["start"], pos) and pos_le(pos, inner["end"]), (
                    pos,
                    inner,
                )
                # Every parent strictly expands its child
                for i in range(len(chain) - 1):
                    ch = chain[i]
                    pa = chain[i + 1]
                    assert pos_le(pa["start"], ch["start"]), (ch, pa)
                    assert pos_le(ch["end"], pa["end"]), (ch, pa)
                    assert ch != pa, f"Non-strictly expanding chain at {i}: {chain}"
                # Outermost covers the full document
                outer = chain[-1]
                assert outer["start"] == {"line": 0, "character": 0}, outer
                assert outer["end"] == doc_end, (outer, doc_end)

            # Verify pos0's innermost token is `val` (cols 25..28) and includes enclosing parens
            chain0 = walk_chain(res[0])
            assert chain0[0] == {
                "start": {"line": 6, "character": 25},
                "end": {"line": 6, "character": 28},
            }, chain0
            assert any(
                r["start"] == {"line": 6, "character": 24}
                and r["end"] == {"line": 6, "character": 33}
                for r in chain0
            ), chain0
        finally:
            c.close()


def test_location_link_definition_and_type_definition(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "links.tnc"
        uri = path_to_uri(f)
        src = (
            "struct Widget {\n"                     # 0
            "    id: i32;\n"                        # 1
            "    count: i32;\n"                     # 2
            "}\n"                                   # 3
            "proc make_widget(): Widget {\n"        # 4
            "    return Widget { .id = 1, .count = 2 };\n"  # 5
            "}\n"                                   # 6
            "proc main(): c_int {\n"                # 7
            "    let w: Widget = make_widget();\n"  # 8
            "    return w.id;\n"                    # 9
            "}\n"                                   # 10
        )
        f.write_text(src)

        # Client 1: linkSupport = True for both definition and typeDefinition
        c1 = LspClient(bin_path)
        try:
            c1.request(
                "initialize",
                {
                    "rootUri": path_to_uri(root),
                    "capabilities": {
                        "textDocument": {
                            "definition": {"linkSupport": True},
                            "typeDefinition": {"linkSupport": True},
                        }
                    },
                },
            )
            c1.notify("initialized", {})
            c1.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            d = c1.wait_for_diag(uri)
            assert [
                x for x in d["params"]["diagnostics"] if x.get("severity", 1) == 1
            ] == [], d

            # definition on `make_widget` call at line 8, col 22
            def_res = c1.request(
                "textDocument/definition",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 8, "character": 22},
                },
            )["result"]
            assert isinstance(def_res, list) and len(def_res) == 1, def_res
            dlink = def_res[0]
            for key in (
                "originSelectionRange",
                "targetUri",
                "targetRange",
                "targetSelectionRange",
            ):
                assert key in dlink, dlink
            assert "uri" not in dlink, dlink
            assert dlink["targetUri"] == uri, dlink
            assert dlink["originSelectionRange"]["start"]["line"] == 8, dlink
            assert dlink["targetSelectionRange"]["start"]["line"] == 4, dlink
            assert dlink["targetRange"]["start"]["line"] == 4, dlink
            assert dlink["targetRange"]["end"]["line"] >= 6, dlink

            # typeDefinition on variable `w` at line 9, col 11
            tdef_res = c1.request(
                "textDocument/typeDefinition",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 9, "character": 11},
                },
            )["result"]
            assert isinstance(tdef_res, list) and len(tdef_res) == 1, tdef_res
            tlink = tdef_res[0]
            for key in (
                "originSelectionRange",
                "targetUri",
                "targetRange",
                "targetSelectionRange",
            ):
                assert key in tlink, tlink
            assert tlink["targetUri"] == uri, tlink
            assert tlink["originSelectionRange"]["start"]["line"] == 9, tlink
            assert tlink["targetSelectionRange"]["start"]["line"] == 0, tlink
            assert tlink["targetRange"]["start"]["line"] == 0, tlink
            assert tlink["targetRange"]["end"]["line"] >= 3, tlink
        finally:
            c1.close()

        # Client 2: linkSupport = False -> standard Location dict
        c2 = LspClient(bin_path)
        try:
            c2.request(
                "initialize",
                {
                    "rootUri": path_to_uri(root),
                    "capabilities": {
                        "textDocument": {
                            "definition": {"linkSupport": False},
                            "typeDefinition": {"linkSupport": False},
                        }
                    },
                },
            )
            c2.notify("initialized", {})
            c2.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            c2.wait_for_diag(uri)

            def_loc = c2.request(
                "textDocument/definition",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 8, "character": 22},
                },
            )["result"]
            assert isinstance(def_loc, dict), def_loc
            assert def_loc.get("uri") == uri and "range" in def_loc, def_loc
            assert "targetUri" not in def_loc, def_loc
            assert def_loc["range"]["start"]["line"] == 4, def_loc

            tdef_loc = c2.request(
                "textDocument/typeDefinition",
                {
                    "textDocument": {"uri": uri},
                    "position": {"line": 9, "character": 11},
                },
            )["result"]
            assert isinstance(tdef_loc, dict), tdef_loc
            assert tdef_loc.get("uri") == uri and "range" in tdef_loc, tdef_loc
            assert "targetUri" not in tdef_loc, tdef_loc
            assert tdef_loc["range"]["start"]["line"] == 0, tdef_loc
        finally:
            c2.close()


def test_work_done_progress(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        for i in range(5):
            (root / f"mod_{i}.tnc").write_text(
                f"pub proc fn_{i}(): i32 {{ return {i}; }}\n"
            )

        c = LspClient(bin_path)
        try:
            c.request(
                "initialize",
                {
                    "rootUri": path_to_uri(root),
                    "capabilities": {"window": {"workDoneProgress": True}},
                },
            )
            c.notify("initialized", {})

            sym_resp = c.request(
                "workspace/symbol",
                {"query": "fn_", "workDoneToken": "ws-idx-tok"},
            )
            assert len(sym_resp["result"]) == 5, sym_resp
            c.drain_notifications(100)

            progs = [
                n["params"]
                for n in c.notifications
                if n.get("method") == "$/progress"
                and n.get("params", {}).get("token") == "ws-idx-tok"
            ]
            assert len(progs) >= 3, f"Expected begin/report/end progress, got {progs}"
            kinds = [p["value"]["kind"] for p in progs]
            assert kinds[0] == "begin", progs
            assert kinds[-1] == "end", progs
            reports = [p["value"] for p in progs[1:-1] if p["value"]["kind"] == "report"]
            assert len(reports) >= 1, progs
            pcts = [r["percentage"] for r in reports]
            assert all(isinstance(x, int) and 0 <= x <= 100 for x in pcts), reports
            assert pcts == sorted(pcts) and pcts[-1] == 100, reports
        finally:
            c.close()


def test_code_lens_for_tests(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "suite.tnc"
        uri = path_to_uri(f)
        src = (
            "proc helper(x: i32): i32 {\n"          # 0
            "    return x + 1;\n"                   # 1
            "}\n"                                   # 2
            "#test\n"                               # 3
            "proc test_basic() {\n"                 # 4
            "    let a = helper(1);\n"              # 5
            "    _ = a;\n"                          # 6
            "}\n"                                   # 7
            '#test "custom arithmetic check"\n'     # 8
            "proc test_arith() {\n"                 # 9
            "    let b = helper(2);\n"              # 10
            "    _ = b;\n"                          # 11
            "}\n"                                   # 12
            "proc main(): c_int {\n"                # 13
            "    return 0;\n"                       # 14
            "}\n"                                   # 15
        )
        f.write_text(src)

        c = LspClient(bin_path)
        try:
            init = c.request(
                "initialize", {"rootUri": path_to_uri(root), "capabilities": {}}
            )
            cl_cap = init["result"]["capabilities"].get("codeLensProvider")
            assert isinstance(cl_cap, dict), cl_cap
            c.notify("initialized", {})

            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            c.request("$/tinoc/sync", {})

            lenses = c.request(
                "textDocument/codeLens",
                {"textDocument": {"uri": uri}},
            )["result"]
            assert isinstance(lenses, list) and len(lenses) == 2, lenses

            l0, l1 = lenses[0], lenses[1]
            assert l0["range"]["start"]["line"] == 3, l0
            assert l0["command"]["title"] == "▶ Run test", l0
            assert l0["command"]["command"] == "tinoc.runTest", l0
            assert l0["command"]["arguments"] == [uri, "test_basic"], l0

            assert l1["range"]["start"]["line"] == 8, l1
            assert l1["command"]["title"] == "▶ Run test", l1
            assert l1["command"]["command"] == "tinoc.runTest", l1
            assert l1["command"]["arguments"] == [uri, "custom arithmetic check"], l1
        finally:
            c.close()


def test_call_hierarchy_incoming_and_outgoing(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        lib_f = root / "lib.tnc"
        lib_uri = path_to_uri(lib_f)
        lib_src = (
            "pub proc leaf(): i32 {\n"              # 0
            "    return 7;\n"                       # 1
            "}\n"                                   # 2
            "pub proc middle(): i32 {\n"            # 3
            "    return leaf() + leaf();\n"         # 4
            "}\n"                                   # 5
            "pub proc local_caller(): i32 {\n"      # 6
            "    return middle();\n"                # 7
            "}\n"                                   # 8
        )
        lib_f.write_text(lib_src)

        ext_f = root / "ext_caller.tnc"
        ext_uri = path_to_uri(ext_f)
        ext_src = (
            "import lib;\n"                         # 0
            "pub proc external_entry(): i32 {\n"    # 1
            "    return lib.middle();\n"            # 2
            "}\n"                                   # 3
        )
        ext_f.write_text(ext_src)

        c = LspClient(bin_path)
        try:
            init = c.request(
                "initialize", {"rootUri": path_to_uri(root), "capabilities": {}}
            )
            assert (
                init["result"]["capabilities"].get("callHierarchyProvider") is True
            ), init["result"]["capabilities"]
            c.notify("initialized", {})

            # Open only lib.tnc; leave ext_caller.tnc unopened on disk
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": lib_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": lib_src,
                    }
                },
            )
            d = c.wait_for_diag(lib_uri)
            assert [
                x for x in d["params"]["diagnostics"] if x.get("severity", 1) == 1
            ] == [], d

            # 1. prepareCallHierarchy on `middle`
            prep = c.request(
                "textDocument/prepareCallHierarchy",
                {
                    "textDocument": {"uri": lib_uri},
                    "position": {"line": 3, "character": 11},
                },
            )["result"]
            assert isinstance(prep, list) and len(prep) == 1, prep
            middle_item = prep[0]
            assert middle_item["name"] == "middle", middle_item
            assert middle_item["uri"] == lib_uri, middle_item

            # 2. incomingCalls includes both local_caller and unopened external_entry
            inc = c.request(
                "callHierarchy/incomingCalls",
                {"item": middle_item},
            )["result"]
            inc_by_name = {entry["from"]["name"]: entry for entry in inc}
            assert "local_caller" in inc_by_name, inc
            assert "external_entry" in inc_by_name, inc

            loc_entry = inc_by_name["local_caller"]
            assert loc_entry["from"]["uri"] == lib_uri, loc_entry
            assert len(loc_entry["fromRanges"]) == 1, loc_entry
            assert loc_entry["fromRanges"][0]["start"]["line"] == 7, loc_entry

            ext_entry = inc_by_name["external_entry"]
            assert ext_entry["from"]["uri"] == ext_uri, ext_entry
            assert len(ext_entry["fromRanges"]) == 1, ext_entry
            assert ext_entry["fromRanges"][0]["start"]["line"] == 2, ext_entry

            # 3. outgoingCalls from `middle` lists `leaf` with both call-site fromRanges
            out = c.request(
                "callHierarchy/outgoingCalls",
                {"item": middle_item},
            )["result"]
            out_by_name = {entry["to"]["name"]: entry for entry in out}
            assert "leaf" in out_by_name, out
            leaf_entry = out_by_name["leaf"]
            assert leaf_entry["to"]["uri"] == lib_uri, leaf_entry
            assert len(leaf_entry["fromRanges"]) == 2, leaf_entry
            assert all(r["start"]["line"] == 4 for r in leaf_entry["fromRanges"]), (
                leaf_entry
            )
            cols = [r["start"]["character"] for r in leaf_entry["fromRanges"]]
            assert cols[0] < cols[1], leaf_entry
        finally:
            c.close()


def test_type_hierarchy_supertypes_and_subtypes(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        types_f = root / "types.tnc"
        types_uri = path_to_uri(types_f)
        types_src = (
            "pub struct Base {\n"                   # 0
            "    pub id: i32;\n"                    # 1
            "}\n"                                   # 2
            "pub struct Meta {\n"                   # 3
            "    pub tag: i32;\n"                   # 4
            "}\n"                                   # 5
            "pub struct Derived {\n"                # 6
            "    pub base: Base;\n"                 # 7
            "    pub meta: Meta;\n"                 # 8
            "}\n"                                   # 9
            "pub type BaseAlias = Base;\n"          # 10
        )
        types_f.write_text(types_src)

        ext_f = root / "ext_types.tnc"
        ext_uri = path_to_uri(ext_f)
        ext_src = (
            "import types;\n"                       # 0
            "pub struct RemoteContainer {\n"        # 1
            "    pub inner: types.Base;\n"          # 2
            "}\n"                                   # 3
            "pub type RemoteAlias = types.Base;\n"  # 4
        )
        ext_f.write_text(ext_src)

        c = LspClient(bin_path)
        try:
            init = c.request(
                "initialize", {"rootUri": path_to_uri(root), "capabilities": {}}
            )
            assert (
                init["result"]["capabilities"].get("typeHierarchyProvider") is True
            ), init["result"]["capabilities"]
            c.notify("initialized", {})

            # Open only types.tnc; leave ext_types.tnc unopened on disk
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": types_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": types_src,
                    }
                },
            )
            d = c.wait_for_diag(types_uri)
            assert [
                x for x in d["params"]["diagnostics"] if x.get("severity", 1) == 1
            ] == [], d

            # 1. Supertypes of struct `Derived` -> Base & Meta
            prep_derived = c.request(
                "textDocument/prepareTypeHierarchy",
                {
                    "textDocument": {"uri": types_uri},
                    "position": {"line": 6, "character": 13},
                },
            )["result"]
            assert isinstance(prep_derived, list) and len(prep_derived) == 1, prep_derived
            assert prep_derived[0]["name"] == "Derived", prep_derived

            sup_derived = c.request(
                "typeHierarchy/supertypes",
                {"item": prep_derived[0]},
            )["result"]
            sup_names = {it["name"] for it in sup_derived}
            assert sup_names == {"Base", "Meta"}, sup_derived

            # 2. Supertypes of alias `BaseAlias` -> Base
            prep_alias = c.request(
                "textDocument/prepareTypeHierarchy",
                {
                    "textDocument": {"uri": types_uri},
                    "position": {"line": 10, "character": 11},
                },
            )["result"]
            assert isinstance(prep_alias, list) and len(prep_alias) == 1, prep_alias
            assert prep_alias[0]["name"] == "BaseAlias", prep_alias

            sup_alias = c.request(
                "typeHierarchy/supertypes",
                {"item": prep_alias[0]},
            )["result"]
            assert [it["name"] for it in sup_alias] == ["Base"], sup_alias

            # 3. Subtypes of `Base` -> Derived, BaseAlias (same file) + RemoteContainer, RemoteAlias (cross-file)
            prep_base = c.request(
                "textDocument/prepareTypeHierarchy",
                {
                    "textDocument": {"uri": types_uri},
                    "position": {"line": 0, "character": 12},
                },
            )["result"]
            assert isinstance(prep_base, list) and len(prep_base) == 1, prep_base
            assert prep_base[0]["name"] == "Base", prep_base

            sub_base = c.request(
                "typeHierarchy/subtypes",
                {"item": prep_base[0]},
            )["result"]
            sub_by_name = {it["name"]: it for it in sub_base}
            for expected in ("Derived", "BaseAlias", "RemoteContainer", "RemoteAlias"):
                assert expected in sub_by_name, sub_base
            assert sub_by_name["Derived"]["uri"] == types_uri, sub_by_name
            assert sub_by_name["BaseAlias"]["uri"] == types_uri, sub_by_name
            assert sub_by_name["RemoteContainer"]["uri"] == ext_uri, sub_by_name
            assert sub_by_name["RemoteAlias"]["uri"] == ext_uri, sub_by_name
        finally:
            c.close()

def test_module_doc_and_upgraded_doc_comments(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / "std").mkdir()
        (root / "std" / "io.tnc").write_text(
            "//! Standard I/O helpers.\n"
            "//!\n"
            "//! Example:\n"
            "//!     io.println(1);\n"
            "\n"
            "/// Prints an integer value.\n"
            "///\n"
            "///     io.println(42);\n"
            "pub proc println(v: i32): void {}\n"
        )
        (root / "mathlib.tnc").write_text(
            "//! Fast integer math utilities.\n"
            "//!\n"
            "//! Provides checked helpers:\n"
            "//!   - `add(a, b)`\n"
            "\n"
            "/// Adds two integers together.\n"
            "///\n"
            "/// Example:\n"
            "///     let s = mathlib.add(2, 3);\n"
            "pub proc add(a: i32, b: i32): i32 {\n"
            "    return a + b;\n"
            "}\n"
        )

        main_f = root / "main.tnc"
        main_src = (
            "//! Application entry module.\n"
            "//!\n"
            "//! Uses `mathlib` and `std.io`.\n"
            "\n"
            "import mathlib;\n"
            "import std.io;\n"
            "\n"
            "proc main(): c_int {\n"
            "    let r = mathlib.add(10, 20);\n"
            "    io.println(r);\n"
            "    return 0;\n"
            "}\n"
        )
        main_f.write_text(main_src)
        main_uri = path_to_uri(main_f)

        c = LspClient(bin_path, extra_args=[f"-std={root / 'std'}"])
        try:
            c.request(
                "initialize",
                {
                    "workspaceFolders": [{"uri": path_to_uri(root), "name": "proj"}],
                    "capabilities": {},
                },
            )
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": main_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": main_src,
                    }
                },
            )
            diags = c.wait_for_diag(main_uri)
            assert diags["params"]["diagnostics"] == [], f"unexpected diags: {diags}"

            # 1. Hover on `mathlib` in `let r = mathlib.add(10, 20);` (line 8, col 14)
            hov_mod = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 8, "character": 14},
                },
            )
            mod_md = hov_mod["result"]["contents"]["value"]
            assert "Fast integer math utilities." in mod_md, f"missing module doc: {mod_md!r}"
            assert "  - `add(a, b)`" in mod_md, f"indentation lost in module doc: {mod_md!r}"

            # 2. Hover on `io` in `io.println(r);` (line 9, col 5)
            hov_io = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 9, "character": 5},
                },
            )
            io_md = hov_io["result"]["contents"]["value"]
            assert "Standard I/O helpers." in io_md, f"missing std.io module doc: {io_md!r}"
            assert "    io.println(1);" in io_md, f"indentation lost in std.io doc: {io_md!r}"

            # 3. Hover on `add` in `mathlib.add(10, 20)` (line 8, col 21)
            hov_add = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 8, "character": 21},
                },
            )
            add_md = hov_add["result"]["contents"]["value"]
            assert "Adds two integers together." in add_md, f"missing proc doc: {add_md!r}"
            assert "    let s = mathlib.add(2, 3);" in add_md, f"indentation lost in proc doc: {add_md!r}"

            # 4. Completion of module name `math` carries module //! doc
            comp_mod = c.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 8, "character": 16},
                },
            )
            items = comp_mod["result"]["items"] if isinstance(comp_mod["result"], dict) else comp_mod["result"]
            math_items = [it for it in items if it.get("label") == "mathlib"]
            assert math_items, f"mathlib missing from completion: {items}"
            doc_obj = math_items[0].get("documentation", {})
            doc_val = doc_obj.get("value", "") if isinstance(doc_obj, dict) else str(doc_obj)
            assert "Fast integer math utilities." in doc_val, f"module completion doc missing: {math_items[0]}"

            # 5. signatureHelp on `mathlib.add(10, 20)` includes /// documentation
            sig = c.request(
                "textDocument/signatureHelp",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 8, "character": 24},
                },
            )
            sigs = sig["result"]["signatures"]
            assert sigs, f"empty signatures: {sig}"
            sig_doc = sigs[0].get("documentation", {})
            sig_doc_val = sig_doc.get("value", "") if isinstance(sig_doc, dict) else str(sig_doc)
            assert "Adds two integers together." in sig_doc_val, f"sigHelp doc missing: {sigs[0]}"

            # 6. source.organizeImports preserves //! top-level docs above sorted imports
            ca = c.request(
                "textDocument/codeAction",
                {
                    "textDocument": {"uri": main_uri},
                    "range": {
                        "start": {"line": 0, "character": 0},
                        "end": {"line": 10, "character": 0},
                    },
                    "context": {"diagnostics": [], "only": ["source.organizeImports"]},
                },
            )
            actions = ca["result"] or []
            org = [a for a in actions if a.get("kind") == "source.organizeImports"]
            assert org, f"missing organizeImports action: {actions}"
            edits = org[0]["edit"]["changes"][main_uri]
            assert edits, f"no edits in organizeImports: {org[0]}"
            # Edit must start at line 4 (first import), NOT line 0 (//! header)
            assert edits[0]["range"]["start"]["line"] == 4, (
                f"organizeImports touched //! header: {edits[0]}"
            )
            assert edits[0]["newText"].startswith("import std.io;"), (
                f"imports not sorted: {edits[0]['newText']!r}"
            )
        finally:
            c.close()


def test_doc_comment_diagnostics_and_recovery(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        bad_f = root / "bad_docs.tnc"
        bad_src = (
            "const A: i32 = 1;\n"
            "//! Misplaced module doc\n"
            "/// Detached doc\n"
            "\n"
            "proc main(): c_int {\n"
            "    /// Statement doc\n"
            "    let x: i32 = A;\n"
            "    return x;\n"
            "}\n"
            "/// Dangling EOF doc\n"
        )
        bad_f.write_text(bad_src)
        bad_uri = path_to_uri(bad_f)

        c = LspClient(bin_path)
        try:
            c.request(
                "initialize",
                {
                    "workspaceFolders": [{"uri": path_to_uri(root), "name": "proj"}],
                    "capabilities": {},
                },
            )
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": bad_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": bad_src,
                    }
                },
            )
            diags = c.wait_for_diag(bad_uri)
            msgs = [d["message"] for d in diags["params"]["diagnostics"]]
            assert any("only allowed at the start of a file" in m for m in msgs), f"missing //! diag: {msgs}"
            assert any("separated from declaration by a blank line" in m for m in msgs), f"missing detached /// diag: {msgs}"
            assert any("not allowed on statements" in m for m in msgs), f"missing stmt /// diag: {msgs}"
            assert any("dangling doc comment" in m for m in msgs), f"missing EOF /// diag: {msgs}"

            # Worker must stay alive and recover cleanly after fixing the file
            good_src = (
                "//! Clean module doc\n"
                "/// Clean constant\n"
                "const A: i32 = 1;\n"
                "/// Entry point\n"
                "proc main(): c_int {\n"
                "    return A;\n"
                "}\n"
            )
            c.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": bad_uri, "version": 2},
                    "contentChanges": [{"text": good_src}],
                },
            )
            diags2 = c.wait_for_diag(bad_uri)
            assert diags2["params"]["diagnostics"] == [], f"expected clean recovery: {diags2}"
        finally:
            c.close()


def test_real_std_module_doc_hover(bin_path: str):
    repo_std = Path(__file__).resolve().parent.parent / "std"
    assert repo_std.is_dir(), f"missing std dir: {repo_std}"
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        main_f = root / "main.tnc"
        main_src = (
            "import std.mem;\n"
            "import std.fs;\n"
            "\n"
            "proc main(): c_int {\n"
            "    let _sz = mem.kb(1);\n"
            "    let _ok = fs.exists(\"a.txt\");\n"
            "    return 0;\n"
            "}\n"
        )
        main_f.write_text(main_src)
        main_uri = path_to_uri(main_f)

        c = LspClient(bin_path, extra_args=[f"-std={repo_std}"])
        try:
            c.request(
                "initialize",
                {
                    "workspaceFolders": [{"uri": path_to_uri(root), "name": "proj"}],
                    "capabilities": {},
                },
            )
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": main_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": main_src,
                    }
                },
            )
            diags = c.wait_for_diag(main_uri)
            assert [
                x for x in diags["params"]["diagnostics"] if x.get("severity", 1) == 1
            ] == [], f"unexpected error diags: {diags}"

            # Hover on `mem` in `let sz = mem.kb(1);` (line 4, col 14)
            hov_mem = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 4, "character": 14},
                },
            )
            mem_md = hov_mem["result"]["contents"]["value"]
            assert "Memory utilities and bump-pointer arena allocator" in mem_md, f"missing std.mem //! doc: {mem_md!r}"
            assert "Arena" in mem_md, f"missing Arena doc in std.mem hover: {mem_md!r}"

            # Hover on `fs` in `let _ext = fs.path_ext("a.txt");` (line 5, col 15)
            hov_fs = c.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 5, "character": 14},
                },
            )
            fs_md = hov_fs["result"]["contents"]["value"]
            assert "Filesystem operations" in fs_md, f"missing std.fs //! doc: {fs_md!r}"
            assert "read_to_string" in fs_md, f"missing read_to_string doc in std.fs hover: {fs_md!r}"
        finally:
            c.close()



def test_associated_receiver_completions_and_hover(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        geo_f = root / "geo.tnc"
        geo_src = (
            "pub struct Pt {\n"
            "    pub x: i32;\n"
            "    pub y: i32;\n"
            "}\n"
            "\n"
            "/// Creates a point at the origin.\n"
            "pub proc Pt.origin(): Pt {\n"
            "    return .{ .x = 0, .y = 0 };\n"
            "}\n"
            "\n"
            "/// Returns x + y.\n"
            "pub proc (p: &Pt) sum(): i32 {\n"
            "    return p.&.x + p.&.y;\n"
            "}\n"
            "\n"
            "proc (p: &Pt) secret(): i32 {\n"
            "    return p.&.x;\n"
            "}\n"
        )
        geo_f.write_text(geo_src)

        main_f = root / "main.tnc"
        main_src = (
            "import geo;\n"
            "\n"
            "pub struct Vec2 {\n"
            "    pub x: f32;\n"
            "    pub y: f32;\n"
            "}\n"
            "\n"
            "/// Constructs a Vec2.\n"
            "pub proc Vec2.new(x: f32, y: f32): Vec2 {\n"
            "    return .{ .x = x, .y = y };\n"
            "}\n"
            "\n"
            "pub proc (v: Vec2) dot(other: Vec2): f32 {\n"
            "    return v.x * other.x + v.y * other.y;\n"
            "}\n"
            "\n"
            "pub proc (v: &Vec2) is_zero(): bool {\n"
            "    return v.&.x == 0.0 and v.&.y == 0.0;\n"
            "}\n"
            "\n"
            "/// Scales vector in place.\n"
            "pub proc (v: &mut Vec2) scale(factor: f32): void {\n"
            "    v.&.x *= factor;\n"
            "    v.&.y *= factor;\n"
            "}\n"
            "\n"
            "pub proc (p: *Vec2) read_x(): f32 {\n"
            "    return p.*.x;\n"
            "}\n"
            "\n"
            "pub proc (p: *mut Vec2) write_xy(x: f32, y: f32): void {\n"
            "    p.*.x = x;\n"
            "    p.*.y = y;\n"
            "}\n"
            "\n"
            "pub struct Option($T) {\n"
            "    pub has_val: bool;\n"
            "    pub val: $T;\n"
            "}\n"
            "\n"
            "/// Wraps a value in Option.\n"
            "pub proc Option($T).some(val: $T): Option($T) {\n"
            "    return .{ .has_val = true, .val = val };\n"
            "}\n"
            "\n"
            "pub proc (o: &Option($T)) unwrap_or(fb: $T): $T {\n"
            "    if o.&.has_val { return o.&.val; }\n"
            "    return fb;\n"
            "}\n"
            "\n"
            "proc main(): c_int {\n"
            "    let v: Vec2 = Vec2.new(1.0, 2.0);\n"
            "    mut mv: Vec2 = Vec2.new(3.0, 4.0);\n"
            "    let p: *Vec2 = &raw v;\n"
            "    let mp: *mut Vec2 = &raw mut mv;\n"
            "    mv.scale(2.0);\n"
            "    Vec2.scale(&mut mv, 0.5);\n"
            "    let _o: Option(i32) = Option(i32).some(42);\n"
            "    let _pt = geo.Pt.origin();\n"
            "    let _s = _pt.sum();\n"
            "    return 0;\n"
            "}\n"
        )
        main_f.write_text(main_src)
        main_uri = path_to_uri(main_f)

        c = LspClient(bin_path)
        try:
            c.request(
                "initialize",
                {
                    "workspaceFolders": [{"uri": path_to_uri(root), "name": "proj"}],
                    "capabilities": {},
                },
            )
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": main_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": main_src,
                    }
                },
            )
            diags = c.wait_for_diag(main_uri)
            assert [
                x for x in diags["params"]["diagnostics"] if x.get("severity", 1) == 1
            ] == [], f"unexpected error diags: {diags}"

            # 1. Hover on associated proc def (`Vec2.new`), dot-call (`mv.scale`),
            #    UFCS call (`Vec2.scale`), and generic associated proc (`Option(i32).some`)
            def hover_at(line_substr: str, token: str) -> str:
                lines = main_src.splitlines()
                for li, ln in enumerate(lines):
                    if line_substr in ln:
                        ci = ln.index(token) + 1
                        r = c.request(
                            "textDocument/hover",
                            {
                                "textDocument": {"uri": main_uri},
                                "position": {"line": li, "character": ci},
                            },
                        )
                        assert r["result"] is not None, f"no hover at {line_substr!r}/{token!r}"
                        return r["result"]["contents"]["value"]
                raise AssertionError(f"line not found: {line_substr!r}")

            h_new = hover_at("let v: Vec2 = Vec2.new(1.0, 2.0);", "new")
            assert "proc Vec2.new(x: f32, y: f32): Vec2" in h_new, h_new
            assert "Constructs a Vec2." in h_new, h_new

            h_dot = hover_at("mv.scale(2.0);", "scale")
            assert "proc (v: &mut Vec2) scale(factor: f32): void" in h_dot, h_dot
            assert "Scales vector in place." in h_dot, h_dot

            h_ufcs = hover_at("Vec2.scale(&mut mv, 0.5);", "scale")
            assert "proc (v: &mut Vec2) scale(factor: f32): void" in h_ufcs, h_ufcs

            h_gen = hover_at("Option(i32).some(42);", "some")
            assert "proc Option($T).some(val: $T): Option($T)" in h_gen, h_gen
            assert "Wraps a value in Option." in h_gen, h_gen

            # 2. Completion checks via didChange probes inside main()
            def complete_after(expr: str) -> set[str]:
                probe_src = main_src.replace("    return 0;", f"    {expr}\n    return 0;")
                ver = getattr(complete_after, "ver", 2)
                complete_after.ver = ver + 1
                c.notify(
                    "textDocument/didChange",
                    {
                        "textDocument": {"uri": main_uri, "version": ver},
                        "contentChanges": [{"text": probe_src}],
                    },
                )
                lines = probe_src.splitlines()
                li = next(i for i, l in enumerate(lines) if f"    {expr}" == l)
                ci = len(lines[li])
                r = c.request(
                    "textDocument/completion",
                    {
                        "textDocument": {"uri": main_uri},
                        "position": {"line": li, "character": ci},
                    },
                )
                items = r["result"] or []
                if isinstance(items, dict):
                    items = items.get("items", [])
                return {it["label"] for it in items}

            # Immutable value `v.` -> fields + T + &T (no &mut T, *T, *mut T, or assoc `new`)
            v_labels = complete_after("v.")
            assert {"x", "y", "dot", "is_zero"}.issubset(v_labels), v_labels
            assert "scale" not in v_labels, v_labels
            assert "read_x" not in v_labels, v_labels
            assert "write_xy" not in v_labels, v_labels
            assert "new" not in v_labels, v_labels

            # Mutable value `mv.` -> fields + T + &T + &mut T
            mv_labels = complete_after("mv.")
            assert {"x", "y", "dot", "is_zero", "scale"}.issubset(mv_labels), mv_labels
            assert "read_x" not in mv_labels, mv_labels
            assert "new" not in mv_labels, mv_labels

            # Const raw ptr `p.` -> only `*T` receiver (`read_x`), no fields or `*mut`
            p_labels = complete_after("p.")
            assert "read_x" in p_labels, p_labels
            assert "write_xy" not in p_labels, p_labels
            assert "dot" not in p_labels, p_labels
            assert "x" not in p_labels, p_labels

            # Mut raw ptr `mp.` -> `*T` + `*mut T`
            mp_labels = complete_after("mp.")
            assert {"read_x", "write_xy"}.issubset(mp_labels), mp_labels
            assert "scale" not in mp_labels, mp_labels
            assert "x" not in mp_labels, mp_labels

            # Type/UFCS `Vec2.` -> associated + all receiver methods, no fields
            t_labels = complete_after("Vec2.")
            assert {"new", "dot", "is_zero", "scale", "read_x", "write_xy"}.issubset(t_labels), t_labels
            assert "x" not in t_labels, t_labels

            # Generic Type/UFCS `Option(i32).` -> `some`, `unwrap_or`
            opt_labels = complete_after("Option(i32).")
            assert {"some", "unwrap_or"}.issubset(opt_labels), opt_labels

            # Module-qualified Type/UFCS `geo.Pt.` -> pub `origin`, `sum`, NOT private `secret`
            gpt_labels = complete_after("geo.Pt.")
            assert {"origin", "sum"}.issubset(gpt_labels), gpt_labels
            assert "secret" not in gpt_labels, gpt_labels

            # Module namespace `geo.` -> `Pt`, NOT associated procs `origin`/`sum`
            g_labels = complete_after("geo.")
            assert "Pt" in g_labels, g_labels
            assert "origin" not in g_labels, g_labels
            assert "sum" not in g_labels, g_labels
        finally:
            c.close()


def test_associated_receiver_sighelp_and_doc_symbols(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        f = root / "sig.tnc"
        src = (
            "pub struct Vec2 {\n"
            "    pub x: f32;\n"
            "    pub y: f32;\n"
            "}\n"
            "\n"
            "pub proc Vec2.new(x: f32, y: f32): Vec2 {\n"
            "    return .{ .x = x, .y = y };\n"
            "}\n"
            "\n"
            "pub proc (v: &mut Vec2) scale(factor: f32): void {\n"
            "    v.&.x *= factor;\n"
            "    v.&.y *= factor;\n"
            "}\n"
            "\n"
            "pub struct Box($T) {\n"
            "    pub val: $T;\n"
            "}\n"
            "\n"
            "pub proc Box($T).make(val: $T): Box($T) {\n"
            "    return .{ .val = val };\n"
            "}\n"
            "\n"
            "proc main(): c_int {\n"
            "    mut v: Vec2 = Vec2.new(1.0, 2.0);\n"
            "    v.scale(2.0);\n"
            "    Vec2.scale(&mut v, 0.5);\n"
            "    let _b = Box(i32).make(7);\n"
            "    return 0;\n"
            "}\n"
        )
        f.write_text(src)
        uri = path_to_uri(f)

        c = LspClient(bin_path)
        try:
            c.request(
                "initialize",
                {
                    "workspaceFolders": [{"uri": path_to_uri(root), "name": "proj"}],
                    "capabilities": {},
                },
            )
            c.notify("initialized", {})
            c.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": src,
                    }
                },
            )
            c.wait_for_diag(uri)

            lines = src.splitlines()

            # 1. Dot-call signatureHelp (`v.scale(2.0)`) hides `self`
            li_dot = next(i for i, l in enumerate(lines) if "v.scale(2.0);" in l)
            ci_dot = lines[li_dot].index("2.0")
            r_dot = c.request(
                "textDocument/signatureHelp",
                {"textDocument": {"uri": uri}, "position": {"line": li_dot, "character": ci_dot}},
            )
            sig_dot = r_dot["result"]["signatures"][0]
            params_dot = [p["label"] for p in sig_dot["parameters"]]
            assert params_dot == ["factor: f32"], f"dot sigHelp params: {params_dot}"
            assert r_dot["result"]["activeParameter"] == 0

            # 2. UFCS signatureHelp (`Vec2.scale(&mut v, 0.5)`) shows `self` as param 0
            li_ufcs = next(i for i, l in enumerate(lines) if "Vec2.scale(&mut v, 0.5);" in l)
            ci_ufcs = lines[li_ufcs].index("0.5")
            r_ufcs = c.request(
                "textDocument/signatureHelp",
                {"textDocument": {"uri": uri}, "position": {"line": li_ufcs, "character": ci_ufcs}},
            )
            sig_ufcs = r_ufcs["result"]["signatures"][0]
            params_ufcs = [p["label"] for p in sig_ufcs["parameters"]]
            assert params_ufcs == ["v: &mut Vec2", "factor: f32"], f"UFCS sigHelp params: {params_ufcs}"
            assert r_ufcs["result"]["activeParameter"] == 1

            # 3. Generic associated proc signatureHelp (`Box(i32).make(7)`) skips `($T)`
            li_gen = next(i for i, l in enumerate(lines) if "Box(i32).make(7);" in l)
            ci_gen = lines[li_gen].index("7")
            r_gen = c.request(
                "textDocument/signatureHelp",
                {"textDocument": {"uri": uri}, "position": {"line": li_gen, "character": ci_gen}},
            )
            sig_gen = r_gen["result"]["signatures"][0]
            params_gen = [p["label"] for p in sig_gen["parameters"]]
            assert params_gen == ["val: $T"], f"generic assoc sigHelp params: {params_gen}"

            # 4. documentSymbol shows Owner.method with SymbolKind.Method (6)
            r_ds = c.request("textDocument/documentSymbol", {"textDocument": {"uri": uri}})
            syms = {s["name"]: s["kind"] for s in r_ds["result"]}
            assert syms.get("Vec2.new") == 6, syms
            assert syms.get("Vec2.scale") == 6, syms
            assert syms.get("Box.make") == 6, syms
        finally:
            c.close()


def test_associated_receiver_def_refs_rename_call_hierarchy(bin_path: str):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        geo_f = root / "geo.tnc"
        geo_src = (
            "pub struct Pt {\n"
            "    pub x: i32;\n"
            "    pub y: i32;\n"
            "}\n"
            "\n"
            "pub proc Pt.origin(): Pt {\n"
            "    return .{ .x = 0, .y = 0 };\n"
            "}\n"
            "\n"
            "pub proc (p: &Pt) sum(): i32 {\n"
            "    return p.&.x + p.&.y;\n"
            "}\n"
        )
        geo_f.write_text(geo_src)
        geo_uri = path_to_uri(geo_f)

        main_f = root / "main.tnc"
        main_src = (
            "import geo;\n"
            "\n"
            "proc main(): c_int {\n"
            "    let p: geo.Pt = geo.Pt.origin();\n"
            "    let a: i32 = p.sum();\n"
            "    let b: i32 = geo.Pt.sum(&p);\n"
            "    let fp: proc(p: &geo.Pt): i32 = geo.Pt.sum;\n"
            "    let _c: i32 = a + b + fp(&p);\n"
            "    return 0;\n"
            "}\n"
        )
        main_f.write_text(main_src)
        main_uri = path_to_uri(main_f)

        c = LspClient(bin_path)
        try:
            c.request(
                "initialize",
                {
                    "workspaceFolders": [{"uri": path_to_uri(root), "name": "proj"}],
                    "capabilities": {},
                },
            )
            c.notify("initialized", {})
            for u, t in [(geo_uri, geo_src), (main_uri, main_src)]:
                c.notify(
                    "textDocument/didOpen",
                    {"textDocument": {"uri": u, "languageId": "tinoc", "version": 1, "text": t}},
                )
            c.wait_for_diag(main_uri)

            mlines = main_src.splitlines()
            li_dot = next(i for i, l in enumerate(mlines) if "p.sum();" in l)
            ci_dot = mlines[li_dot].index("sum") + 1
            li_ufcs = next(i for i, l in enumerate(mlines) if "geo.Pt.sum(&p);" in l)
            ci_ufcs = mlines[li_ufcs].index("sum") + 1
            li_fp = next(i for i, l in enumerate(mlines) if "= geo.Pt.sum;" in l)
            ci_fp = mlines[li_fp].index("sum") + 1

            # 1. Go-to-definition from dot-call, UFCS call, and fn-ptr all jump to geo.tnc:9
            for li, ci in [(li_dot, ci_dot), (li_ufcs, ci_ufcs), (li_fp, ci_fp)]:
                r_def = c.request(
                    "textDocument/definition",
                    {"textDocument": {"uri": main_uri}, "position": {"line": li, "character": ci}},
                )
                locs = r_def["result"]
                if isinstance(locs, dict):
                    locs = [locs]
                assert len(locs) >= 1, f"def missing at {li}:{ci}"
                assert locs[0]["uri"] == geo_uri, locs
                assert locs[0]["range"]["start"]["line"] == 9, locs

            # 2. References finds def in geo.tnc + all 3 uses in main.tnc
            r_refs = c.request(
                "textDocument/references",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": li_dot, "character": ci_dot},
                    "context": {"includeDeclaration": True},
                },
            )
            refs = r_refs["result"]
            assert len(refs) == 4, f"expected 4 refs (def+dot+ufcs+fp), got {refs}"

            # 3. Cross-file rename `sum` -> `total` updates geo.tnc (1) + main.tnc (3)
            r_ren = c.request(
                "textDocument/rename",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": li_dot, "character": ci_dot},
                    "newName": "total",
                },
            )
            changes = r_ren["result"]["changes"]
            assert len(changes[geo_uri]) == 1, changes
            assert len(changes[main_uri]) == 3, changes

            # 4. Rename collision against field `x` and method `origin` on `Pt`
            for bad_name in ("x", "origin"):
                r_col = c.request(
                    "textDocument/rename",
                    {
                        "textDocument": {"uri": main_uri},
                        "position": {"line": li_dot, "character": ci_dot},
                        "newName": bad_name,
                    },
                )
                assert "error" in r_col and r_col["error"]["code"] == -32602, r_col

            # 5. callHierarchy: prepare + incomingCalls finds `main`
            r_prep = c.request(
                "textDocument/prepareCallHierarchy",
                {"textDocument": {"uri": main_uri}, "position": {"line": li_dot, "character": ci_dot}},
            )
            assert r_prep["result"] and len(r_prep["result"]) == 1, r_prep
            r_inc = c.request("callHierarchy/incomingCalls", {"item": r_prep["result"][0]})
            callers = [x["from"]["name"] for x in r_inc["result"]]
            assert "main" in callers, r_inc
        finally:
            c.close()


def main():
    ap = argparse.ArgumentParser(description="Tinoc LSP test suite")
    ap.add_argument("--bin", default="./out/tinoc", help="Path to tinoc binary")
    ap.add_argument(
        "--scale-files", type=int, default=50, help="File count for scale benchmark"
    )
    ap.add_argument(
        "--scale-lines",
        type=int,
        default=120,
        help="Lines per file for scale benchmark",
    )
    args = ap.parse_args()

    print("\n\033[1mtinoc\033[0m \033[36m▸\033[0m LSP test suite")
    print("\033[2m────────────────────────────────────────\033[0m")

    tests = [
        ("lifecycle & capabilities", lambda: test_lifecycle_and_capabilities(args.bin)),
        (
            "incremental sync & debounce",
            lambda: test_incremental_sync_and_debounce(args.bin),
        ),
        (
            "workspace root & multi-foreign",
            lambda: test_workspace_root_and_multi_foreign_diags(args.bin),
        ),
        ("queries & codeAction", lambda: test_lsp_queries_and_code_actions(args.bin)),
        ("supervisor crash recovery", lambda: test_crash_recovery(args.bin)),
        (
            "workspace/symbol & pipelined crash",
            lambda: test_workspace_symbols_and_pipelined_crash(args.bin),
        ),
        ("smart completions", lambda: test_smart_completions(args.bin)),
        (
            "semantic tokens & qual sigHelp",
            lambda: test_semantic_tokens_and_signature_help(args.bin),
        ),
        ("generics (3A+3B) full LSP", lambda: test_generics_lsp(args.bin)),
        (
            f"scale ({args.scale_files} files)",
            lambda: test_scale_benchmark(args.bin, args.scale_files, args.scale_lines),
        ),
        (
            "doc store realloc & swap-remove",
            lambda: test_doc_store_realloc_and_swap_remove(args.bin),
        ),
        (
            "re-initialize & rootPath safety",
            lambda: test_reinit_and_root_path(args.bin),
        ),
        (
            "JSON-RPC framing & parser hardening",
            lambda: test_jsonrpc_framing_and_parser_hardening(args.bin),
        ),
        (
            "URI & import path traversal",
            lambda: test_uri_and_import_path_traversal(args.bin),
        ),
        (
            "UTF-16, CRLF & foreign diag clear",
            lambda: test_utf16_crlf_and_foreign_diag_lifecycle(args.bin),
        ),
        (
            "non-blocking >128 KiB burst",
            lambda: test_nonblocking_large_burst(args.bin),
        ),
        (
            "$/cancelRequest & -32800",
            lambda: test_cancel_request(args.bin),
        ),
        (
            "positionEncoding negotiation",
            lambda: test_position_encoding_negotiation(args.bin),
        ),
        (
            "rich diagnostics & relatedInfo",
            lambda: test_rich_diagnostics_and_related_info(args.bin),
        ),
        (
            "foreign-diagnostic ownership",
            lambda: test_foreign_diag_ownership(args.bin),
        ),
        (
            "generic proc body indexing",
            lambda: test_generic_proc_body_indexing(args.bin),
        ),
        (
            "lexical {} block scope precision",
            lambda: test_lexical_block_scope_precision(args.bin),
        ),
        (
            "resilient parser & sema recovery",
            lambda: test_resilient_parser_and_sema_recovery(args.bin),
        ),
        (
            "reverse-dep invalidation & cache",
            lambda: test_reverse_dep_invalidation_and_export_cache(args.bin),
        ),
        (
            "pkg visibility in completions",
            lambda: test_pkg_visibility_completions(args.bin),
        ),
        (
            "root-jail symlink & mod sym_id",
            lambda: test_root_jail_symlink_and_mod_sym_id(args.bin),
        ),
        (
            "multi-root workspaceFolders",
            lambda: test_multi_root_workspace_folders(args.bin),
        ),
        (
            "lexer ws indexer & watchedFiles",
            lambda: test_lexer_ws_indexer_and_watched_files(args.bin),
        ),
        (
            "workspace-wide refs (unopened)",
            lambda: test_workspace_wide_references_unopened(args.bin),
        ),
        (
            "workspace rename versioned edits",
            lambda: test_workspace_wide_rename_versioned_doc_changes(args.bin),
        ),
        (
            "rename collision detection -32602",
            lambda: test_rename_collision_detection(args.bin),
        ),
        (
            "workspace/willRenameFiles",
            lambda: test_will_rename_files(args.bin),
        ),
        (
            "hierarchical documentSymbol",
            lambda: test_hierarchical_document_symbol(args.bin),
        ),
        (
            "struct/union/field ABI layout hover",
            lambda: test_abi_layout_hover(args.bin),
        ),
        (
            "auto-import completion & resolve",
            lambda: test_auto_import_completions_and_resolve(args.bin),
        ),
        (
            "codeAction W001 & auto-import",
            lambda: test_code_action_w001_and_auto_import(args.bin),
        ),
        (
            "codeAction source.organizeImports",
            lambda: test_code_action_organize_imports(args.bin),
        ),
        (
            "minimal-diff fmt & rangeFormatting",
            lambda: test_minimal_diff_formatting_and_range_formatting(args.bin),
        ),
        (
            "semanticTokens/full/delta",
            lambda: test_semantic_tokens_full_delta(args.bin),
        ),
        (
            "foldingRange imports/comments/blocks",
            lambda: test_folding_range(args.bin),
        ),
        (
            "selectionRange nested chains",
            lambda: test_selection_range(args.bin),
        ),
        (
            "LocationLink def & typeDefinition",
            lambda: test_location_link_definition_and_type_definition(args.bin),
        ),
        (
            "$/progress workDoneProgress",
            lambda: test_work_done_progress(args.bin),
        ),
        (
            "codeLens for #test procs",
            lambda: test_code_lens_for_tests(args.bin),
        ),
        (
            "callHierarchy incoming & outgoing",
            lambda: test_call_hierarchy_incoming_and_outgoing(args.bin),
        ),
        (
            "typeHierarchy super & subtypes",
            lambda: test_type_hierarchy_supertypes_and_subtypes(args.bin),
        ),
        (
            "//! module docs & upgraded /// LSP",
            lambda: test_module_doc_and_upgraded_doc_comments(args.bin),
        ),
        (
            "doc comment diagnostics & recovery",
            lambda: test_doc_comment_diagnostics_and_recovery(args.bin),
        ),
        (
            "real std.mem/std.fs //! hover docs",
            lambda: test_real_std_module_doc_hover(args.bin),
        ),
        (
            "assoc/recv completions & hover",
            lambda: test_associated_receiver_completions_and_hover(args.bin),
        ),
        (
            "assoc/recv sigHelp & docSymbols",
            lambda: test_associated_receiver_sighelp_and_doc_symbols(args.bin),
        ),
        (
            "assoc/recv def/refs/rename/calls",
            lambda: test_associated_receiver_def_refs_rename_call_hierarchy(args.bin),
        ),
    ]

    passed = 0
    for name, fn in tests:
        if run_test(name, fn):
            passed += 1

    print("\033[2m────────────────────────────────────────\033[0m")
    color = "\033[32m" if passed == len(tests) else "\033[31m"
    print(f"  \033[1m{color}{passed}/{len(tests)} passed\033[0m\n")
    sys.exit(0 if passed == len(tests) else 1)


if __name__ == "__main__":
    main()
