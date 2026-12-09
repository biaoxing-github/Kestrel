"""安装专项的独立stdio服务：只有实际启动且收到didOpen才发布诊断。"""
import json
import sys


def send(value):
    body = json.dumps(value).encode()
    sys.stdout.buffer.write(b'Content-Length: ' + str(len(body)).encode() + b'\r\n\r\n' + body)
    sys.stdout.buffer.flush()


while True:
    headers = {}
    while (line := sys.stdin.buffer.readline()) not in (b'\r\n', b''):
        key, value = line.decode().split(':', 1)
        headers[key.lower()] = value.strip()
    if not line:
        break
    message = json.loads(sys.stdin.buffer.read(int(headers['content-length'])))
    method = message.get('method')
    if method == 'initialize':
        send({'jsonrpc': '2.0', 'id': message['id'], 'result': {'capabilities': {'textDocumentSync': 1}}})
    elif method == 'textDocument/didOpen':
        document = message['params']['textDocument']
        send({'jsonrpc': '2.0', 'method': 'textDocument/publishDiagnostics', 'params': {
            'uri': document['uri'], 'version': document['version'], 'diagnostics': [{
                'message': 'installed fixture received didOpen', 'severity': 1,
                'range': {'start': {'line': 0, 'character': 0}, 'end': {'line': 0, 'character': 1}}}]}})
    elif method == 'shutdown':
        send({'jsonrpc': '2.0', 'id': message['id'], 'result': None})
    elif method == 'exit':
        break
