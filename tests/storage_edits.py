"""Regression cases for windowed collection edits, SQLite rollback and cleanup."""
import argparse
from contextlib import contextmanager, closing
import json
from pathlib import Path
import sqlite3
import statistics
import tempfile
import time

from ipc_regression import launch, stop


@contextmanager
def core(root):
    with (root / 'server.log').open('a') as log:
        proc, client = launch(binary, root / 'ipc.sock', root / 'data', log, True)
        try:
            yield client
        finally:
            client.close()
            stop(proc)


def edit(client, method, ident):
    reply = client.request(method, anime_id=ident)
    assert reply['ok'], reply


def window(root, n):
    with core(root):
        pass
    with closing(sqlite3.connect(root / 'data/profiles.sqlite3')) as db:
        with db:
            db.executemany("INSERT INTO records(u,k,v,rev) VALUES('guest',?,?,?)",
                           ((f'{field}:{i}', value, i)
                            for field, value in [('h', 'true'), ('f', 'true'), ('s', '0')]
                            for i in range(1, n + 1)))
        with core(root) as c:
            for action in ('removeHistory', 'removeFavorite', 'removePlanned'):
                edit(c, action, n)
            # Exercise both a full front insertion and a status move.
            for action in ('addHistory', 'addFavorite', 'addPlanned'):
                edit(c, action, n + 1)
                edit(c, action, n + 2)
            edit(c, 'addCompleted', n - 1)
        with core(root) as c:
            edit(c, 'addFavorite', n + 3)
            assert c.request('getStatus', anime_id=n - 1)['status'] == 3
        expected = sorted((f'{k}:{n}', n) for k in 'hfs')
        for table, rev in [('records', 'rev'), ('outbox', 'base')]:
            deleted = db.execute(f"SELECT k,{rev} FROM {table} WHERE v='null' ORDER BY k").fetchall()
            assert deleted == expected, (n, table, deleted)
        assert db.execute("SELECT COUNT(*) FROM records WHERE v!='null'").fetchone()[0] == 3*n+4
    print('PASS only explicit tombstones, size', n)


def progress(root, n):
    with core(root):
        pass
    with closing(sqlite3.connect(root / 'data/profiles.sqlite3')) as db:
        with db:
            db.executemany("INSERT INTO records(u,k,v,rev) VALUES('guest',?,?,?)",
                           ((f'p:{i}', json.dumps(dict(anime_id=i, player='test',
                             dubber='test', episode='1', time=123)), i)
                            for i in range(1, n + 1)))
        with core(root) as c:
            samples = []
            for i in range(31):
                start = time.monotonic()
                edit(c, 'addFavorite', i+1)
                samples.append(1000 * (time.monotonic() - start))
            print(f'IPC addFavorite, progress={n}, p50={statistics.median(samples):.3f} ms, '
                  f'p95={sorted(samples)[29]:.3f} ms')
            if n:
                # A canary that would fail any full-state JSON scan after load.
                with db:
                    db.execute("UPDATE records SET v='invalid' WHERE k='p:1'")
                edit(c, 'addFavorite', 123)
                assert db.execute("SELECT v FROM records WHERE k='p:1'").fetchone() == ('invalid',)
                assert c.request('getAnimeSaveData', anime_id=1)['save_data']['time'] == 123
            db.execute("CREATE TRIGGER stop_write BEFORE INSERT ON outbox "
                       "BEGIN SELECT RAISE(FAIL,'test rollback'); END")
            assert not c.request('addFavorite', anime_id=999)['ok']
            assert not c.request('isFavorite', anime_id=999)['value']
            assert not db.execute("SELECT 1 FROM records WHERE k='f:999'").fetchone()
            assert not db.execute("SELECT 1 FROM outbox WHERE k LIKE 'p:%'").fetchone()
    print('PASS no unrelated progress reads/writes, rollback')



