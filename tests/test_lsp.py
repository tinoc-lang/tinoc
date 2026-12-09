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
            assert d0["params"]["diagnostics"] == [], d0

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
            c.wait_for_diag(uri, predicate=lambda ds: len(ds) == 0)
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
            assert st_cap["full"] is True and st_cap["range"] is True, st_cap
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
            assert d0["params"]["diagnostics"] == [], d0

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

        c = LspClient(bin_path)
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
