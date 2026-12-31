"""Linux proof only. Pass the isolated executable directory made by sql_rebuild_build.sh."""
from contextlib import contextmanager
from pathlib import Path
import json
import os
import secrets
import select
import shutil
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time

from sql_admin import admin
from sql_status import request

TABLE = 'odd "名"'
DDL = 'CREATE TABLE "odd ""名""" ("id" INTEGER, "v" BLOB, "other" TEXT, PRIMARY KEY ("id"))'
INDEX = 'CREATE UNIQUE INDEX "by id" ON "odd ""名""" ("id" DESC)'


def create(path, count, ddl=DDL, index=INDEX, rows=None):
    with sqlite3.connect(path) as db:
        db.execute('PRAGMA application_id=0x46554a49')
        db.execute(ddl)
        if index:
            db.execute(index)
        values = [1, 2.5, 'text\x00名', sqlite3.Binary(b'\x00\xff'), b'']
        if rows is None:
            rows = ((i*19-500, values[i%5], None) for i in range(count))
        db.executemany('INSERT INTO "odd ""名""" VALUES (?,?,?)', rows)
    db.close()


def contents(path):
    with sqlite3.connect(path.as_uri()+'?mode=ro', uri=True) as db:
        assert db.execute('pragma integrity_check').fetchall() == [('ok',)]
        sql = db.execute('select type,name,sql from sqlite_schema order by 1,2').fetchall()
        rows = db.execute('select rowid,*,typeof(v),hex(v) from "odd ""名""" order by rowid').fetchall()
        version = db.execute('pragma schema_version').fetchone()[0]
    db.close()
    return sql,rows,version


def command(proc, line):
    proc.stdin.write((line+'\n').encode())
    proc.stdin.flush()
    while True:
        assert select.select([proc.stderr],[],[],5)[0], line
        reply = proc.stderr.readline()
        assert reply, (line,proc.poll())
        if reply.startswith(b'PROOF '):
            return reply.decode().strip().split()[1:]


def start(port, path, name='side', ident=None, version=None, confirmation='', table=TABLE):
    data = admin(port)
    policy = next(p for p in data['policies'] if p['name']==name)
    identity = ident or policy['identity']
    revision = data['saved']['revision']
    if version is None:
        with sqlite3.connect(path.as_uri()+'?mode=ro', uri=True) as db:
            version = db.execute('pragma schema_version').fetchone()[0]
        db.close()
    return (f'start {secrets.token_hex(12)} {name} {identity} {revision} {version} '+
            json.dumps(table,ensure_ascii=False)+' "v" '+json.dumps(confirmation))


def wait(proc, packet, phase='6'):
    deadline = time.monotonic()+12
    while time.monotonic()<deadline:
        result = command(proc,'status')
        if result[0]==packet.split()[1] and result[1]==phase:
            return result
        assert result[1]!='6', result
        time.sleep(.001)
    raise AssertionError(result)


@contextmanager
def service(dist, root, **options):
    with tempfile.TemporaryDirectory() as tmp, socket.socket() as sock, socket.socket(type=socket.SOCK_DGRAM) as hub:
        folder = Path(tmp)
        (folder/'SD').mkdir()
        shutil.copytree(dist/'data',folder/'data',ignore=shutil.ignore_patterns('fnpassword'))
        hub.bind(('127.0.0.1',0))
        sock.bind(('127.0.0.1',0))
        port = sock.getsockname()[1]
        sock.close()
        cfg = folder/'test.ini'
        cfg.write_text('[General]\nconfigenabled=0\n[BOIP]\nenabled=1\nhost=127.0.0.1\nport=%d\n'%hub.getsockname()[1])
        env = {k:v for k,v in os.environ.items() if not k.startswith('FUJINET_')}
        env.update(FUJINET_CONSOLE_ROOT=str(root),FUJINET_QUERY_MANAGED='1',**options)
        with subprocess.Popen([dist/'fujinet','-c',cfg,'-s',folder/'SD','-u',f'http://127.0.0.1:{port}'],
                              cwd=folder,env=env,stdout=subprocess.DEVNULL,stdin=subprocess.PIPE,
                              stderr=subprocess.PIPE,bufsize=0) as proc:
            try:
                for _ in range(100):
                    try:
                        request(port,'/test')
                        break
                    except ConnectionRefusedError:
                        time.sleep(.05)
                yield port,proc
            finally:
                if proc.poll() is None:
                    proc.terminate()
                proc.wait(timeout=5)


