import os,re,ctypes,numpy as np
from PIL import Image
from kozos import *
import alszem, matrix_alap as MA
Image.MAX_IMAGE_PIXELS=None; k=ctypes.windll.kernel32; k.CreateMutexW.restype=ctypes.c_void_p; m=k.CreateMutexW(None,0,'Local\\PSVR2Clarity.ControlPanel'); sz=alszem.indit()
DLL=os.path.join(T,'app','layer','PSVR2Clarity_XR.dll'); src=np.array(Image.open(os.path.join(T,'kep','video8k.ppm')))
def hf(a): a=a.astype(np.float32).mean(2); return np.abs(np.diff(a,axis=1))[:-1]+np.abs(np.diff(a,axis=0))[:,:-1]
E={'nr.dlss_sr':0,'nr.dlss_rr':0}; import sys
for n,s,ev in (('ket menet, bal',{'foveated.center':1,**E},{}),('ket menet, jobb',{'foveated.center':1,**E},{'JOBB':'1'}),('egy menet, bal',{'foveated.center':1,**E},{'SPI':'1'}),('egy menet, jobb',{'foveated.center':1,**E},{'SPI':'1','JOBB':'1'}),('DLAA, jobb',{'foveated.center':1,'nr.dlss_sr':1,'nr.dlss_rr':0},{'JOBB':'1'})):
    d,o,rc=playa('szem',{**MA.A,**MA.F(.3,.25),**s},mp=2,mv=2,dll=DLL,env={'TELJES':'1','RAJZOL':'24',**ev}); im=np.array(Image.open(os.path.join(T,'kep','ki_szem_1.ppm'))); h,w=im.shape[:2]; off=int(re.search(r'eltolas (\d+)',o)[1]); a=hf(im); b=hf(src[:h,off:off+w]); B=64; H,WW=h//B,w//B
    f=lambda z:z[:H*B-B,:WW*B-B].reshape(H-1,B,WW-1,B).mean((1,3)); q=f(a)/np.maximum(f(b),.3); v=np.where(f(b)>1,np.clip(q,0,1.05),np.nan); yy,xx=np.mgrid[:v.shape[0],:v.shape[1]]; best=(-9,0,0)
    for cy in range(8,v.shape[0]-8):
        for cx in range(8,v.shape[1]-8):
            r=((xx-cx)/(WW*.14))**2+((yy-cy)/(H*.13))**2; g=np.nanmean(v[r<1])-np.nanmean(v[(r>1.5)]); best=max(best,(g,cx,cy))
    print('%-18s kod %s eles folt: x %.2f y %.2f (benne %.2f-dal elesebb)'%(n,rc,(best[1]+.5)*B/w,(best[2]+.5)*B/h,best[0]))
for l in log(d,r'(?i)gaze|eye track|tracker'): print('   ',l[:170])