def interrupted_removals(root):
    data = root / 'data'
    folder = data / 'downloads' / 'Title' / 'Player' / 'Dubbing'
    folder.mkdir(parents=True)
    file = folder / 'Title-Player-Dubbing-1.mp4'
    staged = Path(str(file) + '.deleting')
    verified = Path(str(file) + '.verified')
    unrelated = folder / 'unrelated.mp4.deleting'
    unrelated.write_bytes(b'preserve')
    selection = ['Player', 'Dubbing', '1']
    metadata = data / 'offline-anime-1.json'
    journal = data / 'offline-removal.json'
    intent = json.dumps(dict(version=1, anime_id=1, title='Title', selection=selection))
    record = dict(version=1, anime={'anime_id': 1, 'title': 'Title'},
                  download_title='Title', episodes=[selection], watched=[])
    # Death between staging and metadata commit. Recovery must run before
    # listDownloads, which also handles pre-journal versions of the app.
    metadata.write_text(json.dumps(record))
    journal.write_text(intent)
    staged.write_bytes(b'episode')
    verified.write_text('1')
    with core(root) as c:
        assert file.read_bytes() == b'episode' and not journal.exists()
        assert verified.exists() and not staged.exists()
        assert c.request('listDownloads')['files'][0]['path'] == str(file)
        assert c.request('removeDownload', anime_id=1, path=str(file))['ok']
        assert not any(p.exists() for p in (journal, file, staged, verified, metadata))
    # Death after metadata commit, with or without other episodes.
    for keep_record in (True, False):
        if keep_record:
            record['episodes'] = [['Player', 'Dubbing', '2']]
            metadata.write_text(json.dumps(record))
        else:
            metadata.unlink()
        staged.write_bytes(b'old')
        journal.write_text(intent)
        verified.write_text('1')
        with core(root):
            assert not any(p.exists() for p in (journal, file, staged, verified))
            assert metadata.exists() == keep_record
    # Do not follow a symlink or remove an unrelated object on error.
    # A subsequent restart must be able to finish the interrupted cleanup.
    staged.symlink_to(unrelated)
    journal.write_text(intent)
    with core(root):
        assert staged.is_symlink() and journal.exists()
    staged.unlink()
    staged.write_bytes(b'retry')
    with core(root):
        assert not staged.exists() and not journal.exists()
        assert unrelated.read_bytes() == b'preserve'
    print('PASS interrupted removal before and after commit, retry and isolation')



def two_devices(root, build, server):
    """Run only with an isolated Secret Service and the local test build."""
    import secrets
    import socket
    import subprocess
    from urllib.request import urlopen

    assert 'ANIPARSER_SYNC_TEST:BOOL=ON' in (build / 'CMakeCache.txt').read_text()
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        endpoint = f'127.0.0.1:{sock.getsockname()[1]}'
    url = f'http://{endpoint}'
    with (root / 'server.log').open('w') as log:
        proc = subprocess.Popen([server.resolve(), 'serve', '--dir=' + str(root / 'db'),
                                 '--http=' + endpoint], stdout=log, stderr=log)
        clients = []
        try:
            for _ in range(100):
                assert proc.poll() is None
                try:
                    urlopen(url + '/api/health', timeout=1).close()
                    break
                except OSError:
                    time.sleep(.05)
            else:
                raise TimeoutError('disposable server startup')
            for name in ('a', 'b'):
                clients.append(launch(build / 'src/server/aniparser_server', root / (name + '.sock'),
                                      root / name, log, False, {'ANIPARSER_SYNC_TEST_URL': url}))
                clients[-1][1].socket.settimeout(20)
            a, b = [c for _, c in clients]
            credentials = dict(email='window@example.com', password=secrets.token_urlsafe(16))
            assert a.request('register', **credentials)['ok']
            assert b.request('login', **credentials)['ok']
            with closing(sqlite3.connect(root / 'db/data.db')) as db:
                owner, = db.execute("SELECT id FROM users WHERE email=?", (credentials['email'],)).fetchone()
                with db:
                    db.executemany("INSERT INTO entries(owner,k,data) VALUES(?,?,'true')",
                                   ((owner, f'h:{i}') for i in range(1, 1002)))
                for c in (a, b):
                    assert c.request('syncNow')['account']['status'] == 'synced'
                edit(a, 'removeHistory', 1001)
                edit(a, 'addFavorite', 123)
                for c in (a, b):
                    assert c.request('syncNow')['account']['status'] == 'synced'
                assert db.execute("SELECT k FROM entries WHERE data='null'").fetchall() == [('h:1001',)]
                with closing(sqlite3.connect(root / 'b/profiles.sqlite3')) as local:
                    assert local.execute("SELECT v FROM records WHERE k='h:1'").fetchone() == ('true',)
                    assert local.execute("SELECT v FROM records WHERE k='h:1001'").fetchone() == ('null',)
            print('PASS two real clients, one visible deletion, preserved overflow')
        finally:
            for p, c in clients:
                c.close()
                stop(p)
            proc.terminate()
            proc.wait(timeout=10)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--build', default='out/Debug')
    parser.add_argument('--server', type=Path, help='optional local PocketBase binary')
    args = parser.parse_args()
    build = Path(args.build).resolve()
    binary = build / 'tests/aniparser_checks'
    for n in (999, 1000, 1001, 2001):
        with tempfile.TemporaryDirectory() as d:
            window(Path(d), n)
    for n in (0, 1000, 10000):
        with tempfile.TemporaryDirectory() as d:
            progress(Path(d), n)
    with tempfile.TemporaryDirectory() as d:
        interrupted_removals(Path(d))
    if args.server:
        with tempfile.TemporaryDirectory() as d:
            two_devices(Path(d), build, args.server)
