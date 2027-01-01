"""Black-box ownership and transaction checks. Use disposable accounts only."""
import base64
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
path = '/api/ani/v2'
# 2x2 JPEG with a marker after the end of the image.
avatar = "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAMCAgICAgMCAgIDAwMDBAYEBAQEBAgGBgUGCQgKCgkICQkKDA8MCgsOCwkJDRENDg8QEBEQCgwSExIQEw8QEBD/wAALCAACAAIBAREA/8QAFAABAAAAAAAAAAAAAAAAAAAACf/EABQQAQAAAAAAAAAAAAAAAAAAAAD/2gAIAQEAAD8AKp//2XByaXZhdGUtbWV0YWRhdGE="
profile = dict(owner=b, username='u_'+secrets.token_hex(7), display_name='Viewer', avatar=avatar, revision=0)
endpoint = '/api/ani/profile'
call(endpoint, profile, {**hb, 'X-Session': ha['X-Session']}, 401)
saved = call(endpoint, profile, ha)
pixels = base64.b64decode(saved['avatar'], validate=True)
assert pixels.startswith(b'\xff\xd8') and b'private-metadata' not in pixels
assert call(path, {}, ha)['profile'] == saved
assert not call(path, dict(owner=a), hb).get('profile')
assert call(endpoint, dict(profile, revision=1, avatar=''), ha)['avatar'] == ''
print('PASS avatar upload, metadata removal, owner isolation and removal')
op = dict(id=secrets.token_hex(16), key='f:8', value=True, base=0)
call('/api/ani/v1',dict(ops=[op]),ha,426)
epoch = call(path,{},ha)['epoch']
assert not call(path,{},ha)['changes']
stream = secrets.token_hex(16)
packet = dict(epoch=epoch,stream=stream,sequence=1,ops=[op])
first = call(path, packet, ha)
assert call(path,packet,ha)['ack']==first['ack']
call(path,dict(packet,sequence=3),ha,409)
call(path,dict(packet,ops=[dict(op,key='f:99')]),ha,409)
assert first['changes'] == first['ack']
device = first['devices'][0]['id']
call(path, dict(ops=[op]), {**hb, 'X-Session': ha['X-Session']}, 401)
assert not call(path, dict(owner=a, revoke=device, cursor=0), hb)['changes']
assert call(path, dict(packet, owner=a), hb)['ack'] != first['ack']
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
