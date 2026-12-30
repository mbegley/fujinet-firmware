"""Run against an isolated Atari PC dist with database support."""
import os
import secrets
import sqlite3
import sys
import tempfile
import time
from pathlib import Path

from sql_admin import admin, change, post
from sql_status import create, instance, request, view

CATALOG = '/api/v1/sql/catalog'


def operation(port, action, name='', destination='', expected='complete', confirmation='', identity=None):
    current = admin(port)
    body = dict(action=action, id=secrets.token_hex(10), revision=current['saved']['revision'],
                confirmation=confirmation)
    if name:
        entry = next(item for item in current['policies'] if item['name'] == name)
        body.update(name=name, identity=identity or entry['identity'])
    if destination:
        body.update(destination=destination)
    if action == 'drop':
        body.update(confirmDrop=name)
    post(port, body, path=CATALOG)
    for _ in range(100):
        results = admin(port)['operations']
        if results and results[-1]['id'] == body['id']:
            result = results[-1]
            assert result['state'] == expected, (action, name, destination, result)
            post(port, body, 200, path=CATALOG)
            return result
        time.sleep(.025)
    raise AssertionError('catalog request timed out')


def check(dist, folder):
    root = folder/'catalog'
    root.mkdir(mode=0o700)
    src, dst = root/'fuji-orchard.db', root/'fuji-renamed.db'
    create(src)
    with sqlite3.connect(src) as db:
        db.executescript('create view v as select * from hidden; create table inventory(id integer primary key autoincrement);')
    db.close()
    virtual = root/'fuji-search.db'
    create(virtual)
    with sqlite3.connect(virtual) as db:
        db.execute("CREATE VIRTUAL TABLE search USING fts5(body)")
    db.close()
    before = src.read_bytes()
    options = dict(CONSOLE_ROOT=root, QUERY_MANAGED=1)
    with instance(dist, folder, **options) as port:
        assert b'SQL' in request(port, '/sql-admin')[0]
        request(port, CATALOG, status=405)
        request(port, '/sql-admin', 'POST', status=405)
        post(port, '{', 400, path=CATALOG)
        post(port, ' ' * 2049, 400, path=CATALOG)
        raw = dict(id='12345678', revision=0, action='create', destination='fresh', confirmation='')
        post(port, raw, 403, {'Origin':'http://other.invalid'}, CATALOG)
        post(port, raw, 403, {'X-FujiNet-SQL':''}, CATALOG)
        post(port, raw, 415, {'Content-Type':'text/plain'}, CATALOG)
        for bad in ('../file', 'Bad', '1db', 'name'*5):
            post(port, dict(raw, destination=bad), 400, path=CATALOG)
        post(port, dict(raw, action='drop'), 400, path=CATALOG)
        data = view(port)
        by_name = {row['name']: row for row in data['databases']}
        assert by_name['search']['tables'] is None and by_name['search']['bytes'] == virtual.stat().st_size
        operation(port, 'drop', 'search')
        entry = by_name['orchard']
        assert entry['tables'] == 2 and entry['bytes'] == len(before)
        for name in ('books', 'demo', 'archive', 'orchard'):
            operation(port, 'create', destination=name, expected='unavailable')
        operation(port, 'create', destination='fresh')
        fresh = next(item for item in view(port)['databases'] if item['name'] == 'fresh')
        assert fresh['tables'] == 0 and fresh['bytes'] > 0
        info = admin(port)
        policy = next(item for item in info['policies'] if item['name'] == 'orchard')
        change(port, dict(policy, access='disabled', revision=info['saved']['revision']))
        operation(port, 'rename', 'orchard', 'fresh', 'unavailable')
        operation(port, 'rename', 'orchard', 'renamed')
        assert dst.read_bytes() == before and not src.exists()
        assert next(i for i in admin(port)['policies'] if i['name']=='renamed')['access']=='disabled'
        operation(port, 'create', destination='orchard')
        assert next(i for i in admin(port)['policies'] if i['name']=='orchard')['access']=='write'
        operation(port, 'drop', 'orchard', expected='unavailable', identity=policy['identity'])
    with instance(dist, folder, **options) as port:
        with sqlite3.connect(dst.resolve().as_uri()+'?mode=ro',uri=True) as db:
            assert db.execute('pragma integrity_check').fetchone()==('ok',)
            assert db.execute('select * from hidden').fetchone()==('private-value',)
        db.close()
        operation(port, 'drop', 'renamed')
        assert not dst.exists()
        assert not list(folder.glob('*.intent'))
        for i in range(14):
            create(root/f'fuji-d{i}.db')
        operation(port, 'create', destination='full', expected='unavailable')
        operation(port, 'rename', 'fresh', 'replacement')
        operation(port, 'drop', 'replacement')
        operation(port, 'create', destination='full')
        assert len(view(port)['databases'])==16


def boundaries(dist, folder):
    root = folder/'private'
    root.mkdir(mode=0o700)
    with instance(dist, folder) as port:
        operation(port, 'create', destination='idle', expected='unavailable')
        settings = dict(admin(port)['saved'], enabled=True, root=str(root), catalog=False)
        change(port, settings, 'restart')
        operation(port, 'create', destination='pending', expected='stale')
    other = folder/'external.db'
    create(other)
    before = other.read_bytes()
    (root/'fuji-link.db').symlink_to(other)
    os.link(other, root/'fuji-hard.db')
    (root/'FUJI-MIXED.DB').touch()
    with instance(dist, folder) as port:
        for name in ('link', 'hard', 'mixed'):
            operation(port, 'create', destination=name, expected='unavailable')
        assert not view(port)['databases']
        operation(port, 'create', destination='original')
        info = admin(port)
        entry, = info['policies']
        change(port, dict(entry, revision=info['saved']['revision'], access='read'))
        operation(port, 'rename', 'original', 'retired')
        rule, = admin(port)['policies']
        assert rule['access'] == 'read' and rule['identity'] == entry['identity']
    (root/'fuji-retired.db').rename(folder/'external-backup.db')
    with instance(dist, folder) as port:
        operation(port, 'create', destination='retired')
        new, = admin(port)['policies']
        assert new['access'] == 'write' and new['identity'] != rule['identity']
        operation(port, 'drop', 'retired', identity=rule['identity'], expected='unavailable')
        assert other.read_bytes() == before
        assert not (root/'fuji-mixed.db').exists()


if __name__ == '__main__':
    if not __debug__:
        raise SystemExit('assertions required')
    with tempfile.TemporaryDirectory() as directory:
        check(Path(sys.argv[1]).resolve(), Path(directory))
    with tempfile.TemporaryDirectory() as directory:
        boundaries(Path(sys.argv[1]).resolve(), Path(directory))
    print('SQL lifecycle checks passed')
