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
    profile=dict(username='test_'+secrets.token_hex(6),display_name=name,bio='О себе: '+name,avatar='',revision=0)
    assert c.request('updateProfile',profile=profile)['ok']
    def call(action,status=200,**body):
        res=c.request('friends',action=action,**body)
        if res.get('status')==0 and (action in ('list','profile','inbox','read','read_all','thank') or status>=400):
            time.sleep(2)
            res=c.request('friends',action=action,**body)
        assert (res['ok'] and status==200) or (not res['ok'] and res.get('status')==status),(action,res.get('status'),status)
        if res['ok']:
            assert not ({'email','token','session','owner'} & set(res['account']))
            return res['account']
    return call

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
    alice=a('list')['profile_id']
    assert len(alice)==32 and 'url' not in a('list_shared')
    for legacy in ('create','create_shared','preview','request','revoke'):
        a(legacy,410)
    assert b('profile',profile_id=alice)['display_name']=='Alice'
    assert not a('list')['people']
    a('request_profile',400,profile_id=alice)
    b('request_profile',404,profile_id='bad')
    b('request_profile',profile_id=alice)
    b('request_profile',409,profile_id=alice)
    c('request_profile',profile_id=alice)
    links=a('list')['people']
    assert len(links)==2 and all(p['state']=='incoming' for p in links)
    a('accept',relation=links[0]['relation'])
    a('decline',relation=links[1]['relation'])
    a('remove',relation=links[0]['relation'])
    assert not a('list')['people']
    print('PASS stable profile links, retired invites, independent requests and approval')
    b('request_profile',profile_id=alice)
    assert instances[0][1].request('syncNow')['account']['friend_requests']==1
    assert not a('list',section='preview')['preview']
    assert instances[0][1].request('getAccount')['account']['friend_requests']==1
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
    assert b('list')['profile_id']==peer['profile_id']
    assert b('profile',**peer)['mine'] and not a('profile',**peer)['mine']
    assert set(b('privacy')['privacy'].values())=={'friends'}
    assert a('profile',**peer)['bio']=='О себе: Борис'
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
    assert 'presence' not in a('list')['people'][0]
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
    b('request_profile',profile_id=alice)
    b('cancel',relation=b('list')['people'][0]['relation'])
    assert not a('list')['people']
    b('request_profile',profile_id=alice)
    relation=dict(relation=a('list')['people'][0]['relation'])
    a('accept',**relation)
    watching={'state':'watching','anime_id':33,'title':'Серия'}
    assert a('list')['people'][0]['presence']==watching
    assert a('list',section='preview')['preview'][0]['presence']==watching
    def lists(user, action, status=200, **args):
        reply=instances[user][1].request('animeLists',selection=dict(action=action,**args))
        assert (reply['ok'] and status==200) or reply.get('status')==status,(action,reply,status)
        return reply.get('account',{})
    draft=dict(kind='top',title='Топ',description='Зима',audience='none',
               items=[dict(anime_id=31,title='Небо',note='Лучшее'),dict(anime_id=5,title='Лето')])
    lists(1,'save',400,**dict(draft,items=draft['items']*2))
    op=secrets.token_hex(16)
    saved=lists(1,'save',operation_id=op,**draft)
    assert lists(1,'save',operation_id=op,**draft)['list']['list_id']==saved['list']['list_id']
    lists(1,'save',409,operation_id=op,**dict(draft,title='Изменено'))
    list_key=dict(list_id=saved['list']['list_id'])
    assert saved['list']['profile_id']==peer['profile_id'] and 'avatar' in saved['list']
    assert saved['items'][0]['note']=='Лучшее' and saved['list']['author']=='Борис'
    assert not lists(0,'author',**peer)['lists']
    lists(0,'get',404,**list_key)
    lists(0,'delete',409,revision=1,**list_key)
    lists(0,'save',409,revision=1,**draft,**list_key)
    draft['audience']='link'
    code=lists(1,'save',revision=1,**draft,**list_key)['code']
    lists(1,'save',409,revision=1,**draft,**list_key)
    lists(2,'get',404,**list_key)
    assert 'code' not in lists(2,'get',code=code,**list_key)
    assert not lists(2,'feed')['lists']
    draft['audience']='friends'
    lists(1,'save',revision=2,**draft,**list_key)
    lists(2,'get',404,code=code,**list_key)
    assert lists(0,'author',**peer)['lists'][0]['title']=='Топ'
    assert lists(0,'vote',vote=1,**list_key)['list']['score']==1
    assert lists(0,'vote',vote=1,**list_key)['list']['score']==1
    assert lists(0,'vote',vote=-1,**list_key)['list']['score']==-1
    assert lists(0,'vote',vote=0,**list_key)['list']['score']==0
    draft['audience']='all'
    lists(1,'save',revision=3,**draft,**list_key)
    assert lists(0,'get',**list_key)['list']['presence']==watching
    assert lists(0,'feed')['lists'][0]['presence']==watching
    assert 'presence' not in lists(2,'get',**list_key)['list']
    assert 'presence' not in lists(2,'feed')['lists'][0]
    lists(2,'vote',vote=1,**list_key)
    other=lists(1,'save',**dict(draft,kind='list'))['list']['list_id']
    lists(0,'vote',400,list_id=other,vote=1)
    assert peer['profile_id'] in lists(2,'feed')['avatars']
    assert lists(2,'feed')['lists'][0]['kind']=='list'
    assert lists(2,'feed',sort='score')['lists'][0]['score']==1
    lists(1,'delete',list_id=other,revision=1)
    lists(1,'save',revision=4,**dict(draft,audience='friends'),**list_key)
    print('PASS lists, notes, access, revisions, link revocation, voting, feed and deletion')
    assert b('list')['people'][0]['state']=='friend'
    assert a('profile',**peer)['activity']=={'anime_id':33,'title':'Серия'}
    for aid,key in enumerate(['favorites','planned','watching','completed','dropped','history'],33):
        assert a('profile_list',section=key,**peer)['ids']==[aid],key
    b('set_privacy',section='completed',visibility='none')
    a('profile_list',403,section='completed',**peer)
    assert 'completed' not in a('profile',**peer)['lists']
    b('set_privacy',section='activity',visibility='all')
    assert c('profile',**peer)['activity']['anime_id']==33
    b('presence',online=True)
    status=a('list')['people'][0]['presence']; assert status=={'state':'online'},status
    b('presence',online=False)
    assert a('list')['people'][0]['presence']=={'state':'offline'}
    assert c('profile',**peer)['activity'] is None
    b('set_privacy',section='activity',visibility='none')
    b('presence',online=True,anime_id=4,title='Private')
    assert a('list')['people'][0]['presence']=={'state':'hidden'}
    assert lists(0,'get',**list_key)['list']['presence']=={'state':'hidden'}
    assert 'activity' not in a('profile',**peer)
    print('PASS list permissions, activity, profile hearts and isolation')
    accepted=b('inbox')['notifications'][0]
    assert accepted['kind']=='accepted' and accepted['unread']
    assert not a('inbox')['notifications']
    b('request_profile',409,profile_id=alice)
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
    lists(0,'get',404,**list_key)
    assert not a('inbox')['notifications'] and not b('inbox')['notifications']
    assert not b('list')['suggestions'] and not b('list')['people']
    assert a('profile',**peer)['state']=='none'
    a('profile_list',403,section='planned',**peer)
    a('request_profile',**peer)
    a('request_profile',409,**peer)
    assert b('list')['people'][0]['state']=='incoming'
    b('accept',relation=b('list')['people'][0]['relation'])
    assert a('profile',**peer)['state']=='friend'
    print('PASS profile requests, consent, decline, cancel, unfriend, recommendations, thanks and isolation')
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