def check(dist, expected, count=10, cancel=False, stale=False, **kwargs):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        path = root/'fuji-side.db'
        create(path,count,**kwargs)
        if not kwargs.get('index', INDEX) and 'PRIMARY KEY' not in kwargs.get('ddl',DDL):
            with sqlite3.connect(path) as db:
                db.execute('UPDATE "odd ""名""" SET rowid=-9223372036854775808 WHERE rowid=1')
                db.execute('UPDATE "odd ""名""" SET rowid=9223372036854775807 WHERE rowid=2')
            db.close()
        before = contents(path)
        with service(dist,root) as (port,proc):
            packet = start(port,path,version=99 if stale else None)
            assert command(proc,packet)==['202']
            job = packet.split()[1]
            if cancel:
                wait(proc,packet,'3')
                assert command(proc,'cancel wrong')==['2']
                assert command(proc,'cancel '+job)==['0']
            result = wait(proc,packet)
            print(count,result[2:],flush=True)
            assert result[-1]==expected,result
            assert command(proc,'cancel '+job)==['1']
            for _ in range(50):
                replay = command(proc,packet)
                if replay != ['503']:
                    break
                time.sleep(.002)
            assert replay==['200'], replay
        after = contents(path)
        assert list(root.iterdir())==[path]
        if expected=='complete':
            assert before[1]==after[1]
            assert [(a,b,c.replace('"v" BLOB','"v" BLOB NOT NULL')) for a,b,c in before[0]]==after[0]
            assert after[2]==before[2]+(4 if kwargs.get('index',INDEX) else 3)
        else:
            assert before==after


def history(dist):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        path = root/'fuji-side.db'
        create(path,128)
        with service(dist,root,SQL_REBUILD_TEST_PACE='1') as (port,proc):
            packet = start(port,path)
            bad = start(port,path,ident='invalid')
            assert command(proc,bad)==['202']
            assert wait(proc,bad)[-1]=='unavailable'
            assert command(proc,packet)==['202']
            wait(proc,packet,'3')
            assert command(proc,packet)==['202']
            other = packet.replace(packet.split()[1],secrets.token_hex(12))
            assert command(proc,other)==['409']
            assert wait(proc,packet)[-1]=='complete'
            for _ in range(8):
                other = packet.replace(packet.split()[1],secrets.token_hex(12))
                assert command(proc,other)==['202']
                assert wait(proc,other)[-1]=='stale'
            assert command(proc,packet)==['202']
            assert wait(proc,packet)[-1]=='stale'
        assert contents(path)[2]==6
        print('identity, duplicate, busy, eviction and stale replay passed')


if __name__=='__main__':
    if not __debug__:
        raise SystemExit('assertions required')
    dist = Path(sys.argv[1]).resolve()
    history(dist)
    check(dist,'complete',0)
    check(dist,'complete',rows=[(-2**63,b'',None),(2**63-1,2**63-1,'x')])
    check(dist,'complete',512)
    check(dist,'limit',513)
    check(dist,'complete',4096,index='')
    check(dist,'complete',index='',ddl=DDL.replace(', PRIMARY KEY ("id")',''))
    check(dist,'constraint',rows=[(1,None,'x')])
    check(dist,'limit',rows=[(1,b'x'*4097,None)])
    check(dist,'limit',4097,index='')
    check(dist,'stale',stale=True)
    check(dist,'cancelled',4096,cancel=True,index='')
    for clause in (' COLLATE NOCASE',' CHECK ("v" IS NOT NULL)',' DEFAULT 3',' REFERENCES parent(id)'):
        check(dist,'unsupported',ddl=DDL.replace('BLOB','BLOB'+clause))
    check(dist,'unsupported',index=INDEX+' WHERE id>0')
