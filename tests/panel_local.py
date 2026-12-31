"""Integration checks with a temporary owner credential and disposable accounts."""
import json, os, secrets, subprocess, tempfile, time
from pathlib import Path
from urllib.request import Request, urlopen
from urllib.error import HTTPError

base = 'http://127.0.0.1:18097'
origin = 'https://panel.aniparser.site'
headers = {'Host':'panel.aniparser.site', 'Origin':origin, 'X-Ani-Panel':'1'}
def post(path, body, h=None, status=200):
    req=Request(base+path,json.dumps(body).encode(),{'Content-Type':'application/json', **(h or {})})
    try:
        res=urlopen(req,timeout=10)
    except HTTPError as err:
        res=err
    assert res.status==status,(path,res.status,status,res.read()[:180])
    if 'Set-Cookie' in res.headers:
        cookie=res.headers['Set-Cookie']
        assert all(k in cookie for k in ('Secure','HttpOnly','SameSite=Strict'))
        headers['Cookie']=cookie.split(';')[0]
    return json.loads(res.read() or '{}')
def panel(action,status=200,**body):
    return post('/internal/owner',dict(action=action,**body),headers,status)
with tempfile.TemporaryDirectory(dir='out') as d:
    root=Path(d).resolve()
    key=secrets.token_urlsafe(36)
    (root/'panel.key').write_text(key)
    (root/'providers.json').write_text('{}')
    with open('out/panel-test-server.log','w') as log:
        proc=subprocess.Popen([os.environ.get('ANI_SERVER','out/panel-server'),'serve','--dir='+str(root/'db'),'--http=127.0.0.1:18097'],env={**os.environ,'CREDENTIALS_DIRECTORY':str(root)},stdout=log,stderr=log)
        try:
            for i in range(60):
                assert proc.poll() is None
                try:
                    urlopen(base+'/api/health').close()
                    break
                except OSError:time.sleep(.1)
            panel('list',401)
            panel('login',401,password='wrong')
            panel('login',password=key)
            post('/internal/owner',{'action':'list'},{**headers,'Origin':'https://example.com'},403)
            users='/api/collections/users/'
            pw=secrets.token_urlsafe(20)
            email='new@example.com'
            post(users+'records',dict(email=email,password=pw,passwordConfirm=pw))
            def login(status=200):
                r=post(users+'auth-with-password',dict(identity=email,password=pw),status=status)
                if status==200:return {'Authorization':r['token'],'X-Session':r['meta']['session']}
            auth=login()
            account=panel('list')['users'][0]
            assert account['email']==email and account['sessions']=='1',account
            uid=account['id']
            panel('edit',target=uid,username='tester',display='Имя',revision=0)
            panel('edit',412,target=uid,username='old',display='Old',revision=0)
            assert post('/api/ani/v1',{},auth)['profile']['username']=='tester'
            dev=panel('devices',target=uid)[0]
            panel('device',target=uid,device=dev['id'])
            post('/api/ani/v1',{},auth,401)
            auth=login()
            panel('block',target=uid)
            post('/api/ani/v1',{},auth,401)
            time.sleep(3.2)
            login(403)
            panel('unblock',target=uid)
            auth=login()
            panel('revoke',target=uid)
            post('/api/ani/v1',{},auth,401)
            assert len(panel('list')['events'])==5
            panel('delete',403,target=uid,email=email,password='wrong')
            panel('delete',412,target=uid,email='other@example.com',password=key)
            assert len(panel('list')['users'])==1
            panel('delete',target=uid,email=email,password=key)
            assert not panel('list')['users']
            print('PASS owner deletion, wrong email and wrong key rejection')
            old=headers.copy()
            panel('logout')
            post('/internal/owner',{'action':'list'},old,401)
            print('PASS owner auth, origin, profile version, devices, block, unblock, revoke, audit and logout')
        finally:
            proc.terminate()
            proc.wait(timeout=10)
