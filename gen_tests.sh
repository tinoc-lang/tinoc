python3 - << 'EOF' | ./out/tinoc lsp
import json, sys

def send(obj):
    body = json.dumps(obj).encode()
    sys.stdout.buffer.write(f"Content-Length: {len(body)}\r\n\r\n".encode() + body)

send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
send({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
    "textDocument": {"uri": "file:///tmp/demo.tnc", "languageId": "tinoc", "version": 1,
                     "text": "proc main(): i32 { return unknown_var; }\n"}
}})
send({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
    "textDocument": {"uri": "file:///tmp/demo.tnc", "version": 2},
    "contentChanges": [{"text": "proc main():i32{return 0;}\n"}]
}})
send({"jsonrpc": "2.0", "id": 2, "method": "textDocument/formatting", "params": {
    "textDocument": {"uri": "file:///tmp/demo.tnc"}
}})
send({"jsonrpc": "2.0", "id": 3, "method": "shutdown"})
send({"jsonrpc": "2.0", "method": "exit"})
EOF
