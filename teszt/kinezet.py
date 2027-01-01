# a kinezet- es post-csuszkak hatasa a kepen: elteres az eredetitol ugyanabban a pillanatban
import sys; sys.argv_=sys.argv[1:]; import os,re,time,ctypes,numpy as np
from PIL import Image
from kozos import *
import matrix_alap as MA
Image.MAX_IMAGE_PIXELS=None
k=ctypes.windll.kernel32; k.CreateMutexW.restype=ctypes.c_void_p; m=k.CreateMutexW(None,0,'Local\\PSVR2Clarity.ControlPanel')
DLL=os.path.join(T,'app','layer','PSVR2Clarity_XR.dll'); src=np.array(Image.open(os.path.join(T,'kep','video8k.ppm')))
B={'general.enabled':1,**MA.A,'nr.dlss_sr':0,'nr.dlss_rr':0,**MA.F(.4,1),'nr.dlss_only':0,'nr.preset':0,'nr.style':1,'nr.intensity':1,'nr.local_structure':1,'nr.local_tone':0}
P={**B,'general.enabled':0,'post.enabled':1,**{'post.'+x:0 for x in ('sharpen','detail','contrast')},'post.saturation':1}
K={'nr':{'alap (Vodka)':{},'stilus 0':{'nr.style':0},'stilus 2':{'nr.style':2},'ero 0':{'nr.intensity':0},'ero 0.5':{'nr.intensity':.5},'struktura 0':{'nr.local_structure':0},'tonus 1':{'nr.local_tone':1},'regi modell':{'nr.preset':1}},
 'post':{'minden 0':{},'elesites .5':{'post.sharpen':.5},'reszlet .5':{'post.detail':.5},'kontraszt':{'post.contrast':.3},'szin 1.5':{'post.saturation':1.5},'szin 0':{'post.saturation':0}},
 'nulla':{'ero 0':{'nr.intensity':0},'0 ero, 0 str':{'nr.intensity':0,'nr.local_structure':0},'csak foveated':{'general.enabled':1,'nr.dlss_only':1}}}
hf=lambda a:(np.abs(np.diff(a.mean(2),axis=1)).mean()+np.abs(np.diff(a.mean(2),axis=0)).mean())
for q in sys.argv_:
    g,_,only=q.partition(':'); ks=list(K[g].items()); ks=ks[slice(*[int(z) if z else None for z in only.split('-')])] if only else ks
    for n,s in ks:
        d,o,rc=playa('kin',{**(P if g=='post' else B),**s},mp=float(os.environ.get('MP','1.2')),mv=2,dll=DLL,env={'TELJES':'1'})
        off=int((re.search(r'eltolas (\d+)',o) or [0,0])[1]); f=os.path.join(T,'kep','ki_kin_1.ppm'); im=np.array(Image.open(f)); h,w=im.shape[:2]; sl=(slice(h//2-400,h//2+400),slice(int(w*.55)-400,int(w*.55)+400))
        a=im[sl].astype(np.float32); b=src[:h,off:off+w][sl].astype(np.float32); sat=lambda z:(z.max(2)-z.min(2)).mean()
        print('%-14s kod %s elteres %.2f | elesseg %.3f | atlag %s | kontraszt %.3f | szin %.3f'%(n,rc,np.abs(a-b).mean(),hf(a)/hf(b),np.round(a.mean((0,1))-b.mean((0,1)),1).tolist(),a.std()/b.std(),sat(a)/sat(b)),flush=True)
        for i in '123':
            try: os.remove(f.replace('_1.','_%s.'%i))
            except OSError: pass
