"""Exercise the PC CSV upload with disposable storage and the served executable."""
import hashlib
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
from http.client import HTTPConnection
from pathlib import Path

from sql_admin import admin
from sql_status import instance, request

API = '/api/v1/sql/transfer/'
OPTIONS = dict(header=True, encoding='utf8', delimiter='auto', nullTokens=['', 'NULL'])


class Client:
    def __init__(self, port):
        self.port = port
        self.key = ''
        self.cookie = ''
        self.http = HTTPConnection('127.0.0.1', port, timeout=5)

    def call(self, op, data=None, offset=0, expect=None, **extra):
        headers = {'Origin': f'http://127.0.0.1:{self.port}', 'X-FujiNet-SQL': '1',
                   'X-FujiNet-Upload': self.key, 'Content-Type': 'application/json', 'Cookie': self.cookie}
        if op == 'chunk':
            headers.update({'Content-Type': 'application/octet-stream', 'X-FujiNet-Offset': str(offset)})
        elif op != 'status':
            data = json.dumps(data or {})
        headers.update(extra)
        self.http.request('GET' if op == 'status' else 'POST', API+op, data, headers)
        reply = self.http.getresponse()
        body = reply.read()
        if op == 'begin' and reply.status == 503 and not expect and json.loads(body).get('admitted') is False:
            return json.loads(body)
        assert reply.status == (expect or (200 if op == 'status' else 202)), (op, reply.status, body[:128])
        assert reply.getheader('Cache-Control') == 'no-store'
        assert not reply.getheader('Access-Control-Allow-Origin')
        if expect:
            self.http.close()
        return json.loads(body)

    def wait(self, phase):
        for _ in range(5000):
            status = self.call('status')
            if status['phase'] == phase:
                return status
            assert status['phase'] not in ('cancelled', 'failed'), status
            time.sleep(.01)
        raise AssertionError(status)

    def begin(self, size):
        admin(self.port, self.cookie)
        for _ in range(8):
            response = self.call('begin', dict(size=size, name='<csv>'))
            if 'id' in response:
                self.key = response['id']
                break
            assert response == {'admitted':False, 'reason':'busy'}
            time.sleep(.1)
        else:
            raise AssertionError('monitor stayed busy')
        assert len(self.key) == 32

    def upload(self, blob):
        self.begin(len(blob))
        self.wait('receiving')
        for offset in range(0, len(blob), 4096):
            part = blob[offset:offset+4096]
            self.call('chunk', part, offset)
            assert self.wait('receiving')['received'] == offset+len(part)
        self.call('finalize')
        self.wait('ready')

    def preview(self, **options):
        self.call('preview', dict(OPTIONS, **options))
        return self.wait('result')['result']

    def cancel(self):
        self.call('cancel')
        self.wait('cancelled')


