python3 - << 'EOF' | ./out/tinoc lsp
import json, sys

def send(obj):
    body = json.dumps(obj).encode()
    sys.stdout.buffer.write(f"Content-Length: {len(body)}\r\n\r\n".encode() + body)

code = """enum MathErr : error { DivByZero }
struct Pair { x: i32; y: i32; }
proc safe_div(a: i32, b: i32): MathErr!i32 {
    if b == 0 { return .DivByZero; }
    return a / b;
}
proc main(): i32 {
    let v1: i32 = safe_div(10, 2) catch -1;
    let v2: i32 = safe_div(20, 4) catch -1;
    return v1 + v2;
}
"""

send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
send({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
    "textDocument": {"uri": "file:///tmp/demo3.tnc", "languageId": "tinoc", "version": 1, "text": code}
}})
# 1. Document outline
send({"jsonrpc": "2.0", "id": 2, "method": "textDocument/documentSymbol", "params": {
    "textDocument": {"uri": "file:///tmp/demo3.tnc"}
}})
# 2. Find all references to `safe_div` (def + 2 calls)
send({"jsonrpc": "2.0", "id": 3, "method": "textDocument/references", "params": {
    "textDocument": {"uri": "file:///tmp/demo3.tnc"},
    "position": {"line": 7, "character": 20},
    "context": {"includeDeclaration": True}
}})
# 3. Completion on `sa` (should suggest `safe_div`)
send({"jsonrpc": "2.0", "id": 4, "method": "textDocument/completion", "params": {
    "textDocument": {"uri": "file:///tmp/demo3.tnc"},
    "position": {"line": 7, "character": 20}
}})
# 4. Builtin completion after `@`
send({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
    "textDocument": {"uri": "file:///tmp/demo3.tnc", "version": 2},
    "contentChanges": [{"text": code + "@err"}]
}})
send({"jsonrpc": "2.0", "id": 5, "method": "textDocument/completion", "params": {
    "textDocument": {"uri": "file:///tmp/demo3.tnc"},
    "position": {"line": 11, "character": 4}
}})
send({"jsonrpc": "2.0", "id": 6, "method": "shutdown"})
send({"jsonrpc": "2.0", "method": "exit"})
EOF
