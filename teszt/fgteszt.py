# frame generation merese: fgteszt.py <nev> [MP] : hany uj kep, milyen egyenletesen, es a kep tartalma egyenletesen halad-e (CSIK)
import sys,re,os,ctypes
import numpy as np
from kozos import *
k=ctypes.windll.kernel32; k.CreateMutexW.restype=ctypes.c_void_p; m=k.CreateMutexW(None,0,'Local\\PSVR2Clarity.ControlPanel')
DLL=os.path.join(T,'app','layer','PSVR2Clarity_XR.dll')
K={'framegen.enabled':1,'framegen.method':2,'framegen.only_when_needed':1,'nr.dlss_sr':0,'nr.dlss_rr':0,'foveated.enabled':0}
FO={'foveated.enabled':1,'foveated.center':0,'foveated.width':'0.550','foveated.height':'0.504','foveated.outer_scale':.5,'foveated.game_vrs':1}
def G(x): return {'framegen.mode':x-2}
D={'x2':({'nr.dlss_only':1,**G(2)},'a30'),'x3':({'nr.dlss_only':1,**G(3)},'a40'),'x4':({'nr.dlss_only':1,**G(4)},'a60'),   # konnyu: csak frame gen, a jatek maga lassu (processzor)
   'gpu2':({'nr.dlss_only':1,**G(2)},'260'),'gpu4':({'nr.dlss_only':1,**G(4)},'260'),'gyors':({'nr.dlss_only':1,**G(2)},'a11'),
   'nehez2':({'nr.dlss_only':0,'nr.dlss_sr':1,'nr.dlss_rr':1,**FO,**G(2)},''),'nehez4':({'nr.dlss_only':0,'nr.dlss_sr':1,'nr.dlss_rr':1,**FO,**G(4)},''),
   'nr2':({'nr.dlss_only':0,**FO,**G(2)},''),'dlaa2':({'nr.dlss_only':1,'nr.dlss_sr':1,'nr.dlss_rr':0,**FO,**G(2)},''),'host2':({'nr.dlss_only':0,'nr.dlss_sr':1,'nr.dlss_rr':1,**FO,**G(2),'advanced.engine_host':1},'')}
MV=24
for n in sys.argv[1:]:
    s,r=D[n]; env={'CSIK':'1'}
    env['MELEG']='7000'
    if r: env['ALSZIK' if r[0]=='a' else 'RAJZOL']=r.strip('a')
    d,o,rc=playa('f_'+n,{**K,**s},mp=float(os.environ.get('MP','6')),mv=MV,dll=DLL,env=env)
    print('==',n,'kod',rc); print('  ',(re.search(r'SZEMNEK.*\n.*',o) or ['?'])[0]); print('  ',(re.search(r'UJ KEP.*|uj kep.*',o) or ['?'])[0]); print('  ',(re.search(r'valodi.*',o) or ['?'])[0][:110])
    f=os.path.join(T,'kep','ki_f_'+n+'_csik.bin')
    if os.path.exists(f):
        SW,SH=1024,96; b=np.fromfile(f,np.uint8); z=16+SW*SH*4; N=len(b)//z; im=[]; h=[]
        for i in range(N): c=b[i*z:(i+1)*z]; h.append(np.frombuffer(c[:16].tobytes(),np.float64)); im.append(c[16:].reshape(SH,SW,4)[...,:3].astype(np.float32).mean(2))
        sh=[]
        for i in range(1,N): # vizszintes eltolodas az elozo kephez (alpixel)
            a=im[i-1]-im[i-1].mean(1,keepdims=True); c=im[i]-im[i].mean(1,keepdims=True); w=np.hanning(SW)
            F=np.fft.rfft(a*w,axis=1)*np.conj(np.fft.rfft(c*w,axis=1)); q=np.fft.irfft(F.sum(0)); q=np.roll(q,100)[:200]; j=int(q.argmax()); j=min(max(j,1),198)
            y0,y1,y2=q[j-1],q[j],q[j+1]; sh.append(j-100+0.5*(y0-y2)/(y0-2*y1+y2))
        sh=np.array(sh); t=np.array([x[0] for x in h]); g=np.array([x[1] for x in h]); dt=np.diff(t)
        sh=np.abs(sh); print('   tartalom lepesei (px):',np.round(sh[:24],1)); print('   lepes atlag %.2f szoras %.2f | sebesseg px/ms szoras/atlag %.2f'%(sh.mean(),sh.std(),(sh/dt).std()/max(1e-6,abs((sh/dt).mean()))))
        os.remove(f)
    for i in '123':
        try: os.remove(os.path.join(T,'kep','ki_f_%s_%s.ppm'%(n,i)))
        except OSError: pass
    for l in log(d,r'(?i)framegen: (DLSS Gen|variable|presenter -|no )|failed|refused|WARN|lost|STALL|unavailable|did not match')[-9:]: print('   ',l[:200].encode('ascii','replace').decode())
