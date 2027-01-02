# SteamVR-es jatek a nyitott ablak mellett: bejut-e a program, es az tortenik-e, ami be van allitva
import sys; nevek=sys.argv[1:]
from ablak import *
import matrix_alap as MA, numpy as np, re
from kozos import log
Image.MAX_IMAGE_PIXELS=None; src=np.array(Image.open(os.path.join(T,'kep','video8k.ppm')))
B={**MA.A,'nr.vsr_dll':MA.V,**MA.F(.55,.5)}
K={'ki':(0,{}),'dlss5':(400,{}),'nelkul':(900,{}),'fg':(900,{'framegen.enabled':1,'framegen.mode':0}),'sr':(900,{'nr.vsr':4,'nr.vsr_source':4,'nr.dlss_sr':0,'nr.dlss_rr':0}),'w3400':(900,{'general.eye_width':3400}),'w3072':(900,{'general.eye_width':3072}),'host':(400,{'advanced.engine_host':1}),'vrs100':(900,{'nr.dlss_sr':0,'nr.dlss_rr':0,**MA.F(.4,1)}),'vrs25':(900,{'nr.dlss_sr':0,'nr.dlss_rr':0,**MA.F(.4,.25)}),'vrskesobb':(-900,{'nr.dlss_sr':0,'nr.dlss_rr':0,**MA.F(.4,.25)}),'post':(0,{'post.enabled':1,'post.sharpen':.5})}
hf=lambda a:(np.abs(np.diff(a.mean(2),axis=1)).mean()+np.abs(np.diff(a.mean(2),axis=0)).mean())
for n in nevek:
    x,s=K[n]; a=Ablak('ovr_'+n,{**B,**s}); time.sleep(.8)
    if x>0: a.katt(x,60)
    if x<0: import threading; threading.Timer(4,lambda: a.katt(-x,60)).start()
    if n=='post': a.katt(100,200); time.sleep(.2); a.ini('post.enabled')=='1' or a.katt(500,196)
    f=os.path.join(T,'kep','ovr.ppm'); os.path.exists(f) and os.remove(f)
    r=subprocess.run([os.path.join(T,'ovr',os.environ.get('JATEK','VRJatek.exe')),os.path.join(T,'kep','video8k.ppm'),os.environ.get('MP','7'),f],env=dict(os.environ,LOCALAPPDATA=a.d),capture_output=True,text=True,timeout=60); print('==',n,'kod',r.returncode,'|',r.stdout.strip().replace('\n',' | ')); a.kep('ovr_%s.png'%n); a.zar()
    if os.path.exists(f):
        im=np.array(Image.open(f)); h,w=im.shape[:2]; off=int(re.search(r'eltolas (\d+)',r.stdout)[1]); o=src[:h,off:off+w]; P={'belul':(int(w*.55)-300,h//2-300,600),'kint':(200,300,700)}
        if o.shape==im.shape: print('   elesseg:',{q:round(float(hf(im[y:y+z,x:x+z].astype(np.float32))/hf(o[y:y+z,x:x+z].astype(np.float32))),2) for q,(x,y,z) in P.items()},'elteres',{q:round(float(np.abs(im[y:y+z,x:x+z].astype(np.float32)-o[y:y+z,x:x+z]).mean()),2) for q,(x,y,z) in P.items()})
    for l in log(a.d,r'(?i)hook loaded|inject|hooked|feature|fail|refused|WARN|vsr: run|DLSS Gen makes|variable|Eye width|asked|error|gate'): print('   ',l[:180])
