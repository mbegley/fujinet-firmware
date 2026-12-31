"""Run with the matching ON and OFF Atari dist directories. Never use a live config."""
from contextlib import contextmanager
from http.client import HTTPConnection
from pathlib import Path
from urllib.parse import urlencode
import hashlib
import json
import os
import secrets
import shutil
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time

SQL = '/api/v1/sql'


def request(port, path=SQL, method='GET', cookie='', form=None, status=200, accept='application/json'):
    conn = HTTPConnection('127.0.0.1', port, timeout=3)
    headers = {'Accept': accept, 'Content-Type': 'application/x-www-form-urlencoded'}
    if cookie:
        headers['Cookie'] = cookie
    try:
        conn.request(method, path, urlencode(form) if form else None, headers)
        response = conn.getresponse()
        body = response.read()
        assert response.status in (status if isinstance(status, tuple) else (status,)), (path, response.status)
        if path.startswith(SQL) and response.status != 401:
            assert not response.getheader('Access-Control-Allow-Origin')
            assert response.getheader('Cache-Control') == 'no-store'
            assert len(body) < (70000 if path.startswith(SQL+'/schema/') else 4096)
        return body, response.getheader('Set-Cookie', '').split(';')[0]
    finally:
        conn.close()


def view(port, cookie=''):
    for _ in range(100):
        body, _ = request(port, cookie=cookie, status=(200, 202, 503))
        data = json.loads(body)
        if data['state'] != 'busy':
            return data
        time.sleep(.02)
    raise AssertionError('worker remained busy')


