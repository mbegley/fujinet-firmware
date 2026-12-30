"""Isolated SQL policy integration checks. Pass a database-enabled Atari PC dist."""
from http.client import HTTPConnection
from pathlib import Path
import json
import secrets
import sqlite3
import sys
import tempfile
import time

from sql_status import create, instance, request, view

API = '/api/v1/sql/admin'


def admin(port, cookie=''):
    for _ in range(80):
        data = json.loads(request(port, API, cookie=cookie, status=(200, 202))[0])
        if data.get('state') != 'busy':
            return data
        time.sleep(.05)
    raise AssertionError('administration worker did not respond')


def post(port, payload, status=202, headers=None, path=API):
    client = HTTPConnection('127.0.0.1', port, timeout=3)
    try:
        options = {'Origin': f'http://127.0.0.1:{port}', 'X-FujiNet-SQL': '1', 'Content-Type': 'application/json'}
        options.update(headers or {})
        client.request('POST', path, payload if isinstance(payload, str) else json.dumps(payload), options)
        response = client.getresponse()
        response.read()
        assert response.status == status, (status, response.status)
        if status != 401:
            assert response.getheader('Cache-Control') == 'no-store'
            assert not response.getheader('Access-Control-Allow-Origin')
    finally:
        client.close()


def change(port, values, expect='complete'):
    body = dict(values, id=secrets.token_hex(10), confirmation='')
    post(port, body)
    for _ in range(80):
        data = admin(port)
        op = next((item for item in data['operations'] if item['id'] == body['id']), None)
        if op:
            assert op['state'] == expect, (op, expect)
            post(port, body, 200)
            post(port, dict(body, revision=999), 409)
            return data
        time.sleep(.05)
    raise AssertionError('no outcome')


def check(dist, folder):
    root = folder/'private'
    root.mkdir(mode=0o700)
    target = root/'fuji-orchard.db'
    create(target)
    companion = folder/'test.ini.sql'
    with instance(dist, folder) as port:
        data = admin(port)
        assert not data['effective']['enabled'] and not companion.exists()
        settings = dict(data['saved'], enabled=True, root=str(root), managed=True, writes=True, rows=71)
        payload = dict(settings, id='12345678', confirmation='')
        post(port, payload, 403, {'Origin': 'http://example.invalid'})
        post(port, payload, 403, {'X-FujiNet-SQL': ''})
        post(port, payload, 415, {'Content-Type': 'text/plain'})
        for invalid in [dict(payload, unknown=1), dict(payload, rows=0), dict(payload, idle=0),
                        dict(payload, columns=33), dict(payload, enabled=1), 'x'*4097,
                        json.dumps(payload)[:-1]+',"rows":1}']:
            post(port, invalid, 400)
        change(port, dict(settings, root='/'), 'invalid')
        pending = folder/'test.ini.sql.new'
        pending.touch()
        change(port, settings, 'failed')
        assert not companion.exists()
        pending.unlink()
        data = change(port, settings, 'restart')
        assert data['restart'] and not data['effective']['enabled']
        assert view(port)['state'] == 'unconfigured'
    assert companion.stat().st_mode & 0o777 == 0o600
    with instance(dist, folder) as port:
        data = admin(port)
        assert view(port)['maxRows'] == 71
        policy, = data['policies']
        assert policy['access'] == 'write'
        change(port, dict(policy, revision=0, access='read'), 'stale')
        data = change(port, dict(policy, revision=1, access='read'))
        assert view(port)['databases'][0]['access'] == 'read-only'
        data = change(port, dict(data['saved'], rows=55, idle=2))
        assert view(port)['maxRows'] == 55 and data['policies'][0]['access'] == 'read'
        target.rename(root/'previous.db')
        create(target)
        change(port, dict(policy, revision=3, access='write'), 'stale')
        assert view(port)['databases'][0]['access'] == 'disabled'
        password = secrets.token_hex(10)
        request(port, '/password', 'POST', form={'current':'', 'new':password, 'confirm':password})
        request(port, API, status=401)
        post(port, payload, 401, {'Accept':'application/json'})
        token = request(port, '/login', 'POST', form={'password':password, 'next':'/'}, status=303)[1]
        assert admin(port, token)['saved']['revision'] == 3
        request(port, '/logout', 'POST', token, status=303)
        request(port, API, cookie=token, status=401)
    with instance(dist, folder, QUERY_MAX_ROWS='33', QUERY_IDLE_MINUTES='') as port:
        data = admin(port)
        assert data['effective']['rows'] == 33 and data['saved']['rows'] == 55
        assert data['effective']['idle'] == 60 and 'FUJINET_QUERY_MAX_ROWS' in data['overrides']
        data = change(port, dict(data['saved'], enabled=False), 'restart')
        assert data['blocked']
    with instance(dist, folder) as port:
        assert view(port)['state'] == 'unconfigured'
    companion.write_text('corrupt')
    with instance(dist, folder) as port:
        assert admin(port)['damaged'] and view(port)['state'] == 'unconfigured'


def interruption(dist, folder):
    root = folder/'catalog'
    root.mkdir(mode=0o700)
    target = root/'fuji-check.db'
    create(target)
    with instance(dist, folder, CONSOLE_ROOT=root, QUERY_MANAGED=1) as port:
        data = admin(port)
        policy, = data['policies']
        with sqlite3.connect(target) as db:
            db.execute('BEGIN EXCLUSIVE')
            change(port, dict(policy, revision=0, access='write'), 'stale')
            db.rollback()
            assert db.execute('pragma journal_mode=wal').fetchone() == ('wal',)
        db.close()
        before = set(root.iterdir())
        change(port, dict(policy, revision=0, access='write'), 'stale')
        assert set(root.iterdir()) == before
        body = dict(data['saved'], rows=222, id=secrets.token_hex(10), confirmation='')
        client = HTTPConnection('127.0.0.1', port, timeout=3)
        client.request('POST', API, json.dumps(body), {
            'Origin': f'http://127.0.0.1:{port}', 'Content-Type': 'application/json', 'X-FujiNet-SQL': '1'})
        assert client.getresponse().status == 202
        client.close()
        for _ in range(100):
            after = admin(port)
            if after['saved']['revision'] == 1:
                break
            time.sleep(.02)
        assert after['saved']['rows'] == 222
        post(port, body, 200)
        assert len([op for op in after['operations'] if op['id'] == body['id']]) == 1


if __name__ == '__main__':
    if not __debug__:
        raise SystemExit('assertions required')
    with tempfile.TemporaryDirectory() as directory:
        check(Path(sys.argv[1]).resolve(), Path(directory))
    with tempfile.TemporaryDirectory() as directory:
        interruption(Path(sys.argv[1]).resolve(), Path(directory))
    print('SQL administration HTTP checks passed')
