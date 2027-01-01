# jatek kozben kapcsolgatva: minden valtas utan mi fut, van-e hiba, osszeomlas, beragadas
import sys,time,threading,subprocess,ctypes,os,re
from kozos import *
import matrix_alap as MA
k=ctypes.windll.kernel32; k.CreateMutexW.restype=ctypes.c_void_p; m=k.CreateMutexW(None,0,'Local\\PSVR2Clarity.ControlPanel')
F=MA.F; V=MA.V
SOR={'egy':[('without: DLAA+RR+fov',{}),('SR 4 8K',{'nr.vsr':4,'nr.vsr_source':4}),('SR 2',{'nr.vsr':2}),('SR 4K forras',{'nr.vsr_source':1}),('SR ki',{'nr.vsr':0}),('DLSS ki',{'nr.dlss_sr':0,'nr.dlss_rr':0}),('csak SR 1',{'nr.vsr':1}),('fov ki',{'foveated.enabled':0}),('fov 30/25',F(.3,.25)|{'foveated.enabled':1}),('Quality+SR3',{'nr.dlss_sr':1,'nr.dlss_sr_mode':1,'nr.vsr':3}),('minden ki',{'general.enabled':0}),('vissza',{'general.enabled':1})],
 'ketto':[('DLSS 5 + RR fov',{'nr.dlss_only':0}),('SR 4',{'nr.vsr':4,'nr.vsr_source':4}),('FG 2x',{'framegen.enabled':1,'framegen.mode':0}),('FG 4x',{'framegen.mode':2}),('without',{'nr.dlss_only':1}),('FG ki',{'framegen.enabled':0}),('DLSS 5',{'nr.dlss_only':0}),('post be',{'post.enabled':1,'game:playavr.exe.post':1,'post.sharpen':'0.500'}),('stilus, ero',{'nr.style':2,'nr.intensity':'0.500'}),('minden 2.',{'nr.cadence':2}),('mindegyik',{'nr.cadence':1,'post.enabled':0,'game:playavr.exe.post':0}),('ki',{'general.enabled':0})]}
SOR['memo']=[('DLSS 5 + RR + FG',{'nr.dlss_only':0,'framegen.enabled':1,'framegen.mode':0}),('ki',{'general.enabled':0}),('meg mindig ki',{}),('meg mindig ki',{}),('ujra be',{'general.enabled':1}),('csak post',{'general.enabled':0,'post.enabled':1}),('csak post',{}),('csak post',{}),('post ki',{'post.enabled':0}),('ki',{}),('ki',{})]
# frame generation foveateddel: csuszkahuzas, foveated ki-be, a kulso resz 100 %-on, 4x
SOR['fgfov']=[('FG 2x fov 50/50',{'nr.dlss_only':1,**F(.5,.5),'framegen.enabled':1,'framegen.mode':0}),('csuszka 50-30 %',{'huzas':(.5,.3)}),('fov ki',{'foveated.enabled':0}),('fov be 30/25',{**F(.3,.25),'foveated.enabled':1}),('kulso 100 %',{'foveated.outer_scale':1.0}),('kulso 35 %',{'foveated.outer_scale':.35}),
 ('FG 4x',{'framegen.mode':2}),('csuszka 30-90 %',{'huzas':(.3,.9)}),('FG ki',{'framegen.enabled':0}),('FG 2x ujra',{'framegen.enabled':1,'framegen.mode':0}),('DLSS 5-tel',{'nr.dlss_only':0})]
def ir(ini,sets):
    t=open(ini,encoding='utf-8',newline='').read()
    for q,v in sets.items(): t=put(t,*q.rsplit('.',1),v)
    open(ini+'.uj','w',encoding='utf-8',newline='').write(t); os.replace(ini+'.uj',ini)
for n in sys.argv[1:]:
    S=SOR[n]; L=float(os.environ.get('LEP','3')); d=cfg('elo_'+n,{'general.enabled':1,**MA.A,'nr.vsr_dll':V,**S[0][1]}); ini=d+r'\PSVR2Clarity\config.ini'
    e=dict(os.environ,LOCALAPPDATA=d); a=[os.path.join(T,'playa','PlayaVR.exe'),os.path.join(T,'app','layer','PSVR2Clarity_XR.dll'),os.path.join(T,'kep','video8k.ppm'),str(L*len(S)+2),'2',os.path.join(T,'kep','ki_e_'+n),'1']
    p=subprocess.Popen(a,env=e,stdout=subprocess.PIPE,stderr=subprocess.STDOUT); t0=time.time(); at=[]
    for i,(nev,sets) in enumerate(S):
        if i:
            h=sets.get('huzas')
            if h: [(ir(ini,{'foveated.width':'%.3f'%w,'foveated.height':'%.3f'%min(1,w*.916)}),time.sleep(.08)) for w in [h[0]+(h[1]-h[0])*k/14 for k in range(15)]]
            else: ir(ini,sets)
        at.append((time.strftime('%H:%M:%S'),nev)); time.sleep(L+(4 if not i else 0))
        try: mem=subprocess.run(['nvidia-smi','--query-gpu=memory.used,utilization.gpu','--format=csv,noheader,nounits'],capture_output=True,text=True).stdout.strip()
        except Exception: mem='?'
        print('%s %-22s VRAM, GPU%%: %s %s'%(*at[-1],mem,'' if p.poll() is None else 'KILEPETT %s'%p.returncode),flush=True)
    try: o=p.communicate(timeout=20)[0].decode('utf-8','replace'); print('kod',p.returncode,(re.search(r'valodi.*',o) or [''])[0][:140])
    except subprocess.TimeoutExpired: p.kill(); print('BERAGADT')
    for l in log(d,r'(?i)running|fail|refused|WARN|lost|STALL|unavailable|did not|made every|makes every|out of|no video memory|error|settings: |crash|0xBAD'): print('   ',l[:170])
