"""Run against an isolated, database-enabled Atari PC distribution."""
import json
from pathlib import Path
import secrets
import sqlite3
import sys
import tempfile
import time

from sql_admin import admin, post
from sql_catalog import operation
from sql_status import create, fingerprints, instance, request

API = '/api/v1/sql/schema'


def run(port, body, expected):
    packet = dict(body, id=secrets.token_hex(12))
    post(port, packet, path=API)
    for _ in range(120):
        raw, _ = request(port, API+'/'+packet['id'], status=(200, 202))
        result = json.loads(raw)
        if result['state'] != 'pending':
            assert result['state'] == expected, (body, result)
            post(port, packet, 200, path=API)
            return result
        time.sleep(.025)
    raise AssertionError('missing outcome')


def target(port, name):
    info = admin(port)
    policy = next(row for row in info['policies'] if row['name']==name)
    return dict(name=name, identity=policy['identity'], revision=info['saved']['revision'])


def inspect(port, name='orchard'):
    return run(port, dict(target(port, name), action='inspect'), 'complete')['schema']


def plan(port, op, name='orchard', expected='preview'):
    data = inspect(port, name)
    body = dict(target(port, name), version=data['version'], action='preview', operation=op,
                ticket='', confirm='', confirmation='')
    result = run(port, body, expected)
    if expected == 'preview':
        assert result['sql']
        return dict(body, action='apply', ticket=result['ticket'],
                    confirm=op.get('name', op['table']) if op['kind'].startswith('drop') or op['kind']=='rebuild' else '')


def column(name, affinity='INTEGER', **kw):
    return dict(dict(name=name, type=affinity, required=False, default=None, check=None), **kw)


def table(name, cols, **kw):
    return dict(dict(kind='createTable', table=name, columns=cols, primary=[], unique=[], foreign=None), **kw)


def targets(dist, folder):
    root = folder/'targets'
    root.mkdir(mode=0o700)
    books = folder/'books.db'
    create(books)
    for name in ('safe', 'wal', 'search'):
        create(root/f'fuji-{name}.db')
    (root/'fuji-link.db').symlink_to(books)
    with sqlite3.connect(root/'fuji-wal.db') as db:
        assert db.execute('PRAGMA journal_mode=WAL').fetchone() == ('wal',)
    db.close()
    with sqlite3.connect(root/'fuji-search.db') as db:
        fts = db.execute("SELECT sqlite_compileoption_used('ENABLE_FTS5')").fetchone()[0]
        if fts:
            db.execute('CREATE VIRTUAL TABLE docs USING fts5(body)')
    db.close()
    before = fingerprints(root)
    with instance(dist, CONSOLE_ROOT=root, QUERY_MANAGED=1, CONSOLE_DB=books) as port:
        body = dict(target(port, 'safe'), action='inspect')
        assert 'private-value' not in json.dumps(inspect(port, 'safe'))
        for name in ('books','system','link','wal'):
            run(port, dict(body,name=name), 'unavailable')
        if fts:
            assert 'columns' not in inspect(port, 'search')
        with sqlite3.connect(root/'fuji-safe.db') as db:
            db.execute('BEGIN EXCLUSIVE')
            run(port, body, 'unavailable')
            db.rollback()
        db.close()
    assert fingerprints(root) == before


def inspection_limits(dist, folder):
    root = folder/'limits'
    root.mkdir(mode=0o700)
    for name, tables, extra in [('full',64,0), ('wide',64,1), ('many',65,0)]:
        with sqlite3.connect(root/f'fuji-{name}.db') as db:
            db.execute('PRAGMA application_id=0x46554a49')
            for i in range(tables):
                width = 1 if name == 'many' else 16 + (extra if i == 0 else 0)
                columns = ','.join(f'c{j}' for j in range(width))
                db.execute(f'CREATE TABLE t{i}({columns})')
        db.close()
    before = fingerprints(root)
    with instance(dist, CONSOLE_ROOT=root, QUERY_MANAGED=1) as port:
        schema = inspect(port, 'full')
        assert len(schema['tables']) == 64 and len(schema['columns']) == 1024
        for name in ('wide', 'many'):
            run(port, dict(target(port, name), action='inspect'), 'limit')
    assert fingerprints(root) == before


