import json
import os
import select
import subprocess
import sys
import tempfile

def _parse_bin_arg(argv: list[str]) -> str:
    args = argv[1:]
    if len(args) >= 2 and args[0] == "--bin":
        return args[1]
    if len(args) >= 1 and args[0].startswith("--bin="):
        return args[0].split("=", 1)[1]
    if len(args) >= 1 and not args[0].startswith("-"):
        return args[0]
    return "./out/tinoc"


BIN = _parse_bin_arg(sys.argv)
TIMEOUT_SEC = 5.0


class LspClient:
    def __init__(self, binary: str, std_dir: str):
        env = os.environ.copy()
        env["TINOC_LSP_TEST"] = "1"
        self.proc = subprocess.Popen(
            [binary, "lsp", f"-std={std_dir}"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
        )
        self.next_id = 1
        self.diagnostics: dict[str, list] = {}

    def send(self, obj: dict):
        body = json.dumps(obj).encode("utf-8")
        frame = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
        self.proc.stdin.write(frame)
        self.proc.stdin.flush()

    def request(self, method: str, params=None) -> int:
        req_id = self.next_id
        self.next_id += 1
        msg = {"jsonrpc": "2.0", "id": req_id, "method": method}
        if params is not None:
            msg["params"] = params
        self.send(msg)
        return req_id

    def notify(self, method: str, params=None):
        msg = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            msg["params"] = params
        self.send(msg)

    def _read_exact(self, n: int) -> bytes:
        buf = bytearray()
        fd = self.proc.stdout.fileno()
        while len(buf) < n:
            r, _, _ = select.select([fd], [], [], TIMEOUT_SEC)
            if not r:
                raise TimeoutError("Timed out waiting for LSP stdout")
            chunk = os.read(fd, n - len(buf))
            if not chunk:
                raise EOFError("LSP closed stdout unexpectedly")
            buf.extend(chunk)
        return bytes(buf)

    def read_msg(self) -> dict:
        fd = self.proc.stdout.fileno()
        header = bytearray()
        while not header.endswith(b"\r\n\r\n"):
            r, _, _ = select.select([fd], [], [], TIMEOUT_SEC)
            if not r:
                raise TimeoutError("Timed out waiting for LSP header")
            b = os.read(fd, 1)
            if not b:
                raise EOFError("LSP closed stdout while reading header")
            header.extend(b)

        content_len = None
        for line in header.decode("ascii", errors="replace").split("\r\n"):
            if line.lower().startswith("content-length:"):
                content_len = int(line.split(":", 1)[1].strip())
        assert content_len is not None, f"Missing Content-Length in {header!r}"
        return json.loads(self._read_exact(content_len).decode("utf-8"))

    def wait_response(self, req_id: int) -> dict:
        while True:
            msg = self.read_msg()
            if msg.get("method") == "textDocument/publishDiagnostics":
                p = msg["params"]
                self.diagnostics[p["uri"]] = p["diagnostics"]
                continue
            if msg.get("id") == req_id:
                return msg

    def wait_diag(self, uri: str) -> list:
        while True:
            msg = self.read_msg()
            if msg.get("method") == "textDocument/publishDiagnostics":
                p = msg["params"]
                self.diagnostics[p["uri"]] = p["diagnostics"]
                if p["uri"] == uri:
                    return p["diagnostics"]

    def close(self) -> int:
        self.proc.stdin.close()
        return self.proc.wait(timeout=TIMEOUT_SEC)


passed = 0
failed = 0


def check(name: str, cond: bool, detail=""):
    global passed, failed
    if cond:
        passed += 1
        print(f"[PASS] {name}")
    else:
        failed += 1
        print(f"[FAIL] {name} -> {detail}")


def find_pos(text: str, needle: str, offset: int = 0) -> tuple[int, int]:
    for ln, line in enumerate(text.splitlines()):
        idx = line.find(needle)
        if idx >= 0:
            return ln, idx + offset
    raise ValueError(f"Needle not found: {needle!r}")


def main():
    with tempfile.TemporaryDirectory() as raw_td:
        td = os.path.realpath(raw_td)
        std_dir = os.path.join(td, "fake_std")
        os.makedirs(std_dir)
        with open(os.path.join(std_dir, "mem.tnc"), "w") as f:
            f.write("pub const STD_MEM_OK: i32 = 1;\n")
        with open(os.path.join(std_dir, "io.tnc"), "w") as f:
            f.write("pub const STD_IO_OK: i32 = 1;\n")

        helper_path = os.path.join(td, "helper.tnc")
        main_path = os.path.join(td, "main.tnc")
        helper_uri = "file://" + helper_path
        main_uri = "file://" + main_path

        helper_code = (
            "pub enum CalcErr : error {\n"
            "    Overflow,\n"
            "    BadInput,\n"
            "}\n"
            "\n"
            "pub struct Vec2 {\n"
            "    pub x: i32;\n"
            "    pub y: i32;\n"
            "    hidden: i32;\n"
            "}\n"
            "\n"
            "proc secret_helper(): i32 {\n"
            "    return 42;\n"
            "}\n"
            "\n"
            "pub proc add_vec(a: Vec2, b: Vec2): Vec2 {\n"
            "    return .{ .x = a.x + b.x, .y = a.y + b.y };\n"
            "}\n"
        )

        main_code = (
            "import .helper;\n"
            "\n"
            "struct LocalPair { a: i32; b: i32; }\n"
            "proc make_pair(x: i32, y: i32): LocalPair {\n"
            "    return .{ .a = x, .b = y };\n"
            "}\n"
            "proc check_err(ok: bool): helper.CalcErr!i32 {\n"
            "    if !ok {\n"
            "        return .Overflow;\n"
            "    }\n"
            "    return 1;\n"
            "}\n"
            "proc main(): i32 {\n"
            "    let lp = make_pair(10, 20);\n"
            "    let a: helper.Vec2 = .{ .x = 1, .y = 2 };\n"
            "    let b: helper.Vec2 = .{ .x = 3, .y = 4 };\n"
            "    let v = helper.add_vec(a, b);\n"
            "    let p: *helper.Vec2 = &raw v;\n"
            '    let msg: str = "hi";\n'
            "    let sz = @size_of(helper.Vec2);\n"
            "    return lp.a + lp.b + v.x + p.*.y + @cast(i32, msg.len + sz);\n"
            "}\n"
        )

        with open(helper_path, "w") as f:
            f.write(helper_code)
        with open(main_path, "w") as f:
            f.write(main_code)

        lsp = LspClient(BIN, std_dir)
        version = 1

        def change_main(text: str):
            nonlocal version
            version += 1
            lsp.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": main_uri, "version": version},
                    "contentChanges": [{"text": text}],
                },
            )
            return lsp.wait_diag(main_uri)

        try:
            # === 1. LIFECYCLE & PROTOCOL ===
            rid = lsp.request("workspace/symbol", {"query": "Vec2"})
            resp = lsp.wait_response(rid)
            check(
                "lifecycle: pre-initialize error (-32002)",
                resp.get("error", {}).get("code") == -32002,
                resp,
            )

            rid = lsp.request("initialize", {})
            resp = lsp.wait_response(rid)
            caps = resp.get("result", {}).get("capabilities", {})
            check(
                "lifecycle: initialize capabilities",
                caps.get("hoverProvider") is True
                and caps.get("inlayHintProvider") is True,
                resp,
            )
            lsp.notify("initialized", {})

            rid = lsp.request("$/nonExistentMethod", {})
            resp = lsp.wait_response(rid)
            check(
                "protocol: unknown method (-32601)",
                resp.get("error", {}).get("code") == -32601,
                resp,
            )

            # === 2. OPEN FILES & CLEAN DIAGNOSTICS ===
            lsp.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": helper_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": helper_code,
                    }
                },
            )
            check("diag: helper.tnc clean", len(lsp.wait_diag(helper_uri)) == 0)

            lsp.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": main_uri,
                        "languageId": "tinoc",
                        "version": 1,
                        "text": main_code,
                    }
                },
            )
            diags = lsp.wait_diag(main_uri)
            check("diag: main.tnc imports .helper cleanly", len(diags) == 0, diags)

            # === 3. HOVER, DEFINITION, TYPE DEFINITION ===
            lp_ln, lp_col = find_pos(main_code, "let lp =", 4)
            mp_ln, mp_col = find_pos(main_code, "make_pair(10, 20)", 2)
            av_ln, av_col = find_pos(main_code, "helper.add_vec", 8)

            rid = lsp.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": lp_ln, "character": lp_col},
                },
            )
            hv = (
                (lsp.wait_response(rid).get("result") or {})
                .get("contents", {})
                .get("value", "")
            )
            check("hover: local variable `lp`", "LocalPair" in hv, hv)

            rid = lsp.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": av_ln, "character": av_col},
                },
            )
            hv = (
                (lsp.wait_response(rid).get("result") or {})
                .get("contents", {})
                .get("value", "")
            )
            check(
                "hover: cross-file proc `add_vec`", "add_vec" in hv and "Vec2" in hv, hv
            )

            rid = lsp.request(
                "textDocument/definition",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": av_ln, "character": av_col},
                },
            )
            res = lsp.wait_response(rid).get("result") or {}
            check(
                "definition: cross-file `helper.add_vec` -> helper.tnc:15",
                res.get("uri") == helper_uri
                and res.get("range", {}).get("start", {}).get("line") == 15,
                res,
            )

            rid = lsp.request(
                "textDocument/typeDefinition",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": lp_ln, "character": lp_col},
                },
            )
            tdef = lsp.wait_response(rid).get("result") or {}
            check(
                "typeDefinition: `lp` -> LocalPair (line 2)",
                tdef.get("range", {}).get("start", {}).get("line") == 2,
                tdef,
            )

            # === 4. SYMBOLS, HIGHLIGHTS, REFERENCES, RENAME ===
            rid = lsp.request(
                "textDocument/documentSymbol", {"textDocument": {"uri": main_uri}}
            )
            sym_names = {
                s["name"] for s in (lsp.wait_response(rid).get("result") or [])
            }
            check(
                "documentSymbol: main.tnc symbols",
                {"LocalPair", "make_pair", "check_err", "main"}.issubset(sym_names),
                sym_names,
            )

            rid = lsp.request(
                "textDocument/documentHighlight",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": lp_ln, "character": lp_col},
                },
            )
            hls = lsp.wait_response(rid).get("result") or []
            check(
                "documentHighlight: `lp` (1 write, 2 reads)",
                sorted(h["kind"] for h in hls) == [2, 2, 3],
                hls,
            )

            rid = lsp.request(
                "textDocument/references",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": av_ln, "character": av_col},
                    "context": {"includeDeclaration": True},
                },
            )
            refs = lsp.wait_response(rid).get("result") or []
            check(
                "references: cross-file `add_vec`",
                {helper_uri, main_uri}.issubset({r["uri"] for r in refs}),
                refs,
            )

            rid = lsp.request(
                "textDocument/prepareRename",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": mp_ln, "character": mp_col},
                },
            )
            check(
                "prepareRename: `make_pair`",
                (lsp.wait_response(rid).get("result") or {}).get("placeholder")
                == "make_pair",
            )

            rid = lsp.request(
                "textDocument/rename",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": av_ln, "character": av_col},
                    "newName": "sum_vec",
                },
            )
            changes = (lsp.wait_response(rid).get("result") or {}).get("changes", {})
            check(
                "rename: cross-file `add_vec` -> `sum_vec`",
                helper_uri in changes and main_uri in changes,
                changes,
            )

            rid = lsp.request(
                "textDocument/rename",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": mp_ln, "character": mp_col},
                    "newName": "proc",
                },
            )
            check(
                "rename: rejects keyword (-32602)",
                lsp.wait_response(rid).get("error", {}).get("code") == -32602,
            )

            # === 5. SIGNATURE HELP, INLAY HINTS, WORKSPACE SYMBOLS ===
            sig_ln, sig_col = find_pos(main_code, "make_pair(10, 20)", 14)
            rid = lsp.request(
                "textDocument/signatureHelp",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": sig_ln, "character": sig_col},
                },
            )
            check(
                "signatureHelp: activeParameter == 1",
                (lsp.wait_response(rid).get("result") or {}).get("activeParameter")
                == 1,
            )

            rid = lsp.request(
                "textDocument/inlayHint",
                {
                    "textDocument": {"uri": main_uri},
                    "range": {
                        "start": {"line": 0, "character": 0},
                        "end": {"line": 25, "character": 0},
                    },
                },
            )
            hints = [h["label"] for h in (lsp.wait_response(rid).get("result") or [])]
            check(
                "inlayHint: inferred type & param names",
                ": LocalPair" in hints and "x:" in hints and "y:" in hints,
                hints,
            )

            rid = lsp.request("workspace/symbol", {"query": "vec"})
            ws_syms = {s["name"] for s in (lsp.wait_response(rid).get("result") or [])}
            check(
                "workspace/symbol: query 'vec'",
                {"Vec2", "add_vec"}.issubset(ws_syms),
                ws_syms,
            )

            # === 6. COMPLETION (ALL TRIGGERS & STRICT FILTERING) ===
            # 6a. @builtin
            at_ln, at_col = find_pos(main_code, "@size_of", 3)
            rid = lsp.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": at_ln, "character": at_col},
                },
            )
            items = {
                i["label"]
                for i in (lsp.wait_response(rid).get("result") or {}).get("items", [])
            }
            check("completion: @si -> {'size_of'}", items == {"size_of"}, items)

            # 6b. Leading-dot enum variant (mid-edit)
            mid = main_code.replace("return .Overflow;", "return .;")
            _ = change_main(mid)
            ln, col = find_pos(mid, "return .;", 8)
            rid = lsp.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": ln, "character": col},
                },
            )
            items = {
                i["label"]
                for i in (lsp.wait_response(rid).get("result") or {}).get("items", [])
            }
            check(
                "completion: leading dot enum variants",
                {"Overflow", "BadInput"}.issubset(items),
                items,
            )

            # 6c. Struct value dot-completion (`v.` -> ONLY public fields x, y)
            mid = main_code.replace("v.x", "v.")
            _ = change_main(mid)
            ln, col = find_pos(mid, "v.", 2)
            rid = lsp.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": ln, "character": col},
                },
            )
            items = {
                i["label"]
                for i in (lsp.wait_response(rid).get("result") or {}).get("items", [])
            }
            check(
                "completion: `v.` strictly == {'x', 'y'} (no private/proc leak)",
                items == {"x", "y"},
                items,
            )

            # 6d. Pointer deref dot-completion (`p.*.` -> ONLY public fields x, y)
            mid = main_code.replace("p.*.y", "p.*.")
            _ = change_main(mid)
            ln, col = find_pos(mid, "p.*.", 4)
            rid = lsp.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": ln, "character": col},
                },
            )
            items = {
                i["label"]
                for i in (lsp.wait_response(rid).get("result") or {}).get("items", [])
            }
            check(
                "completion: `p.*.` strictly == {'x', 'y'}", items == {"x", "y"}, items
            )

            # 6e. String dot-completion (`msg.` -> {'len', 'ptr'})
            mid = main_code.replace("msg.len", "msg.")
            _ = change_main(mid)
            ln, col = find_pos(mid, "msg.", 4)
            rid = lsp.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": ln, "character": col},
                },
            )
            items = {
                i["label"]
                for i in (lsp.wait_response(rid).get("result") or {}).get("items", [])
            }
            check(
                "completion: `msg.` strictly == {'len', 'ptr'}",
                items == {"len", "ptr"},
                items,
            )

            # 6f. Module namespace dot-completion (`helper.` -> ONLY pub exports)
            mid = main_code.replace("helper.add_vec(a, b);", "helper.;")
            _ = change_main(mid)
            ln, col = find_pos(mid, "helper.;", 7)
            rid = lsp.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": ln, "character": col},
                },
            )
            items = {
                i["label"]
                for i in (lsp.wait_response(rid).get("result") or {}).get("items", [])
            }
            check(
                "completion: `helper.` strictly pub exports only",
                items == {"CalcErr", "Vec2", "add_vec"},
                items,
            )

            # 6g. `import .` relative module completion
            mid = main_code.replace("import .helper;", "import .")
            _ = change_main(mid)
            rid = lsp.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 0, "character": 8},
                },
            )
            items = {
                i["label"]
                for i in (lsp.wait_response(rid).get("result") or {}).get("items", [])
            }
            check(
                "completion: `import .` suggests 'helper' (not 'main')",
                "helper" in items and "main" not in items,
                items,
            )

            # 6h. `import std.` stdlib module completion
            mid = main_code.replace("import .helper;", "import std.")
            _ = change_main(mid)
            rid = lsp.request(
                "textDocument/completion",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": 0, "character": 11},
                },
            )
            items = {
                i["label"]
                for i in (lsp.wait_response(rid).get("result") or {}).get("items", [])
            }
            check(
                "completion: `import std.` suggests {'mem', 'io'}",
                items == {"mem", "io"},
                items,
            )

            # === 7. UNSAVED IMPORTED MODULE OVERLAY & CROSS-FILE ERRORS ===
            # Edit helper.tnc IN MEMORY ONLY (do NOT write to disk) to add `sub_vec`
            unsaved_helper = helper_code + (
                "\npub proc sub_vec(a: Vec2, b: Vec2): Vec2 {\n"
                "    return .{ .x = a.x - b.x, .y = a.y - b.y };\n"
                "}\n"
            )
            lsp.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": helper_uri, "version": 2},
                    "contentChanges": [{"text": unsaved_helper}],
                },
            )
            _ = lsp.wait_diag(helper_uri)

            diags = change_main(main_code.replace("helper.add_vec", "helper.sub_vec"))
            check(
                "overlay: main.tnc sees unsaved `helper.sub_vec`",
                len(diags) == 0,
                diags,
            )

            # Break helper.tnc in memory -> error must be attributed to helper.tnc, not main.tnc
            lsp.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": helper_uri, "version": 3},
                    "contentChanges": [
                        {"text": helper_code.replace("return 42;", "return bad_ident;")}
                    ],
                },
            )
            _ = lsp.wait_diag(helper_uri)
            main_diags = change_main(main_code)
            helper_diags = lsp.diagnostics.get(helper_uri, [])
            check(
                "diag: error in helper.tnc attributed to helper.tnc",
                len(main_diags) == 0 and len(helper_diags) == 1,
                {"main": main_diags, "helper": helper_diags},
            )

            # Restore clean helper.tnc
            lsp.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": helper_uri, "version": 4},
                    "contentChanges": [{"text": helper_code}],
                },
            )
            _ = lsp.wait_diag(helper_uri)

            # === 8. BATCHED didChange, FORMATTING (CRLF), CODE ACTION ===
            version += 1
            lsp.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": main_uri, "version": version},
                    "contentChanges": [{"text": "broken @@@"}, {"text": main_code}],
                },
            )
            check(
                "didChange: batched array applies last change",
                len(lsp.wait_diag(main_uri)) == 0,
            )

            ugly = "struct Pair{x:i32;y:i32;}\r\nproc main():i32{return 0;}\r\n"
            _ = change_main(ugly)
            rid = lsp.request(
                "textDocument/formatting",
                {"textDocument": {"uri": main_uri}, "options": {}},
            )
            fmt_edits = lsp.wait_response(rid).get("result") or []
            check(
                "formatting: CRLF document formats cleanly",
                len(fmt_edits) == 1 and "struct Pair" in fmt_edits[0]["newText"],
                fmt_edits,
            )

            bad_typo = main_code.replace("make_pair(10, 20)", "make_pai(10, 20)")
            diags = change_main(bad_typo)
            sema_errors = [
                d
                for d in diags
                if d.get("severity") == 1 and "[SEMA]" in d.get("message", "")
            ]
            non_hint_diags = [d for d in diags if d.get("severity") != 4]
            check(
                "diag: typo produces diagnostic",
                len(sema_errors) >= 1
                and len(sema_errors) == len(non_hint_diags)
                and any("make_pai" in d.get("message", "") for d in sema_errors),
                diags,
            )
            rid = lsp.request(
                "textDocument/codeAction",
                {
                    "textDocument": {"uri": main_uri},
                    "range": {
                        "start": {"line": lp_ln, "character": 0},
                        "end": {"line": lp_ln, "character": 40},
                    },
                },
            )
            actions = lsp.wait_response(rid).get("result") or []
            check(
                "codeAction: typo quickfix suggests `make_pair`",
                any("make_pair" in a.get("title", "") for a in actions),
                actions,
            )

            # === 9. LARGE FILE + UTF-8 STRESS ===
            large_code = (
                main_code + "// emoji 🚀 check\n" + ("// " + "a" * 96 + "\n") * 6000
            )
            diags = change_main(large_code)
            check("stress: >600KB + UTF-8 no OOM", len(diags) == 0, diags)

            # Restore clean code before crash tests
            _ = change_main(main_code)

            # === 10. CRASH RECOVERY & STATE REPLAY ===
            rid = lsp.request("$/tinoc/testSignalCrash", {})
            check(
                "recovery: SIGSEGV -> -32603",
                lsp.wait_response(rid).get("error", {}).get("code") == -32603,
            )

            rid = lsp.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": lp_ln, "character": lp_col},
                },
            )
            hv = (
                (lsp.wait_response(rid).get("result") or {})
                .get("contents", {})
                .get("value", "")
            )
            check("recovery: state replayed after SIGSEGV", "LocalPair" in hv, hv)

            rid = lsp.request("$/tinoc/testHardCrash", {})
            check(
                "recovery: hard crash -> -32603",
                lsp.wait_response(rid).get("error", {}).get("code") == -32603,
            )

            rid = lsp.request(
                "textDocument/hover",
                {
                    "textDocument": {"uri": main_uri},
                    "position": {"line": lp_ln, "character": lp_col},
                },
            )
            hv = (
                (lsp.wait_response(rid).get("result") or {})
                .get("contents", {})
                .get("value", "")
            )
            check("recovery: state replayed after hard crash", "LocalPair" in hv, hv)

            # === 11. SHUTDOWN & EXIT ===
            lsp.notify("textDocument/didClose", {"textDocument": {"uri": main_uri}})
            check("didClose: clears diagnostics", len(lsp.wait_diag(main_uri)) == 0)

            rid = lsp.request("shutdown")
            resp = lsp.wait_response(rid)
            check(
                "lifecycle: shutdown returns null",
                "result" in resp and resp["result"] is None,
                resp,
            )

            rid = lsp.request("workspace/symbol", {"query": "Vec2"})
            check(
                "lifecycle: post-shutdown error (-32600)",
                lsp.wait_response(rid).get("error", {}).get("code") == -32600,
            )

            lsp.notify("exit")
            rc = lsp.close()
            check("lifecycle: clean exit code == 0", rc == 0, rc)

        except Exception as e:
            stderr_out = ""
            try:
                lsp.proc.kill()
                stderr_out = lsp.proc.stderr.read().decode("utf-8", errors="replace")
            except Exception:
                pass
            print(f"[FATAL] {type(e).__name__}: {e}")
            if stderr_out:
                print("--- LSP stderr ---\n" + stderr_out)
            sys.exit(1)

    print(f"\nSummary: {passed} passed, {failed} failed")
    sys.exit(0 if failed == 0 else 1)


if __name__ == "__main__":
    main()
