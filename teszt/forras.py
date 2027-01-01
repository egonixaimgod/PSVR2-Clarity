# 8K video, Super Resolution 4: mit szamit a "Mekkora videot nezel?" a kesz kepen es a PSVR2 kijelzojenek meretere kicsinyitve
import sys,re,os,ctypes,numpy as np
from PIL import Image
from kozos import *
import matrix_alap as MA
Image.MAX_IMAGE_PIXELS=None; k=ctypes.windll.kernel32; k.CreateMutexW(None,0,'Local\\PSVR2Clarity.ControlPanel')
DLL=os.path.join(T,'app','layer','PSVR2Clarity_XR.dll'); ig=Image.open(os.path.join(T,'kep','valosag.ppm')); be=Image.open(os.path.join(T,'kep','video8k.ppm'))
hf=lambda a:(np.abs(np.diff(a.mean(2),axis=1)).mean()+np.abs(np.diff(a.mean(2),axis=0)).mean())
ps=lambda a,b:10*np.log10(65025/((a-b)**2).mean()); ki={}
for n,q in [z for z in (('SR ki',None),('4K',1),('5.7K',2),('6K',3),('8K',4)) if len(sys.argv)<2 or z[0] in sys.argv[1:]]:
    s={**MA.A,**MA.F(.5,.5),'nr.dlss_sr':0,'nr.dlss_rr':0,'nr.vsr':4 if q else 0,'nr.vsr_source':q or 0}
    d,o,rc=playa('forras',s,mp=3,mv=0,dll=DLL,env={'TELJES':'1'}); off=int((re.search(r'eltolas (\d+)',o) or [0,0])[1]); im=Image.open(os.path.join(T,'kep','ki_forras_1.ppm')); w,h=im.size
    cx,cy=w//2,h//2; c=(cx-700,cy-700,cx+700,cy+700); t=(off+c[0],c[1],off+c[2],c[3]); r=[]
    for m in (1400,958,684): # 4096-os kep; kb. 2800 (kozepen ekkora a kijelzo surusege); 2000 (a kijelzo pixelei)
        a,g=[np.asarray(z.crop(b).resize((m,m),Image.LANCZOS) if m<1400 else z.crop(b),np.float32) for z,b in ((im,c),(ig,t))]; ki[n,m]=a
        r.append('%d: %.2f dB, reszlet %.2f'%(round(m*4096/1400),ps(a,g),hf(a)/hf(g)))
    print('==',n,'kod',rc,(re.search(r'valodi [\d.]+ fps',o) or [''])[0],'|',' | '.join(r),'|',(log(d,'vsr: running') or ['-'])[0][13:80])
if len(sys.argv)<2:
  for m in (1400,958,684): print(round(m*4096/1400),'atlagos elteres a 8K allastol (0..255):',{n:round(float(np.abs(ki[n,m]-ki['8K',m]).mean()),2) for n in ('SR ki','4K','5.7K','6K')})
if len(sys.argv)<2: Image.fromarray(np.concatenate([ki[n,958][300:780,240:720].astype(np.uint8) for n in ('SR ki','4K','8K')],1)).save(os.path.join(T,'kep','forras.png'))