def check(dist, folder):
    root = folder/'private'
    root.mkdir(mode=0o700)
    path = root/'fuji-orchard.db'
    with instance(dist, folder, CONSOLE_ROOT=root, QUERY_MANAGED=1) as port:
        operation(port, 'create', destination='orchard')
        before = path.read_bytes()
        assert inspect(port)['tables'] == []
        assert path.read_bytes() == before
        def apply(op, state='complete'):
            run(port, plan(port, op), state)
        name = 'Order "編"'
        parent = table(name, [column('select'), column('two'), column('notes','TEXT',
                       default=dict(type='TEXT', value="x'); DROP TABLE t;--"))],
                       primary=['select','two'], unique=['two','notes'])
        packet = dict(target(port, 'orchard'), id=secrets.token_hex(12), action='inspect')
        post(port, packet, 403, {'Origin': 'http://example.invalid'}, API)
        post(port, packet, 403, {'X-FujiNet-SQL': ''}, API)
        post(port, packet, 415, {'Content-Type': 'text/plain'}, API)
        post(port, dict(packet, sql='DROP TABLE t'), 400, path=API)
        post(port, ' ' * 2049, 400, path=API)
        run(port, dict(packet,identity='wrong'), 'unavailable')
        replaced = plan(port, parent)
        stale = plan(port, parent)
        run(port, replaced, 'stale')
        with sqlite3.connect(path) as db:
            db.execute('CREATE TABLE concurrent(id)')
        db.close()
        run(port, stale, 'stale')
        with sqlite3.connect(path) as db:
            db.execute('BEGIN')
            db.execute('SELECT * FROM concurrent').fetchall()
            apply(parent, 'failed')
            db.rollback()
            assert db.execute('SELECT name FROM sqlite_schema WHERE name=?', (name,)).fetchone() is None
        db.close()
        assert not Path(str(path)+'-journal').exists()
        bad = dict(stale, action='preview', ticket='', id=secrets.token_hex(12))
        for op in (table('sqlite_bad', [column('id')]), table('pragma_table_list', [column('id')]),
                   table('x', [column('A'),column('a')]), table('x', [column('x','INTEGER); DROP TABLE t;--')]),
                   dict(kind='addColumn',table='concurrent',column=column('v',required=True))):
            post(port, dict(bad, operation=op), 400, path=API)
        apply(parent)
        apply(table('child', [column('a'),column('b',check=dict(op='>=',value=dict(type='INTEGER',value='0')))],
                    foreign=dict(table=name,local=['a','b'],remote=['select','two'],
                                 delete='RESTRICT',update='NO ACTION')))
        assert len(inspect(port)['foreignKeys'])==2
        plan(port,dict(kind='dropTable',table=name),expected='unsupported')
        apply(table('t',[column('id'),column('v')],primary=['id']))
        with sqlite3.connect(path) as db:
            db.executescript('INSERT INTO t VALUES(1,5),(2,5);')
        db.close()
        apply(dict(kind='addColumn',table='t',column=column('extra','TEXT',required=True,
                   default=dict(type='TEXT',value="O'Brien"))))
        apply(dict(kind='renameColumn',table='t',name='extra',destination='next'))
        apply(dict(kind='dropColumn',table='t',name='next'))
        idx = dict(kind='createIndex',table='t',name='by value',unique=True,columns=[dict(name='v',direction='DESC')])
        apply(idx, 'failed')
        idx['columns'].append(dict(name='id',direction='ASC'))
        apply(idx)
        apply(dict(kind='dropIndex',table='t',name='by value'))
        apply(dict(kind='renameTable',table='t',name='final'))
        with sqlite3.connect(path.resolve().as_uri()+'?mode=ro', uri=True) as db:
            assert db.execute('SELECT * FROM final ORDER BY id').fetchall()==[(1,5),(2,5)]
            assert db.execute('PRAGMA integrity_check').fetchone()==('ok',)
        db.close()
        drop = plan(port, dict(kind='dropTable',table='final'))
        post(port, dict(drop,id='12345678',confirm='other'), 400, path=API)
        run(port,drop,'complete')
        run(port,drop,'stale')
        with sqlite3.connect(path) as db:
            db.executescript('CREATE TABLE bulk(n); WITH RECURSIVE nums(x) AS '
                             '(VALUES(1) UNION ALL SELECT x+1 FROM nums WHERE x<50000) '
                             'INSERT INTO bulk SELECT x FROM nums;')
            assert path.stat().st_size < 1048576
            apply(dict(kind='createIndex',table='bulk',name='bulk_n',unique=False,
                       columns=[dict(name='n',direction='ASC')]), 'limit')
            assert db.execute('SELECT count(*) FROM bulk').fetchone() == (50000,)
            assert not db.execute('PRAGMA index_list(bulk)').fetchall()
            db.executescript('CREATE VIEW dependency AS SELECT * FROM child;')
            plan(port, parent, expected='unsupported')
            db.executescript('DROP VIEW dependency; CREATE TRIGGER dep AFTER DELETE ON bulk BEGIN SELECT 1; END;')
            plan(port, parent, expected='unsupported')
            db.executescript('DROP TRIGGER dep; CREATE TABLE generated(x,y GENERATED ALWAYS AS (x+1));')
            plan(port, parent, expected='unsupported')
            db.executescript('DROP TABLE generated; CREATE TABLE pragma_table_list(name,type,ncol,wr,strict,"schema");'
                             "INSERT INTO pragma_table_list VALUES('secret','table',1,0,0,'main');")
            result = run(port, dict(target(port, 'orchard'), action='inspect'), 'unsupported')
            assert 'secret' not in json.dumps(result)
            db.executescript('DROP TABLE pragma_table_list; CREATE TABLE large(payload);')
            db.executemany('INSERT INTO large VALUES(zeroblob(?))', [(50000,)]*30)
        db.close()
        assert path.stat().st_size > 1048576
        plan(port, dict(kind='dropTable', table='large'), expected='limit')
        with sqlite3.connect(path) as db:
            assert db.execute('SELECT count(*) FROM large').fetchone() == (30,)
            for i in range(65):
                db.execute(f'CREATE TABLE many{i}(id)')
        db.close()
        run(port, dict(target(port, 'orchard'), action='inspect'), 'limit')


if __name__=='__main__':
    if not __debug__:
        raise SystemExit('assertions required')
    with tempfile.TemporaryDirectory() as tmp:
        inspection_limits(Path(sys.argv[1]).resolve(), Path(tmp))
        targets(Path(sys.argv[1]).resolve(), Path(tmp))
        check(Path(sys.argv[1]).resolve(), Path(tmp))
    print('Schema checks passed')
