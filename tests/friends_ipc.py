"""Run inside a disposable Secret Service, using a test-enabled Core binary."""
from ipc_regression import launch, stop
from pathlib import Path
import os, secrets, tempfile, time

base=os.environ.get('ANI_FRIENDS_URL','http://127.0.0.1:18095')
root=Path(tempfile.mkdtemp(dir='out')).resolve()
build=Path(os.environ.get('ANI_BUILD','out/ChecksSan')).resolve()
binary=build/'src/server/aniparser_server'
assert 'ANIPARSER_SYNC_TEST:BOOL=ON' in (build/'CMakeCache.txt').read_text()
instances=[]
creds=[]
log=(root/'test.log').open('w')

def start(name):
    p,c=launch(binary,root/(name+'.sock'),root/name,log,False,{'ANIPARSER_SYNC_TEST_URL':base})
    c.socket.settimeout(20)
    instances.append((p,c))
    fields=dict(email=secrets.token_hex(10)+'@example.com',password=secrets.token_urlsafe(20))
    for pause in (5, 15, 60, None):
        result=c.request('register',**fields)
        if result['ok']:
            break
        if result.get('status') in (0,429):
            time.sleep(3)
            if c.request('login',**fields)['ok']:
                break
        assert result.get('status') in (0,429) and pause, ('registration', result.get('status'))
        time.sleep(pause)
    creds.append((c,fields))
    profile=dict(username='test_'+secrets.token_hex(6),display_name=name,avatar='',revision=0)
    assert c.request('updateProfile',profile=profile)['ok']
    def call(action,status=200,**body):
        res=c.request('friends',action=action,**body)
        if res.get('status')==0 and (action in ('list','preview') or status==410):
            time.sleep(2)
            res=c.request('friends',action=action,**body)
        assert (res['ok'] and status==200) or (not res['ok'] and res.get('status')==status),(action,res.get('status'),status)
        if res['ok']:
            assert not ({'email','token','session','owner'} & set(res['account']))
            return res['account']
    return call

def link(a):
    url=a('create')['url']
    assert url.startswith('https://aniparser.site/invite/#')
    return url.split('#')[1]

try:
    a,b=start('Alice'),start('Борис')
    time.sleep(3.2)
    c=start('Света')
    code=link(a)
    a('preview',400,code=code)
    assert b('preview',code=code)['display_name']=='Alice'
    assert not a('list')['people']
    a('revoke')
    b('request',410,code=code)
    new=link(a)
    code=link(a)
    b('preview',410,code=new)
    b('request',code=code)
    c('request',410,code=code)
    assert instances[0][1].request('syncNow')['account']['friend_requests']==1
    entry=a('list')['people'][0]
    assert entry['state']=='incoming' and entry['display_name']=='Борис'
    assert b('list')['people'][0]['state']=='outgoing'
    relation=dict(relation=entry['relation'])
    anime=dict(anime_id=123,title='Тест')
    b('accept',404,**relation)
    b('recommend',404,**relation,**anime)
    c('accept',404,**relation)
    a('decline',**relation)
    assert not b('list')['people']
    b('request',code=link(a))
    b('cancel',relation=b('list')['people'][0]['relation'])
    assert not a('list')['people']
    b('request',code=link(a))
    relation=dict(relation=a('list')['people'][0]['relation'])
    a('accept',**relation)
    assert b('list')['people'][0]['state']=='friend'
    b('request',409,code=link(a))
    c('remove',404,**relation)
    c('recommend',404,**relation,**anime)
    b('recommend',**relation,**anime)
    b('recommend',409,**relation,**anime)
    item=a('list')['suggestions'][0]
    assert item['title']=='Тест' and not item['mine']
    assert not c('list')['suggestions']
    token=dict(suggestion=item['suggestion'])
    c('dismiss',404,**token)
    b('thank',404,**token)
    a('thank',**token)
    assert b('list')['suggestions'][0]['thanked']
    a('dismiss',**token)
    b('recommend',**relation,**anime)
    a('remove',**relation)
    assert not b('list')['suggestions'] and not b('list')['people']
    b('request',code=link(a))
    a('accept',relation=b('list')['people'][0]['relation'])
    print('PASS preview, rotation, single use, consent, decline, cancel, unfriend, recommendations, thanks and isolation')
    client,fields=creds.pop(0)
    assert client.request('deleteAccount',confirm=True,**fields)['ok']
    assert not b('list')['people']
    print('PASS account deletion clears friendship')
finally:
    for client,fields in creds:
        if not client.request('deleteAccount',confirm=True,**fields)['ok']:
            time.sleep(7)
            assert client.request('deleteAccount',confirm=True,**fields)['ok']
    for p,c in instances:
        c.close()
        stop(p)
    log.close()
