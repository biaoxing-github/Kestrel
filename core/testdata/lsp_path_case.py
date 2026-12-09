"""诊断路径夹具：真实 stdio，服务端故意返回小写盘符，不模拟产品内部状态。"""
import json
import sys
from pathlib import Path


def send(value):
    body = json.dumps(value).encode()
    newline = bytes([13, 10])
    sys.stdout.buffer.write(b'Content-Length: ' + str(len(body)).encode() + newline * 2 + body)
    sys.stdout.buffer.flush()


def diagnostic(uri, version=None):
    # 只改盘符，不改目录名；即使原文件系统区分大小写也不改变目标文件。
    uri = uri[:8] + uri[8].lower() + uri[9:]
    send({'jsonrpc': '2.0', 'method': 'textDocument/publishDiagnostics', 'params': {
        'uri': uri, 'version': version, 'diagnostics': [{'message': 'path case', 'severity': 1,
        'range': {'start': {'line': 0, 'character': 0}, 'end': {'line': 0, 'character': 7}}}]}})


while True:
    headers = {}
    while (line := sys.stdin.buffer.readline()) not in (bytes([13, 10]), b''):
        key, value = line.decode().split(':', 1)
        headers[key.lower()] = value.strip()
    if not line:
        break
    message = json.loads(sys.stdin.buffer.read(int(headers['content-length'])))
    method = message.get('method')
    if method == 'initialize':
        send({'jsonrpc': '2.0', 'id': message['id'], 'result': {'capabilities': {'textDocumentSync': 1}}})
    elif method == 'initialized':
        diagnostic((Path.cwd() / 'case-cache.go').as_uri())
    elif method == 'textDocument/didOpen' and message['params']['textDocument']['uri'].endswith('/case-driver.go'):
        document = message['params']['textDocument']
        diagnostic(document['uri'], document['version'])
    elif method == 'shutdown':
        send({'jsonrpc': '2.0', 'id': message['id'], 'result': None})
    elif method == 'exit':
        break
