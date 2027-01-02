"""Run against an isolated Linux PC SQL dist. --full streams 256 MiB."""
import hashlib
from pathlib import Path
import secrets
import sys
import tempfile
import time

from sql_admin import admin, change, post
from sql_transfer import Client
from sql_status import instance


def exercise(port, mib):
    c = Client(port)
    assert admin(port)['effective']['csvMiB'] == mib
    size = mib*1024*1024
    c.call('begin',dict(name='large.csv',size=size+1),expect=413)
    c.begin(size)
    c.wait('receiving')
    block = (b'001,2,' + b'x'*1016 + b'\r\n')*4
    assert len(block) == 4096
    digest = hashlib.sha256()
    start = time.monotonic()
    for offset in range(0,size,len(block)):
        c.call('chunk',block,offset)
        digest.update(block)
        assert c.wait('receiving')['received'] == offset+len(block)
        if offset % (16*1024*1024) == 0:
            print('offset',offset,flush=True)
    c.call('finalize')
    c.wait('ready')
    sealed = time.monotonic()
    result = c.preview(header=False)
    assert result['sha256'] == digest.hexdigest()
    assert result['records'] == size//1024 and result['sampled']==100
    print(mib,'MiB seal seconds',sealed-start,'preview seconds',time.monotonic()-sealed,flush=True)
    c.cancel()


if __name__=='__main__':
    dist = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        root = folder/'private'
        root.mkdir(mode=0o700)
        with instance(dist,folder) as port:
            saved = admin(port)['saved']
            assert saved['csvMiB']==256
            for value in (0,513,1.5,True,'10',4294967296):
                post(port,dict(saved,csvMiB=value,id=secrets.token_hex(8),confirmation=''),400)
            change(port,dict(saved,root=str(root),enabled=True),'restart')
        assert (folder/'test.ini.sql').read_bytes().startswith(b'FN-SQL-1 ')
        with instance(dist,folder) as port:
            saved = admin(port)['saved']
            assert saved['csvMiB']==256
            change(port,dict(saved,csvMiB=1))
        with instance(dist,folder) as port:
            legacy = admin(port)['saved']
            del legacy['csvMiB']
            change(port,dict(legacy,rows=200))
            exercise(port,1)
            change(port,dict(admin(port)['saved'],csvMiB=512))
            assert admin(port)['effective']['csvMiB']==512
            change(port,dict(admin(port)['saved'],csvMiB=256))
            if '--full' in sys.argv:
                exercise(port,256)