@contextmanager
def instance(dist, config_dir=None, **options):
    with tempfile.TemporaryDirectory() as tmp, socket.socket() as sock, socket.socket(type=socket.SOCK_DGRAM) as hub:
        cwd = Path(tmp)
        (cwd/'SD').mkdir()
        shutil.copytree(dist/'data', cwd/'data', ignore=shutil.ignore_patterns('fnpassword'))
        hub.bind(('127.0.0.1', 0))
        config = (config_dir or cwd)/'test.ini'
        config.write_text('[General]\nconfigenabled=0\n[BOIP]\nenabled=1\nhost=127.0.0.1\n'
                          f'port={hub.getsockname()[1]}\n')
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
        sock.close()
        env = {k: v for k, v in os.environ.items() if not k.startswith('FUJINET_')}
        env.update({'FUJINET_' + k: str(v) for k, v in options.items()})
        executable = dist/'fujinet'
        args = [executable, '-c', config, '-s', cwd/'SD', '-u', f'http://127.0.0.1:{port}']
        proc = subprocess.Popen(args, cwd=cwd, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            for _ in range(100):
                assert proc.poll() is None
                try:
                    request(port, '/test')
                    break
                except ConnectionRefusedError:
                    time.sleep(.05)
            else:
                raise AssertionError('no HTTP listener')
            print('pid', proc.pid, 'cwd', cwd, 'port', port, 'sha256', hashlib.sha256(executable.read_bytes()).hexdigest(), flush=True)
            yield port
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()


def authenticate(port):
    first, second = secrets.token_hex(10), secrets.token_hex(10)
    def change(old, new, cookie=''):
        request(port, '/password', 'POST', cookie, {'current': old, 'new': new, 'confirm': new})
    def login(password):
        return request(port, '/login', 'POST', form={'password': password, 'next': '/'}, status=303)[1]
    change('', first)
    request(port, '/', status=303, accept='text/html')
    request(port, '/sql-admin', status=303, accept='text/html')
    request(port, SQL+'/catalog', 'POST', status=401)
    request(port, SQL+'/schema', 'POST', status=401)
    for path in (SQL, SQL+'/', '/sql-admin', '/file?sql-admin.html', '/sql-schema?db=orchard',
                 '/file?sql-schema.html', SQL+'/schema/12345678', '/api/v1/sql/catalog', '/index.html', '/file?index.html'):
        request(port, path, status=401)
    request(port, cookie='fnsession=invalid', status=401)
    token = login(first)
    assert token and view(port, token)['state'] == 'running'
    assert b'SQL Databases' in request(port, '/', cookie=token)[0]
    change(first, second, token)
    request(port, cookie=token, status=401)
    request(port, '/sql-admin', cookie=token, status=401)
    request(port, '/sql-schema', cookie=token, status=401)
    request(port, SQL+'/schema', 'POST', cookie=token, status=401)
    request(port, SQL+'/catalog', 'POST', cookie=token, status=401)
    token = login(second)
    request(port, '/logout', 'POST', token, status=303)
    request(port, cookie=token, status=401)
    request(port, '/password', 'POST', login(second), {'action': 'clear', 'current': second})
    assert view(port)['state'] == 'running'


def create(path):
    with sqlite3.connect(path) as db:
        db.executescript("PRAGMA application_id=0x46554a49; CREATE TABLE hidden(secret); INSERT INTO hidden VALUES ('private-value');")
    db.close()


def fingerprints(root):
    return {p.name: (p.stat().st_mtime_ns, hashlib.sha256(p.read_bytes()).digest()) for p in root.iterdir() if p.is_file()}


def check(on, off, folder):
    with instance(off, QUERY_MANAGED=1, CONSOLE_ROOT=folder) as port:
        assert view(port) == {'compiled': False, 'state': 'disabled'}
    with instance(on) as port:
        assert view(port) == {'compiled': True, 'state': 'unconfigured'}
    with instance(on, QUERY_MANAGED=1) as port:
        assert view(port)['catalog'] == 'missing'
    with instance(on, QUERY_MANAGED=1, CONSOLE_ROOT=folder/'absent') as port:
        assert view(port)['catalog'] == 'invalid'
    with instance(on, QUERY_MANAGED=1, QUERY_MAX_COLUMNS=33) as port:
        data = view(port)
        assert not data['query'] and data['invalidLimits']
    root = folder/'private'
    root.mkdir(mode=0o700)
    with instance(on, QUERY_MANAGED=1, CONSOLE_ROOT=root) as port:
        empty = view(port)
        assert empty['catalog'] == 'ready' and empty['databases'] == []
    books = folder/'books-demo.db'
    create(books)
    for name in ['alpha', 'beta', 'demo', 'archive', 'UPPER', 'unsafe', 'case', 'CASE', 'bad<script>']:
        create(root/f'fuji-{name}.db')
    os.link(root/'fuji-unsafe.db', root/'fuji-twin.db')
    (root/'fuji-link.db').symlink_to(books)
    (root/'fuji-wrong.db').write_text('invalid')
    (root/'fuji-system.db').write_bytes(b'')
    wal = root/'fuji-wal.db'
    create(wal)
    with sqlite3.connect(wal) as db:
        assert db.execute('PRAGMA journal_mode=WAL').fetchone() == ('wal',)
    db.close()
    before = fingerprints(root)
    with instance(on, CONSOLE_ROOT=root, QUERY_CATALOG=1, QUERY_MANAGED_WRITES=1, CONSOLE_DB=books,
                  DEMO_DB=books, QUERY_ARCHIVE_DB=books, QUERY_WRITES='disposable', QUERY_MAX_ROWS=99,
                  QUERY_MAX_COLUMNS=7, QUERY_IDLE_MINUTES=3, QUERY_UPLOAD_MINUTES=8) as port:
        assert b'SQL Databases' in request(port, '/')[0]
        request(port, '/api/v1/status')
        for method in ['POST', 'PUT', 'DELETE', 'PATCH']:
            request(port, method=method, status=405)
        request(port, SQL+'?x=1', status=400)
        request(port, form={'x': 'a'*5000}, status=400)
        data = view(port)
        assert data['maxRows'] == 99 and data['maxColumns'] == 7
        assert data['idleMinutes'] == data['uploadMinutes'] == 3
        assert data['catalogAdmin'] and data['managedWrites'] and not data['consoleWrites']
        assert {d['name']: d['access'] for d in data['databases']} == {
            'demo':'fixed-read', 'books':'confirmed-write', 'archive':'unavailable',
            'alpha':'confirmed-write', 'beta':'confirmed-write'}
        assert all(x not in json.dumps(data) for x in (str(folder), 'private-value', 'script', 'hidden'))
        authenticate(port)

    assert fingerprints(root) == before
    with instance(on, CONSOLE_DB=books, CONSOLE_WRITES='disposable', CONSOLE_ROOT=root) as port:
        data = view(port)
        assert data['consoleWrites'] and data['consoleCatalog'] and not data['managed']
        assert {d['name']: d['access'] for d in data['databases']} == {
            'books': 'read-only', 'alpha': 'console-only', 'beta': 'console-only'}
    for i in range(17):
        create(root/f'fuji-extra{i}.db')
    with instance(on, QUERY_MANAGED=1, CONSOLE_ROOT=root) as port:
        data = view(port)
        assert data['catalog'] == 'incomplete' and not data['databases']
    crowded = folder/'crowded'
    crowded.mkdir(mode=0o700)
    for i in range(129):
        (crowded/str(i)).touch()
    with instance(on, QUERY_MANAGED=1, CONSOLE_ROOT=crowded) as port:
        assert view(port)['catalog'] == 'incomplete'


if __name__ == '__main__':
    if not __debug__:
        raise SystemExit('assertions required')
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(tmp))
    print('SQL status HTTP checks passed')
    if '--browser' in sys.argv:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            create(root/'fuji-orchard.db')
            create(root/'books-demo.db')
            for mode, dist in zip(('on', 'off', 'empty'), (sys.argv[1], sys.argv[2], sys.argv[1])):
                options = {} if mode == 'empty' else dict(CONSOLE_DB=root/'books-demo.db', QUERY_MANAGED=1, CONSOLE_ROOT=root)
                with instance(Path(dist).resolve(), **options) as port:
                    if mode != 'off':
                        page = request(port, '/sql-admin')[0]
                        assert b'FN_PASSWORD_SET' not in page and b'SQL Administration' in page
                        print('served admin sha256', hashlib.sha256(page).hexdigest(), flush=True)
                    page = request(port, '/')[0]
                    assert b'id="sql-databases"' in page and b'<%FN_PASSWORD_SET%>' not in page
                    print('served page sha256', hashlib.sha256(page).hexdigest(), flush=True)
                    for asset in ('js/sql.js', 'css/core.css', 'js/schema.js'):
                        assert request(port, '/' + asset)[0] == (Path(dist)/'data/www'/asset).read_bytes()
                    subprocess.run(['node', Path(__file__).with_name('sql_browser.cjs'), str(port), mode], check=True)
