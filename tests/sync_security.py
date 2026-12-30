"""Black-box ownership and transaction checks. Use disposable accounts only."""
import json
import secrets
import sys
import urllib.error
import urllib.request

base = sys.argv[1]
users = '/api/collections/users/'


def call(path, body=None, headers=None, status=200):
    req = urllib.request.Request(base + path,
                                 None if body is None else json.dumps(body).encode(),
                                 {'Content-Type': 'application/json', **(headers or {})})
    try:
        res = urllib.request.urlopen(req, timeout=12)
    except urllib.error.HTTPError as error:
        res = error
    assert res.status == status, (path, res.status, status)
    return json.load(res) if status == 200 else None


def account():
    email = secrets.token_hex(10)+'@example.com'
    password = secrets.token_urlsafe(24)
    call(users+'records', dict(email=email, password=password, passwordConfirm=password))
    j = call(users+'auth-with-password', dict(identity=email, password=password))
    return j['record']['id'], {'Authorization': j['token'], 'X-Session': j['meta']['session']}


a, ha = account()
b, hb = account()
path = '/api/ani/v1'
op = dict(id=secrets.token_hex(16), key='f:8', value=True, base=0)
first = call(path, dict(ops=[op]), ha)
assert first['changes'] == first['ack']
device = first['devices'][0]['id']
call(path, dict(ops=[op]), {**hb, 'X-Session': ha['X-Session']}, 401)
assert not call(path, dict(owner=a, revoke=device, cursor=0), hb)['changes']
assert call(path, dict(ops=[op], owner=a), hb)['ack'] != first['ack']
assert call(path, {}, ha)['changes'] == first['changes']
bad = dict(op, id=secrets.token_hex(16), key='f:3')
call(path, dict(ops=[bad, dict(bad, key='bad')]), ha, 400)
assert call(path, {}, ha)['changes'] == first['changes']
call(path, {}, {}, 401)
if base.startswith('https:'):
    call(users+'records/'+a, None, hb, 404)
    call('/api/collections/_superusers/records', None, hb, 404)
for h in (ha, hb):
    call(path, {'revoke': 'self'}, h)
    call(path, {}, h, 401)
print('PASS ownership, swapped session, forged owner/revoke, atomic rejection and logout')
