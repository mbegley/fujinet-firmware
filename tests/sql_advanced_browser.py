"""Chromium integration using the actual disposable PC service and packaged assets."""
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
from sql_status import instance, create


def browser(port, mode, path):
    subprocess.run(['node',Path(__file__).with_suffix('.cjs'),str(port),mode,path],check=True)


with tempfile.TemporaryDirectory() as tmp:
    dist = Path(sys.argv[1]).resolve()
    folder = Path(tmp)
    root = folder/'storage'
    root.mkdir(mode=0o755)
    root.chmod(0o755)
    private = folder/'storage-private'
    private.mkdir(mode=0o700)
    books = folder/'books.db'
    create(books)
    with instance(dist,folder,CONSOLE_DB=books) as port:
        browser(port,'storage',root)
    path = private/'fuji-orchard.db'
    with sqlite3.connect(path) as db:
        db.execute('PRAGMA application_id=0x46554a49')
        for name in ['valid','invalid']:
            db.execute(f'CREATE TABLE "{name}" ("id" INTEGER, "value" TEXT, PRIMARY KEY ("id"))')
            db.executemany(f'INSERT INTO "{name}" VALUES (?,?)',
                           [(i,str(i) if name=='valid' else '<img src=x onerror=alert(1)>') for i in range(22)])
    db.close()
    with instance(dist,folder,CONSOLE_DB=books) as port:
        browser(port,'valid',root)
        browser(port,'invalid',root)
    with sqlite3.connect(path) as db:
        assert db.execute("SELECT count(*) FROM valid WHERE typeof(value)='integer'").fetchone()==(22,)
        assert db.execute("SELECT count(*) FROM invalid WHERE typeof(value)='text'").fetchone()==(22,)
    db.close()
