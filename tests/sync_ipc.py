"""Two real Core processes. Run in a disposable, unlocked Secret Service session."""
import argparse
import json
from pathlib import Path
import secrets
import sqlite3
import tempfile
import threading
import time
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from ipc_regression import launch, stop

parser = argparse.ArgumentParser()
parser.add_argument('--build', default='out/Debug')
parser.add_argument('--url', default='http://127.0.0.1:18091')
args = parser.parse_args()
cache = (Path(args.build)/'CMakeCache.txt').read_text()
if 'ANIPARSER_SYNC_TEST:BOOL=ON' not in cache:
    parser.error('Build the test server with -DANIPARSER_SYNC_TEST=ON first')
root = Path(tempfile.mkdtemp(dir='out')).resolve()
secret = secrets.token_urlsafe(20)
email = secrets.token_hex(10)+'@example.com'
creds = dict(email=email, password=secret)
received = threading.Event()
release = threading.Event()
sent = []
offline = hold = legacy_server = False


class Relay(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        if offline:
            self.send_error(503)
            return
        body = self.rfile.read(int(self.headers['Content-Length']))
        headers = {k: v for k, v in self.headers.items()
                   if k.lower() in ('authorization', 'x-device', 'x-session', 'content-type')}
        req = urllib.request.Request(args.url+self.path, body, headers)
        try:
            res = urllib.request.urlopen(req, timeout=12)
        except urllib.error.HTTPError as error:
            res = error
        data = res.read()
        if legacy_server and self.path == '/api/ani/v2' and res.status == 200:
            payload = json.loads(data)
            payload.pop('alert_changes', None)
            data = json.dumps(payload).encode()
        if self.path == '/api/ani/v2' and res.status == 200 and json.loads(body).get('ops'):
            sent.append((json.loads(body)['ops'], json.loads(data)['ack']))
            if hold:
                received.set()
                release.wait(10)
                return
        self.send_response(res.status)
        self.end_headers()
        self.wfile.write(data)


relay = ThreadingHTTPServer(('127.0.0.1', 0), Relay)
threading.Thread(target=relay.serve_forever, daemon=True).start()
instances = {}
log = (root/'core.log').open('w')


def start(name):
    p, c = launch((Path(args.build)/'src/server/aniparser_server').resolve(),
                  root/(name+'.sock'), root/name, log, False,
                  {'ANIPARSER_SYNC_TEST_URL': 'http://127.0.0.1:'+str(relay.server_port)})
    c.socket.settimeout(20)
    instances[name] = (p, c)

    def call(method, **params):
        reply = c.request(method, **params)
        assert reply['ok'], (method, reply.get('error'), reply.get('status'))
        assert 'token' not in reply and 'session' not in reply.get('account', {})
        return reply
    return call


def play(core, time, episode='2'):
    core('updateAnimeSaveData', anime_id=7, time=time,
         episode=episode, player='Stream', dubber='Voice')


def progress(core):
    return core('getAnimeSaveData', anime_id=7)['save_data']


def sync(core, status='synced'):
    result = core('syncNow')['account']
    assert result['status'] == status, result['status']
    return result


try:
    (root/'a').mkdir()
    legacy = root/'a/history.json'
    original = json.dumps(dict(version=1, history=[dict(anime_id=7, player='P', dubber='D', time=4)]))
    legacy.write_text(original)
    (root/'a/settings.json').write_text(json.dumps({'version': 1, 'settings': {'player': {'opening': 'manual'}}}))
    a, b = start('a'), start('b')
    assert a('getAppSettings')['settings']['player']['opening'] == 'manual'
    assert progress(a)['time'] == 4 and legacy.read_text() == original
    for n in range(100, 240):
        a('addFavorite', anime_id=n)
    a('addFavorite', anime_id=7)
    a('addPlanned', anime_id=7)
    play(a, 50)
    a('updateAppSettings', settings={'player': {'speed': 1.5, 'bufferSeconds': 90}})
    a('importEpisodeAlerts', rule=dict(id=77, title='Guest', enabled=True, seen=['1'], latest='Local', time=10))
    assert a('register', **creds)['account']['status'] == 'synced'
    assert a('listEpisodeAlerts')['alerts'][0]['latest'] == 'Local'
    handle = 'viewer_'+secrets.token_hex(4)
    profile = dict(username=handle.upper(), display_name='Зритель', bio='Люблю аниме 🌙', avatar='', revision=0)
    saved = a('updateProfile', profile=profile)['account']['profile']
    assert saved['bio']==profile['bio']
    assert saved['username'] == handle and saved['revision'] == 1
    assert instances['a'][1].request('updateProfile', profile=profile)['status'] == 412
    b('addFavorite', anime_id=9)
    b('login', **creds)
    assert progress(b) == progress(a)
    assert b('getAccount')['account']['profile'] == saved
    assert instances['b'][1].request('updateProfile',profile={**saved,'avatar':'xxx'})['status'] == 400
    print('PASS profile sync, username normalization and stale update rejection')
    for n in (100, 163, 228, 239):
        assert b('isFavorite', anime_id=n)['value']
    assert [len(batch) for batch, ack in sent[:2]] == [64, 64]
    before = len(sent)
    sync(b)
    assert len(sent) == before  # applying a pull must never enqueue a push
    assert b('getStatus', anime_id=7)['status'] == 1
    assert b('isFavorite', anime_id=7)['value']
    settings = b('getAppSettings')['settings']['player']
    assert settings['speed'] == 1.5 and settings['bufferSeconds'] == 50
    sub = a('subscribeSync')
    assert sync(a)['library_revision'] > sub['account']['library_revision']
    instances['a'][1].event(sub['id'], 'sync.updated')
    a('unsubscribeSync', target_id=sub['id'])
    assert a('isFavorite', anime_id=9)['value']
    print('PASS migration, merge, subscription, playback, favorites, settings')
    assert b('listEpisodeAlerts')['alerts'][0]['id'] == 77
    assert 'latest' not in b('listEpisodeAlerts')['alerts'][0]
    a('setEpisodeAlert', rule=dict(id=77, enabled=False))
    sync(a)
    sync(b)
    rule = dict(id=42, title='Test', enabled=True, player='Kodik', dub='Voice', seen=['1'], latest='Local', time=10)
    legacy_server = True
    sync(a, 'offline')  # incomplete v2 response must not be acknowledged
    legacy_server = False
    a('importEpisodeAlerts', rule=rule)
    a('addFavorite', anime_id=42)
    sync(a)
    sync(b)
    assert b('isFavorite', anime_id=42)['value']
    item, = b('listEpisodeAlerts')['alerts']
    assert item['id'] == 42 and item['dub'] == 'Voice' and item['player'] == 'Kodik'
    assert 'latest' not in item and 'seen' not in item
    assert a('listEpisodeAlerts')['alerts'][0]['latest'] == 'Local'
    b('setEpisodeAlert', rule=dict(id=42, enabled=False))
    sync(b)
    sync(a)
    assert a('listEpisodeAlerts')['alerts'] == []
    print('PASS episode alert sync, device-local delivery and removal')
    offline = True
    b('addCompleted', anime_id=7)
    play(b, 61)
    sync(b, 'offline')
    offline = False
    play(a, 110)
    sync(a)
    sync(b)
    assert progress(b)['time'] == 110
    play(b, 10)
    sync(b)
    sync(a)
    assert progress(a)['time'] == 10 and a('getStatus', anime_id=7)['status'] == 3
    a('removeFavorite', anime_id=7)
    a('removeAnimeSaveData', anime_id=7)
    sync(a)
    sync(b)
    assert not b('isFavorite', anime_id=7)['value'] and progress(b) is None
    print('PASS offline retry, stale progress, rewind, exclusive status, tombstones')
    hold = True
    play(a, 90, '3')
    p, c = instances.pop('a')
    c.socket.sendall(b'{"id":999,"method":"syncNow"}\n')
    assert received.wait(12)
    p.kill()
    p.wait()
    c.close()
    hold = False
    release.set()
    a = start('a')
    sync(a)
    assert sent[-1] == sent[-2]
    assert a('getAccount')['account']['profile'] == saved
    sync(b)
    assert progress(b)['episode'] == '3'
    print('PASS crash after server commit, identical operation and revision on replay')
    other = dict(email=secrets.token_hex(10)+'@example.com', password=secret)
    assert b('logout')['account']['revocation_confirmed']
    time.sleep(3.1)  # PocketBase limits password logins to two per three seconds.
    b('register', **other)
    assert b('getAccount')['account']['profile'] == {}
    assert instances['b'][1].request('updateProfile',profile=profile)['status'] == 409
    assert progress(b) is None and not b('isFavorite', anime_id=9)['value']
    play(b, 999)
    sync(b)
    sync(a)
    assert progress(a)['time'] == 90
    b('logout')
    b('login', **creds)
    assert progress(b)['time'] == 90
    devices = sync(a)['devices']
    device = next(d for d in devices if not d['current'])
    a('revokeDevice', device=device['id'])
    sync(b, 'expired')
    b('logout')
    time.sleep(3.2)
    b('login', **creds)
    active = next(d['id'] for d in sync(b)['devices'] if d['current'])
    offline = True
    local = b('logout')['account']
    assert not local['signed_in'] and local['revocation_confirmed'] is False
    offline = False
    assert active in [d['id'] for d in sync(a)['devices']]
    a('revokeDevice', device=active)
    print('PASS local logout reports unconfirmed remote revocation')
    time.sleep(3.2)
    b('login', **creds)
    delete = lambda **fields: instances['a'][1].request('deleteAccount', **fields)
    # The public proxy shares its login budget with deletion (12/min).
    if args.url.startswith('https:'):
        time.sleep(20)
    assert not delete(**creds)['ok']
    assert not delete(**other, confirm=True)['ok']
    assert not delete(email=email, password='wrong-password', confirm=True)['ok']
    offline = True
    assert not delete(**creds, confirm=True)['ok']
    assert a('getAccount')['account']['signed_in']
    offline = False
    assert progress(a)['time'] == 90
    gone = a('deleteAccount', **creds, confirm=True)['account']
    assert not gone['signed_in'] and not gone.get('cleanup_failed')
    sync(b, 'expired')
    b('logout')
    with sqlite3.connect(root/'a'/'profiles.sqlite3') as db:
        for table in ('profiles', 'profile_cache', 'records', 'outbox'):
            assert not db.execute(f"SELECT 1 FROM {table} WHERE u NOT IN ('guest','device')").fetchone()
    assert progress(a)['time'] == 50
    assert not instances['a'][1].request('login', **creds)['ok']
    time.sleep(4)
    b('login', **other)
    assert progress(b)['time'] == 999
    if args.url.startswith('https:'):
        time.sleep(15)
    b('deleteAccount', **other, confirm=True)
    print('PASS permanent deletion, offline and bad proof rejection, guest and other account preserved')
    assert secret not in (root/'core.log').read_text()
    for name in ('a', 'b'):
        with sqlite3.connect(root/name/'profiles.sqlite3') as db:
            assert db.execute('pragma integrity_check').fetchone()[0] == 'ok'
    print('PASS profile switch, cross-account isolation, revocation, redaction')
finally:
    release.set()
    for p, c in instances.values():
        c.close()
        stop(p)
    relay.shutdown()
    log.close()
