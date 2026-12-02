python3 - << 'EOF' | ./out/tinoc lsp
import json, sys

def send(obj):
    body = json.dumps(obj).encode()
    sys.stdout.buffer.write(f"Content-Length: {len(body)}\r\n\r\n".encode() + body)

code = """enum MathErr : error { DivByZero }
proc safe_div(a: i32, b: i32): MathErr!i32 {
    if b == 0 { return .DivByZero; }
    return a / b;
}
proc main(): i32 {
    let x: i32 = safe_div(10, 2) catch -1;
    return x;
}
"""

send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
send({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
    "textDocument": {"uri": "file:///tmp/demo2.tnc", "languageId": "tinoc", "version": 1, "text": code}
}})
# Hover on `safe_div` call (line 6, col 18)
send({"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover", "params": {
    "textDocument": {"uri": "file:///tmp/demo2.tnc"},
    "position": {"line": 6, "character": 18}
}})
# Go-to-definition on `safe_div` call (should jump to line 1, col 5)
send({"jsonrpc": "2.0", "id": 3, "method": "textDocument/definition", "params": {
    "textDocument": {"uri": "file:///tmp/demo2.tnc"},
    "position": {"line": 6, "character": 18}
}})
# Break syntax mid-edit and verify hover still works via stale-index cache
send({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
    "textDocument": {"uri": "file:///tmp/demo2.tnc", "version": 2},
    "contentChanges": [{"text": code + "proc broken("}]
}})
send({"jsonrpc": "2.0", "id": 4, "method": "textDocument/hover", "params": {
    "textDocument": {"uri": "file:///tmp/demo2.tnc"},
    "position": {"line": 7, "character": 11}
}})
send({"jsonrpc": "2.0", "id": 5, "method": "shutdown"})
send({"jsonrpc": "2.0", "method": "exit"})
EOF
