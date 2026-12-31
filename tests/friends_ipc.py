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
        if res.get('status')==0 and (action in ('list','preview','inbox','read','read_all','thank','revoke','create') or status>=400):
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
    if base.startswith('http://127.0.0.1:'):
        token=secrets.token_urlsafe(100)
        a('push_register',400,push_token='invalid')
        assert token not in str(a('push_register',push_token=token))
        a('push_unregister')
        a('push_register',push_token=token)
    shared=a('create_shared')['url']
    shared_code=shared.split('#')[1]
    assert a('list_shared')['url']==shared and a('list_shared')['expires']==0
    assert 'url' not in a('list') and 'url' not in b('list_shared')
    b('request',code=shared_code)
    b('request',409,code=shared_code)
    assert c('preview',code=shared_code)['display_name']=='Alice'
    c('request',code=shared_code)
    assert a('list_shared')['url']==shared
    assert len(a('inbox')['notifications'])==2
    new_shared=a('create_shared')['url']
    assert shared!=new_shared
    b('preview',410,code=shared_code)
    links=a('list_shared')['people']
    assert len(links)==2 and all(p['state']=='incoming' for p in links)
    a('accept',relation=links[0]['relation'])
    a('decline',relation=links[1]['relation'])
    assert len(a('list')['people'])==1
    a('remove',relation=links[0]['relation'])
    a('revoke')
    c('request',410,code=new_shared.split('#')[1])
    assert 'url' not in a('list_shared')
    print('PASS shared invite, owner recovery, unique applicants, rotation, independent approval, revocation')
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
    assert instances[0][1].request('getAccount')['account']['unread_notifications']==1
    request=a('inbox')['notifications'][0]
    assert request['kind']=='request' and request['unread']
    assert not c('read',seq=request['seq'])['notifications']
    assert a('inbox')['unread_notifications']==1
    if base.startswith('http://127.0.0.1:'):
        p,other=launch(binary,root/'second.sock',root/'second',log,False,{'ANIPARSER_SYNC_TEST_URL':base})
        other.socket.settimeout(20)
        instances.append((p,other))
        assert other.request('login',**creds[0][1])['account']['unread_notifications']==1
    assert a('read',seq=request['seq'])['unread_notifications']==0
    if base.startswith('http://127.0.0.1:'):
        assert other.request('syncNow')['account']['unread_notifications']==0
        assert other.request('logout')['ok']
        print('PASS read state on second device')
    assert instances[0][1].request('getAccount')['account']['unread_notifications']==0
    entry=a('list')['people'][0]
    assert entry['state']=='incoming' and entry['display_name']=='Борис'
    peer=dict(profile_id=entry['profile_id'])
    assert set(b('privacy')['privacy'].values())=={'friends'}
    assert a('profile',**peer)['lists']=={}
    assert 'activity' not in a('profile',**peer)
    a('profile_list',403,section='favorites',**peer)
    b('heart',400,liked=True,**peer)
    b('set_privacy',400,section='unknown',visibility='all')
    b('set_privacy',400,section='activity',visibility='unknown')
    for method,aid in [('addFavorite',33),('addPlanned',34),('addWatched',35),('addCompleted',36),('addDropped',37),('addHistory',38)]:
        assert instances[1][1].request(method,anime_id=aid)['ok']
    assert instances[1][1].request('syncNow')['account']['status']=='synced'
    b('presence',online=True,anime_id=33,title='Серия')
    b('set_privacy',section='favorites',visibility='all')
    assert c('profile',**peer)['lists']=={'favorites':1}
    assert c('profile_list',section='favorites',**peer)['ids']==[33]
    c('profile_list',403,section='history',**peer)
    for _ in range(2):
        assert a('heart',liked=True,**peer)['hearts']==1
    assert b('list')['hearts']==1
    assert c('heart',liked=True,**peer)['hearts']==2
    assert not c('heart',liked=False,**peer)['liked']
    assert a('profile',**peer)['liked']
    assert a('heart',liked=False,**peer)['hearts']==0
    assert b('list')['people'][0]['state']=='outgoing'
    relation=dict(relation=entry['relation'])
    anime=dict(anime_id=123,title='Тест')
    b('accept',404,**relation)
    b('recommend',404,**relation,**anime)
    c('accept',404,**relation)
    a('decline',**relation)
    assert not a('inbox')['notifications']
    assert not b('list')['people']
    b('request',code=link(a))
    b('cancel',relation=b('list')['people'][0]['relation'])
    assert not a('list')['people']
    b('request',code=link(a))
    relation=dict(relation=a('list')['people'][0]['relation'])
    a('accept',**relation)
    assert b('list')['people'][0]['state']=='friend'
    assert a('profile',**peer)['activity']=={'anime_id':33,'title':'Серия'}
    for aid,key in enumerate(['favorites','planned','watching','completed','dropped','history'],33):
        assert a('profile_list',section=key,**peer)['ids']==[aid],key
    b('set_privacy',section='completed',visibility='none')
    a('profile_list',403,section='completed',**peer)
    assert 'completed' not in a('profile',**peer)['lists']
    b('set_privacy',section='activity',visibility='all')
    assert c('profile',**peer)['activity']['anime_id']==33
    b('presence',online=False)
    assert c('profile',**peer)['activity'] is None
    b('set_privacy',section='activity',visibility='none')
    assert 'activity' not in a('profile',**peer)
    print('PASS list permissions, activity, profile hearts and isolation')
    accepted=b('inbox')['notifications'][0]
    assert accepted['kind']=='accepted' and accepted['unread']
    assert not a('inbox')['notifications']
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
    recommendation=a('inbox')['notifications'][0]
    assert recommendation['kind']=='recommend' and recommendation['anime_id']==123
    a('thank',**token)
    a('thank',**token)
    inbox=b('read_all',seq=accepted['seq'])
    assert inbox['unread_notifications']==1
    assert [n['kind'] for n in inbox['notifications']]==['thanks','accepted']
    assert not inbox['notifications'][1]['unread']
    assert not b('read_all',seq=inbox['notifications'][0]['seq'])['unread_notifications']
    assert not c('inbox')['notifications']
    print('PASS all four notification types, isolation, duplicate thanks, read cursor and badge')
    assert b('list')['suggestions'][0]['thanked']
    a('dismiss',**token)
    b('recommend',**relation,**anime)
    a('remove',**relation)
    assert not a('inbox')['notifications'] and not b('inbox')['notifications']
    assert not b('list')['suggestions'] and not b('list')['people']
    assert a('profile',**peer)['state']=='none'
    a('profile_list',403,section='planned',**peer)
    a('request_profile',**peer)
    a('request_profile',409,**peer)
    assert b('list')['people'][0]['state']=='incoming'
    b('accept',relation=b('list')['people'][0]['relation'])
    assert a('profile',**peer)['state']=='friend'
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
