"""PocketBase + disposable SMTP and OAuth endpoints. No external traffic."""
from email import policy
from email.parser import BytesParser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import queue
import re
import secrets
from socketserver import ThreadingTCPServer, StreamRequestHandler
import subprocess
import tempfile
import threading
import time
import urllib.parse
import urllib.request

messages = queue.Queue()


class Mail(StreamRequestHandler):
    def handle(self):
        self.wfile.write(b'220 localhost ESMTP\r\n')
        while line := self.rfile.readline():
            verb = line.split()[0].upper()
            if verb == b'QUIT':
                self.wfile.write(b'221 Bye\r\n')
                return
            if verb == b'DATA':
                self.wfile.write(b'354 Send\r\n')
                lines = []
                while (data := self.rfile.readline()) not in (b'.\r\n', b''):
                    lines.append(data)
                messages.put(BytesParser(policy=policy.default).parsebytes(b''.join(lines)))
            self.wfile.write(b'250 OK\r\n')


class OAuth(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def send(self, body):
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.end_headers()
        self.wfile.write(json.dumps(body).encode())

    def do_POST(self):
        form = urllib.parse.parse_qs(self.rfile.read(int(self.headers['Content-Length'])).decode())
        assert len(form['code_verifier'][0]) >= 43
        assert form['redirect_uri'] == ['https://sync.example.org/oauth/callback']
        self.send({'access_token': 'fixture-only', 'token_type': 'Bearer'})

    def do_GET(self):
        if self.path == '/github/emails':
            self.send([dict(email='github@example.com', primary=True, verified=True)])
        elif self.path == '/github':
            self.send(dict(id=207, name='Github'))
        else:
            self.send(dict(sub='12345', email='google@example.com', email_verified=True, name='Google'))


def post(path, body, headers=None):
    req = urllib.request.Request(base + path, json.dumps(body).encode(),
                                 {'Content-Type': 'application/json', **(headers or {})})
    with urllib.request.urlopen(req, timeout=8) as response:
        return json.loads(response.read() or b'{}')


def mail_token(action):
    message = messages.get(timeout=8)
    assert str(message['To']) == address
    content = message.get_body(preferencelist=('html',)).get_content()
    return re.search('/auth/confirm-'+action+r'/([A-Za-z0-9._-]+)', content).group(1)


with ThreadingTCPServer(('127.0.0.1', 0), Mail) as mail, ThreadingHTTPServer(('127.0.0.1', 0), OAuth) as oauth:
    for service in (mail, oauth):
        threading.Thread(target=service.serve_forever, daemon=True).start()
    host = 'http://127.0.0.1:'+str(oauth.server_port)
    config = dict(origin='https://sync.example.org', sender='accounts@example.org',
                  smtp=dict(enabled=True, host='127.0.0.1', port=mail.server_address[1], tls=False, authMethod='PLAIN'),
                  oauth=[dict(name=p, clientId='fixture', clientSecret='fixture-only',
                              tokenURL=host+'/token', userInfoURL=host+'/'+p) for p in ['google', 'github']])
    root = Path(tempfile.mkdtemp(dir='out')).resolve()
    (root/'providers.json').write_text(json.dumps(config))
    base = 'http://127.0.0.1:18094/api/'
    users = 'collections/users/'
    with (root/'server.log').open('w') as log:
        proc = subprocess.Popen([os.environ.get('ANI_SERVER','out/server'), 'serve', '--dir='+str(root/'db'), '--http=127.0.0.1:18094'],
                                stdout=log, stderr=log, env={**os.environ, 'CREDENTIALS_DIRECTORY': str(root)})
        try:
            for i in range(50):
                assert proc.poll() is None, root
                try:
                    options = post('ani/providers', {})
                    break
                except urllib.error.URLError:
                    time.sleep(.1)
            assert options['smtp'] and set(options['providers']) == {'github', 'google'}
            address = 'viewer@example.com'
            pw = secrets.token_urlsafe(16)
            post(users+'records', dict(email=address, password=pw, passwordConfirm=pw))
            post(users+'request-verification', dict(email=address))
            post(users+'confirm-verification', dict(token=mail_token('verification')))
            post(users+'request-password-reset', dict(email=address))
            new = secrets.token_urlsafe(16)
            post(users+'confirm-password-reset', dict(token=mail_token('password-reset'), password=new, passwordConfirm=new))
            result = post(users+'auth-with-password', dict(identity=address, password=new))
            assert result['record']['verified']
            print('PASS SMTP delivery, verification, reset and login with new password')
            time.sleep(3.1)
            for provider in options['providers']:
                start = post('ani/providers', {'provider':provider})
                params = urllib.parse.parse_qs(urllib.parse.urlsplit(start['url']).query)
                assert params['state'] == [start['state']] and params['code_challenge_method'] == ['S256']
                result = post(users+'auth-with-oauth2', dict(code='fixture', provider=provider,
                              redirectURL=start['redirectURL'], codeVerifier=start['codeVerifier']))
                assert result['record']['email'] == provider+'@example.com'
                assert set(result['meta']) == {'session'}
                assert post('ani/v1', {}, {'Authorization':result['token'], 'X-Session':result['meta']['session']})['verified']
                print('PASS', provider, 'fixture OAuth exchange, provision and device session')
            if os.environ.get('ANI_TEST_CORE'):
                from ipc_regression import launch, stop
                time.sleep(3.1)
                core, client = launch((Path(os.environ.get('ANI_BUILD','out/Debug'))/'src/server/aniparser_server').resolve(),
                                      root/'ipc.sock', root/'client', log, False,
                                      {'ANIPARSER_SYNC_TEST_URL': base[:-5]})
                try:
                    start = client.request('beginOAuth', provider='google')['account']
                    assert set(start) == {'url'}
                    state = urllib.parse.parse_qs(urllib.parse.urlsplit(start['url']).query)['state'][0]
                    assert not client.request('finishOAuth', code='fixture', state='wrong')['ok']
                    done = client.request('finishOAuth', code='fixture', state=state)
                    assert done['ok'] and done['account']['status'] == 'synced'
                    start=client.request('beginOAuth',provider='google',for_deletion=True)['account']
                    ds=urllib.parse.parse_qs(urllib.parse.urlsplit(start['url']).query)['state'][0]
                    params=dict(email='google@example.com',confirm=True,code='fixture')
                    assert not client.request('deleteAccount',state='wrong',**params)['ok']
                    done=client.request('deleteAccount',state=ds,**params)
                    assert done['ok'] and not done['account']['signed_in'],done.get('status')
                    assert not client.request('deleteAccount',state=ds,**params)['ok']
                    print('PASS linked OAuth deletion and incorrect state rejection')
                    assert client.request('logout')['ok']
                    assert not client.request('finishOAuth', code='fixture', state=state)['ok']
                    print('PASS Core OAuth, invalid state and replay rejection')
                finally:
                    client.close()
                    stop(core)
        finally:
            proc.terminate()
            proc.wait(timeout=10)
