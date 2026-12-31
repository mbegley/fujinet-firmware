"""Opt-in production schema checks with a disposable ON distribution."""
from pathlib import Path
import json
import secrets
import sqlite3
import sys
import tempfile
from sql_schema import API, column, table, target, plan, run, post, inspect
from sql_status import instance, request
from sql_admin import admin, change
from sql_catalog import operation


def rebuild(before, after):
    return dict(kind='rebuild',table=before['table'],before=before,after=after)


def storage(dist,folder):
    unsafe=folder/'public'
    unsafe.mkdir()
    unsafe.chmod(0o755)
    link=folder/'alias'
    link.symlink_to(unsafe)
    with instance(dist,folder) as port:
        settings=dict(admin(port)['saved'],enabled=True,managed=True)
        for path,reason in [('relative','absolute'),(folder/'absent','directory'),
                            (link,'canonical'),(unsafe,'private'),(folder,'overlap')]:
            result=change(port,dict(settings,root=str(path)),'invalid')
            outcome=result['operations'][-1]
            assert outcome['reason']==reason and not result['saved']['root'],outcome
            assert str(path) not in json.dumps(outcome)
        assert not (folder/'test.ini.sql').exists()


def check(dist,folder):
    root=folder/'private'
    root.mkdir(mode=0o700)
    path=root/'fuji-orchard.db'
    with instance(dist,folder,CONSOLE_ROOT=root,QUERY_MANAGED=1) as port:
        operation(port,'create',destination='orchard')
        original=table('items',[column('id'),column('v','TEXT'),column('other','BLOB')],primary=['id'])
        dest=table('items',[column('id'),column('v','INTEGER',required=True,default=dict(type='INTEGER',value='7')),
                            column('other','BLOB')],primary=['id'],unique=['v'])
        op=rebuild(original,dest)
        run(port,plan(port,original),'complete')
        with sqlite3.connect(path) as db:
            db.executescript('CREATE TABLE separate(id PRIMARY KEY,v); INSERT INTO separate VALUES(1,42);')
            db.executemany('INSERT INTO items VALUES(?,?,?)', [(-2**63,'-3',b'\xff'),(2**63-1,'23',None)])
        db.close()
        body=plan(port,op)
        for invalid in [dict(body,confirm='wrong'),dict(body,operation=dict(op,sql='DROP TABLE items')),
                        dict(body,operation=rebuild(original,dict(dest,columns=dest['columns'][:-1]))),
                        dict(body,operation=rebuild(original,dict(dest,columns=dest['columns'][::-1])))]:
            post(port,dict(invalid,id=secrets.token_hex(12)),400,path=API)
        print('preview passed',flush=True)
        with sqlite3.connect(path) as db:
            db.executemany('INSERT INTO items VALUES(?,?,?)', [(i,'00'+str(i),None) for i in range(25)])
        db.close()
        result=run(port,body,'constraint')
        assert 'failures' not in json.dumps(admin(port))
        status=API+'/'+result['id']
        assert json.loads(request(port,status)[0])==result
        for _ in range(9):
            inspect(port)
        request(port,status,status=202)
        report=result['validation']
        assert report['invalid']==25 and len(report['failures'])==20 and report['complete'],report
        with sqlite3.connect(path) as db:
            assert db.execute('SELECT count(*) FROM items').fetchone()==(27,)
            assert db.execute('SELECT type FROM pragma_table_info("items") WHERE name="v"').fetchone()==('TEXT',)
            db.execute('DELETE FROM items WHERE id BETWEEN 0 AND 24')
        db.close()
        body=plan(port,op)
        run(port,body,'complete')
        run(port,body,'stale')
        with sqlite3.connect(path) as db:
            assert db.execute('SELECT rowid,v,typeof(v),other FROM items ORDER BY id').fetchall()==[
                (-2**63,-3,'integer',b'\xff'),(2**63-1,23,'integer',None)]
            assert db.execute('SELECT * FROM separate').fetchall()==[(1,42)]
            db.execute('INSERT INTO items(id) VALUES (42)')
            assert db.execute('SELECT v FROM items WHERE id=42').fetchone()==(7,)
            assert db.execute('PRAGMA integrity_check').fetchone()==('ok',)
        db.close()
        cancel=dict(action='cancel',id='01234567')
        post(port,cancel,409,path=API)
        post(port,dict(cancel,extra=True),400,path=API)
        post(port,cancel,403,{'X-FujiNet-SQL':'0'},API)
        request(port,API+'/01234567',method='POST',status=403)
        post(port,dict(action='cancel',id='01234567'),403,{'Origin':'http://example.invalid'},API)
        run(port,plan(port,rebuild(dest,original)),'complete')
        body=plan(port,op)
        with sqlite3.connect(path) as db:
            db.execute('CREATE TABLE child(id REFERENCES items(id) ON DELETE CASCADE)')
            db.execute('INSERT INTO child VALUES(42)')
        db.close()
        run(port,body,'stale')
        plan(port,op,expected='unsupported')
        with sqlite3.connect(path) as db:
            assert db.execute('SELECT * FROM child').fetchall()==[(42,)]
            db.execute('DROP TABLE child')
            db.executemany('INSERT INTO items(id,v) VALUES(?,?)',[(4,None),(5,'23'),(6,'-7')])
        db.close()
        checked=table('items',[column('id'),column('v','INTEGER',required=True,
            default=dict(type='INTEGER',value='7'),check=dict(op='>=',value=dict(type='INTEGER',value='0'))),
            column('other','BLOB')],primary=['id'],unique=['v'])
        draft=dict(target(port,'orchard'),version=inspect(port)['version'],action='preview',
                   operation=rebuild(original,checked),ticket='',confirm='',confirmation='')
        validation=run(port,draft,'constraint')['validation']
        assert validation['counts']==dict(check=2,required=1,unique=1),validation
        with sqlite3.connect(path) as db:
            assert db.execute('SELECT v FROM items WHERE id=4').fetchone()==(None,)
            db.execute('UPDATE items SET other=zeroblob(4096) WHERE id=4')
        db.close()
        result=run(port,draft,'limit')
        assert result['reason']=='rowBytes',result
        validation=result['validation']
        assert not validation['complete']
        with sqlite3.connect(path) as db:
            assert db.execute('SELECT length(other) FROM items WHERE id=4').fetchone()==(4096,)
            assert db.execute('PRAGMA integrity_check').fetchone()==('ok',)
        db.close()


if __name__=='__main__':
    if not __debug__:
        raise SystemExit('assertions required')
    with tempfile.TemporaryDirectory() as tmp:
        storage(Path(sys.argv[1]).resolve(),Path(tmp))
        check(Path(sys.argv[1]).resolve(),Path(tmp))
    print('Advanced schema checks passed')
