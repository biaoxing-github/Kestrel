"""LSP进程夹具：记录实际展开的数据目录，通过正常shutdown/exit协议退出。"""
import json
import os
import sys

while True:
    length = None
    while True:
        line = sys.stdin.buffer.readline()
        if not line:
            raise SystemExit
        if line == b"\r\n":
            break
        if line.lower().startswith(b"content-length:"):
            length = int(line.split(b":", 1)[1])
    message = json.loads(sys.stdin.buffer.read(length))
    method = message.get("method")
    if method == "exit":
        break
    if method == "initialize":
        with open(sys.argv[2], "w", encoding="utf-8") as marker:
            json.dump({"pid": os.getpid(), "dataDir": sys.argv[1],
                       "rootUri": message["params"]["rootUri"]}, marker)
    if "id" in message:
        body = json.dumps({"jsonrpc": "2.0", "id": message["id"],
                           "result": {"capabilities": {"textDocumentSync": 1}} if method == "initialize" else None}).encode("utf-8")
        sys.stdout.buffer.write(f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body)
        sys.stdout.buffer.flush()
