"""Writes the fuzz_lsp seed corpus (tests/fuzz/lsp). Run once; the files are committed."""
import json, os, sys

out = sys.argv[1]
os.makedirs(out, exist_ok=True)

def put(name, data):
    with open(os.path.join(out, name), 'wb') as f:
        f.write(data)

# Decoded mode (odd first byte): open main + util, then each opcode with small arguments.
open_both = bytes([0, 0, 0, 0, 1, 0])
for op in range(32):
    args = bytes([op % 3, 3, 9, 3, 20, 1, 4, 2, 5, 6, 7, 1, 0, 2, 3, 4])
    put(f'op-{op:02d}', bytes([1]) + open_both + bytes([op]) + args)
# Edit then query sequences.
put('edit-rename', bytes([1]) + open_both + bytes([1, 0, 4, 1, 4, 1, 4, 2, 4, 5, 12, 0, 2, 20, 1, 0, 9, 0, 2, 20, 1]))
put('edit-tokens-delta', bytes([1]) + open_both + bytes([13, 0, 2, 0, 3, b'x'[0], b'y'[0], b'z'[0], 14, 0, 1, 1]))
put('hierarchy', bytes([1]) + open_both + bytes([18, 0, 2, 4, 19, 0, 1, 1, 4, 0, 2, 4, 2, 2, 4, 2, 6, 1, 0, 20, 0, 0, 1, 0, 2, 4, 2, 2, 4, 2, 6]))
put('cancel-close', bytes([1]) + open_both + bytes([7, 0, 3, 4, 27, 1, 3, 0, 5, 0, 3, 4, 31]))
put('folders-watch', bytes([1]) + open_both + bytes([30, 1, 21, 3, b'u'[0], b't'[0], b'i'[0], 30, 0, 28, 1, 1, 4, 1, 21, 0]))

# Raw mode (even first byte): framed bytes after the harness's initialize.
def frame(message):
    body = json.dumps(message).encode()
    return b'Content-Length: %d\r\n\r\n' % len(body) + body

uri = 'file:///nowhere/fuzz.cx'
stream = frame({'jsonrpc': '2.0', 'method': 'textDocument/didOpen', 'params': {'textDocument': {
    'uri': uri, 'languageId': 'crux', 'version': 1, 'text': 'module fuzz;\nfn f(): i32 { return 1; }\n'}}})
stream += frame({'jsonrpc': '2.0', 'id': 90, 'method': 'textDocument/hover',
                 'params': {'textDocument': {'uri': uri}, 'position': {'line': 1, 'character': 3}}})
stream += frame({'jsonrpc': '2.0', 'id': 91, 'method': 'textDocument/rename',
                 'params': {'textDocument': {'uri': uri}, 'position': {'line': 1, 'character': 3}, 'newName': 'g'}})
stream += frame({'jsonrpc': '2.0', 'id': 92, 'method': 'callHierarchy/incomingCalls',
                 'params': {'item': {'name': 'f', 'kind': 12, 'uri': uri, 'data': {'x': [1, 2]},
                                     'range': {'start': {'line': 1, 'character': 0}, 'end': {'line': 1, 'character': 9}},
                                     'selectionRange': {'start': {'line': 1, 'character': 3}, 'end': {'line': 1, 'character': 4}}}}})
put('raw-session', bytes([0]) + stream)
put('raw-bad-json', bytes([0]) + b'Content-Length: 5\r\n\r\n{"a":')
put('raw-bad-header', bytes([0]) + b'Content-Length: x\r\n\r\n{}')
put('raw-duplicate-length', bytes([0]) + b'Content-Length: 2\r\nContent-Length: 2\r\n\r\n{}')
put('raw-wrong-types', bytes([0]) + frame({'jsonrpc': '2.0', 'id': [1], 'method': 7}) +
    frame({'jsonrpc': '2.0', 'id': 5, 'method': 'textDocument/references', 'params': {'textDocument': 3}}) +
    frame({'jsonrpc': '2.0', 'id': 6, 'method': 'workspace/symbol', 'params': {'query': 'x' * 300}}))