def run(port, root):
    client = Client(port)
    assert admin(port)['csvPreview']
    with socket.create_connection(('127.0.0.1', port), timeout=3) as sock:
        sock.sendall(f'POST {API}chunk HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4097\r\n\r\n'.encode())
        assert b' 413 ' in sock.recv(512)
    for header, code in [('Content-Length: 3\r\nContent-Length: 3',400),
                         ('Transfer-Encoding: chunked',415), ('Content-Encoding: gzip',415),
                         ('Content-Length: 1234\r\nX-Test: '+'a'*4096,431)]:
        with socket.create_connection(('127.0.0.1',port),timeout=3) as sock:
            sock.sendall(f'POST {API}chunk HTTP/1.1\r\nHost: localhost\r\n{header}\r\n\r\n'.encode())
            assert f' {code} '.encode() in sock.recv(512)
    client.call('begin', dict(name='a', size=268435457), expect=413)
    client.call('begin', dict(name='a', size=0), expect=400)
    client.call('begin', expect=403, Origin='http://other')
    client.call('begin', expect=415, **{'Content-Type':'text/plain'})
    client.call('begin', expect=403, **{'X-FujiNet-SQL':''})
    client.call('begin', expect=403, Host='other')
    client.call('status', expect=404)
    client.begin(4097)
    client.wait('receiving')
    client.call('begin', dict(size=100, name='another'), expect=409)
    with socket.create_connection(('127.0.0.1',port),timeout=3) as sock:
        sock.sendall((f'POST {API}chunk HTTP/1.1\r\nHost: localhost\r\nOrigin: http://localhost\r\n'
                      'Content-Type: application/octet-stream\r\nX-FujiNet-SQL: 1\r\n'
                      f'X-FujiNet-Upload: {client.key}\r\nX-FujiNet-Offset: 0\r\n'
                      'Content-Length: 4096\r\n\r\npartial').encode())
    assert client.wait('receiving')['received'] == 0
    client.call('chunk', b'z', 4096, expect=409)
    client.call('chunk', b'z', '18446744073709551616', expect=400)
    client.call('chunk', b'z', 1, expect=409)
    client.call('chunk', b'z', expect=409)
    client.call('finalize', expect=409)
    for _ in range(2):
        client.call('chunk', b'x'*4096)
        assert client.wait('receiving')['received'] == 4096
    client.call('chunk', b'y'*4096)
    assert client.wait('failed')['reason'] == 'changed-replay'
    blob = b'\xef\xbb\xbfID;ID;\r\n001;NULL;"NULL"\r\n2;;""'
    client.upload(blob)
    client.call('chunk', blob, expect=409)
    result = client.preview()
    assert result['sha256'] == hashlib.sha256(blob).hexdigest()
    assert [c['original'] for c in result['columns']] == ['ID','ID','']
    assert result['rows'][0][1]['null'] and not result['rows'][0][2]['null']
    assert result['rows'][1][1]['null'] and result['rows'][1][2]['quoted']
    assert client.preview(header=False)['sampled'] == 3
    client.cancel()
    for blob, error in [(b'a,b\n'+b'1,2\n'*101+b'3', 'inconsistent width'),
                        (b'x\n"bad','quotation'), (b'a\n'+b'x'*4097,'field size')]:
        client.upload(blob)
        result = client.preview(delimiter=',')
        assert result['error'] == error, result
        client.cancel()
    for prefix in [b'x'*4094+b'\n', b'x'*4093+b'\r\n']:
        blob = prefix+'名\r\n'.encode()
        client.upload(blob)
        result = client.preview(delimiter=',')
        assert result['rows'][0][0]['text'] == '名'
        client.cancel()
    client.upload(b'a,b\r\n')
    assert client.preview()['records'] == 0
    client.cancel()
    client.upload(b'a:b\n1:\x80')
    assert client.preview(delimiter=':')['error'] == 'encoding'
    assert client.preview(delimiter=':', encoding='cp1252')['rows'][0][1]['text'] == '€'
    client.cancel()
    assert not list((root/'.csv-preview').iterdir())
    if '--large' in sys.argv:
        blob = (b'a,b,'+b'x'*1018+b'\r\n')*16384
        started = time.monotonic()
        client.upload(blob)
        uploaded = time.monotonic()
        result = client.preview(header=False)
        assert result['records'] == 16384 and result['sampled'] == 100
        assert result['sha256'] == hashlib.sha256(blob).hexdigest()
        print('16 MiB upload and seal', uploaded-started, 'preview', time.monotonic()-uploaded, flush=True)
        client.cancel()
    if '--browser' in sys.argv:
        subprocess.run(['node',Path(__file__).with_suffix('.cjs'),str(port)],check=True)
    client.begin(32)
    client.wait('receiving')
    password = os.urandom(12).hex()
    request(port, '/password', 'POST', form={'current':'','new':password,'confirm':password})
    client.call('status', expect=401)
    client.cookie = request(port, '/login', 'POST', form={'password':password,'next':'/'},status=303)[1]
    client.call('status', expect=404)
    admin(port, client.cookie)
    client.upload(b'a,b\nx,y')
    assert client.preview()['records'] == 1
    if '--browser' in sys.argv:
        client.cancel()
        subprocess.run(['node',Path(__file__).with_suffix('.cjs'),str(port)],check=True,
                       input=client.cookie.encode(),env=dict(os.environ,CSV_SESSION='1',CSV_LARGE=''))
    request(port, '/logout', 'POST', client.cookie, status=303)
    client.call('status', expect=401)
    client.http.close()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        root = folder/'private'
        root.mkdir(mode=0o700)
        with instance(Path(sys.argv[1]).resolve(), folder, CONSOLE_ROOT=root, QUERY_MANAGED=1) as port:
            run(port, root)
    print('CSV transfer checks passed')
