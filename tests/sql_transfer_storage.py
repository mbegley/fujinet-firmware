"""Linux descriptor and lifetime checks against a disposable service."""
import os
from pathlib import Path
import sys
import tempfile
import time

from sql_rebuild import service
from sql_transfer import Client, OPTIONS
from sql_admin import admin, change


def staged(proc):
    files = [fd for fd in Path(f'/proc/{proc.pid}/fd').iterdir()
             if '/.csv-preview/' in os.readlink(fd)]
    assert len(files) == 1
    info = files[0].stat()
    assert info.st_nlink == 0 and info.st_mode & 0o777 == 0o600
    return files[0]


def exercise(dist, root):
    data = b'key,value\n1,hello\n'
    child = root/'.csv-preview'
    unrelated = root/'untouched'
    unrelated.write_bytes(data)
    with service(dist, root) as (port, proc):
        c = Client(port)
        child.symlink_to(unrelated)
        c.begin(10)
        assert c.wait('failed')['reason'] == 'storage'
        child.unlink()
        c.upload(data)
        assert child.stat().st_mode & 0o777 == 0o700
        assert not list(child.iterdir())
        for mode in ['overwrite', 'truncate']:
            handle = staged(proc)
            assert handle.read_bytes() == data
            with handle.open('r+b') as file:
                if mode == 'overwrite':
                    file.write(b'K')
                else:
                    file.truncate(5)
            c.call('preview', OPTIONS)
            assert c.wait('failed')['reason'] == ('source' if mode == 'overwrite' else 'read')
            c.upload(data)
        child.rename(root/'moved')
        child.mkdir(mode=0o700)
        c.call('preview', OPTIONS)
        assert c.wait('failed')['reason'] == 'source'
        c.upload(data)
        with service(dist, root) as (other, _):
            second = Client(other)
            second.begin(12)
            assert second.wait('failed')['reason'] == 'storage'
        c.call('cancel')
        c.wait('cancelled')
        c.begin(8192)
        c.wait('receiving')
        c.call('chunk', b'x'*4096)
        c.wait('receiving')
        assert staged(proc).stat().st_size == 4096
        proc.kill()
        proc.wait()
    assert not list(child.iterdir())
    with service(dist,root) as (port,proc):
        other = Client(port)
        other.key = c.key
        other.call('status',expect=404)
        other.upload(data)
        other.cancel()
        other.begin(10)
        other.wait('receiving')
        state = admin(port)['saved']
        change(port,dict(state, rows=256))
        other.call('status', expect=410)
        for _ in range(100):
            if not any('/.csv-preview/' in os.readlink(fd) for fd in Path(f'/proc/{proc.pid}/fd').iterdir()):
                break
            time.sleep(.02)
        else:
            raise AssertionError('transfer retained after policy change')
    assert unrelated.read_bytes() == data
    print('CSV storage checks passed')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as folder:
        exercise(Path(sys.argv[1]).resolve(),Path(folder))
