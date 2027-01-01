"""Real SQLite backup/restore. Only a disposable loopback server and test Core."""
import argparse
import os
from pathlib import Path
import secrets
import sqlite3
import subprocess
import sys
import tempfile
import time
from urllib.request import urlopen
from contextlib import closing
from ipc_regression import launch, stop

args = argparse.ArgumentParser()
args.add_argument('--build', default='out/Debug', type=Path)
args.add_argument('--server', required=True, type=Path)
opt = args.parse_args()
assert 'ANIPARSER_SYNC_TEST:BOOL=ON' in (opt.build/'CMakeCache.txt').read_text()
url = 'http://127.0.0.1:18971'


def start():
    process = subprocess.Popen([opt.server.resolve(), 'serve', '--dir='+str(root/'db'),
                                '--http=127.0.0.1:18971'], stdout=log, stderr=log)
    for _ in range(100):
        assert process.poll() is None
        try:
            urlopen(url+'/api/health',timeout=1).close()
            return process
        except OSError:
            time.sleep(.05)
    process.terminate()
    process.wait()
    raise TimeoutError('server startup')


with tempfile.TemporaryDirectory() as d:
    root = Path(d)
    with (root/'test.log').open('w') as log:
        server = start()
        clients = []
        try:
            for name in ['a','b']:
                clients.append(launch(opt.build.resolve()/'src/server/aniparser_server',
                    root/(name+'.sock'),root/name,log,False,{'ANIPARSER_SYNC_TEST_URL':url}))
            a,b = [c for p,c in clients]
            creds = dict(email='restore@example.com',password=secrets.token_urlsafe(16))
            assert a.request('register',**creds)['ok']
            assert b.request('login',**creds)['ok']
            for i in range(1,135):
                assert a.request('addFavorite',anime_id=i)['ok']
            def sync(c):
                assert c.request('syncNow')['account']['status']=='synced'
            sync(a)
            sync(b)
            db = root/'db/data.db'
            snapshot=root/'saved.db'
            with closing(sqlite3.connect(db)) as source, closing(sqlite3.connect(snapshot)) as dst:
                source.backup(dst)
            assert a.request('addFavorite',anime_id=201)['ok']
            sync(a)
            sync(b)
            server.terminate()
            server.wait()
            assert a.request('addFavorite',anime_id=202)['ok']
            def restore():
                subprocess.run([sys.executable, Path(__file__).resolve().parents[1] /
                                'sync/deploy/restore.py', snapshot, root/'db'], check=True)
                with closing(sqlite3.connect(db)) as dst:
                    return dst.execute("SELECT epoch FROM sync_generation").fetchone()
            (root/'db').rename(root/'old')
            epoch = restore()
            (root/'db').rename(root/'first')
            assert epoch != restore()
            server=start()
            sync(a)
            sync(b)
            for c in [a,b]:
                for i,expected in [(1,True),(134,True),(201,False),(202,True)]:
                    assert c.request('isFavorite',anime_id=i)['value']==expected, i
            with closing(sqlite3.connect(root/'a/profiles.sqlite3')) as local:
                assert local.execute("SELECT v FROM sync_archive WHERE k='f:201'").fetchone()==('true',)
                assert not local.execute("SELECT 1 FROM sync_stage").fetchall()
            print('PASS two clients, paginated restore, archived prior data, pending edit')
        finally:
            for p,c in clients:
                c.close()
                stop(p)
            server.terminate()
            server.wait()
