rm -f out/tinoc; and ./build.sh; and ./test.sh

python3 - < < EOF | ./out/tinoc lsp
import json, sys

def send(obj):
body = json.dumps(obj).encode()
sys.stdout.buffer.write(f"Content-Length: {len(body)}\r\n\r\n".encode() + body)

code = """struct Pair { x: i32; y: i32; }
proc make_pair(a: i32, b: i32): Pair {
    return Pair{ x = a, y = b };
}
proc main(): i32 {
    let p = make_pair(10, 20);
    return p.x + p.y;
}
"""

uri = "file:///tmp/tier1.tnc"
send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
send({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
    "textDocument": {"uri": uri, "languageId": "tinoc", "version": 1, "text": code}
}})
# 1. typeDefinition on `p` (line 5, col 8) -> jumps to `struct Pair` (line 0, col 7)
send({"jsonrpc": "2.0", "id": 2, "method": "textDocument/typeDefinition", "params": {
    "textDocument": {"uri": uri}, "position": {"line": 5, "character": 8}
}})
# 2. documentHighlight on `p` -> 3 occurrences (1 Write, 2 Read)
send({"jsonrpc": "2.0", "id": 3, "method": "textDocument/documentHighlight", "params": {
    "textDocument": {"uri": uri}, "position": {"line": 5, "character": 8}
}})
# 3. prepareRename + rename on `make_pair` -> `build_pair`
send({"jsonrpc": "2.0", "id": 4, "method": "textDocument/prepareRename", "params": {
    "textDocument": {"uri": uri}, "position": {"line": 5, "character": 15}
}})
send({"jsonrpc": "2.0", "id": 5, "method": "textDocument/rename", "params": {
    "textDocument": {"uri": uri}, "position": {"line": 5, "character": 15}, "newName": "build_pair"
}})
# 4. signatureHelp inside `make_pair(10, 20)` at arg 2 (line 5, col 26)
send({"jsonrpc": "2.0", "id": 6, "method": "textDocument/signatureHelp", "params": {
    "textDocument": {"uri": uri}, "position": {"line": 5, "character": 26}
}})
# 5. inlayHint across file (`: Pair` on `let p`, plus `a:` / `b:` on `make_pair(10, 20)`)
send({"jsonrpc": "2.0", "id": 7, "method": "textDocument/inlayHint", "params": {
    "textDocument": {"uri": uri},
    "range": {"start": {"line": 0, "character": 0}, "end": {"line": 8, "character": 0}}
}})
# 6. workspace/symbol query "pair" -> Pair & make_pair
send({"jsonrpc": "2.0", "id": 8, "method": "workspace/symbol", "params": {"query": "pair"}})
# 7. codeAction quickfix on a typo (`make_pai` -> "did you mean 'make_pair'?")
bad_code = code.replace("make_pair(10, 20)", "make_pai(10, 20)")
send({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
    "textDocument": {"uri": uri, "version": 2},
    "contentChanges": [{"text": bad_code}]
}})
send({"jsonrpc": "2.0", "id": 9, "method": "textDocument/codeAction", "params": {
    "textDocument": {"uri": uri},
    "range": {"start": {"line": 5, "character": 0}, "end": {"line": 5, "character": 30}}
}})
send({"jsonrpc": "2.0", "id": 10, "method": "shutdown"})
send({"jsonrpc": "2.0", "method": "exit"})
EOF
