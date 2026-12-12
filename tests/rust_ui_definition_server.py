"""由正常 LSP 启动入口加载：同时返回 Location 和 LocationLink。"""
import json
from pathlib import Path
import sys


def location(line, start, end):
    return {"start": {"line": line, "character": start},
            "end": {"line": line, "character": end}}


requests = sys.stdin.buffer
responses = sys.stdout.buffer
while headers := requests.readline():
    length = int(headers.split(b":", 1)[1])
    while requests.readline().strip():
        pass
    message = json.loads(requests.read(length))
    method = message.get("method")
    if method == "exit":
        break
    if "id" not in message:
        continue
    result = None
    if method == "initialize":
        result = {"capabilities": {"textDocumentSync": 1, "definitionProvider": True,
                                   "implementationProvider": True}}
    elif method == "textDocument/implementation":
        result = {"uri": Path(sys.argv[1]).as_uri(), "range": location(1, 3, 8)}
    elif method == "textDocument/definition":
        result = [
            {"uri": Path(sys.argv[1]).as_uri(), "range": location(1, 3, 8)},
            {"targetUri": Path(sys.argv[2]).as_uri(), "targetRange": location(1, 0, 16),
             "targetSelectionRange": location(1, 6, 16)},
        ]
    body = json.dumps({"jsonrpc": "2.0", "id": message["id"], "result": result}).encode("utf-8")
    responses.write(f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body)
    responses.flush()
