# amit az ablakban beallitasz, az tortenik-e: a naplo meretei + a kep elessege a kijelolt reszen belul / kivul az eredetihez merve
import sys,re,time,threading,subprocess,ctypes,os
import numpy as np
from PIL import Image
from kozos import *
Image.MAX_IMAGE_PIXELS=None
k=ctypes.windll.kernel32; k.CreateMutexW.restype=ctypes.c_void_p; m=k.CreateMutexW(None,0,'Local\\PSVR2Clarity.ControlPanel')
DLL=os.path.join(T,'app','layer','PSVR2Clarity_XR.dll')
A={'nr.dlss_only':1,'nr.dlss_sr':1,'nr.dlss_sr_mode':0,'nr.dlss_rr':1,'framegen.enabled':0,'foveated.enabled':1,'foveated.center':0,'foveated.width':'0.550','foveated.height':'0.504','foveated.roundness':'1.000','foveated.feather':'0.200','foveated.outer_scale':'0.50','foveated.game_vrs':1,'foveated.periphery':1,'post.enabled':0,'game:playavr.exe.post':0,'general.eye_width':4096,'framegen.mode':0}
def F(w,o): return {'foveated.width':w,'foveated.height':round(min(1,w*.916),3),'foveated.outer_scale':o,'foveated.game_vrs':int(o<1)}
M={'a1':F(.55,.5),'a2':{**F(.3,.25),'nr.dlss_rr':0},'a3':F(1,.5),'a4':{'foveated.enabled':0},'a5':{**F(.55,.35),'nr.dlss_sr_mode':1},
 'b1':{'nr.dlss_only':0,**F(.55,.5)},'b2':{'nr.dlss_only':0,'foveated.enabled':0},'b3':{'nr.dlss_only':0,**F(.8,1)},'b4':{'nr.dlss_only':0,**F(.4,.25),'nr.dlss_sr':0,'nr.dlss_rr':0},'b5':{'nr.dlss_only':0,**F(.55,.5),'nr.dlss_sr_mode':1},
 'c1':{'nr.dlss_only':0,**F(.55,.5),'framegen.enabled':1},'c2':{'nr.dlss_sr':0,'nr.dlss_rr':0,'framegen.enabled':1,'foveated.enabled':0},'c3':{**F(.55,.5),'framegen.enabled':1},
 'h1':{'nr.dlss_only':0,**F(.55,.5),'advanced.engine_host':1},'h2':{**F(.55,.5),'framegen.enabled':1,'advanced.engine_host':1},'c4':{'nr.dlss_sr':0,'nr.dlss_rr':0,'framegen.enabled':1,'framegen.mode':2,'foveated.enabled':0},
 'v100':{'nr.dlss_sr':0,'nr.dlss_rr':0,**F(.4,1)},'v70':{'nr.dlss_sr':0,'nr.dlss_rr':0,**F(.4,.7)},'v50':{'nr.dlss_sr':0,'nr.dlss_rr':0,**F(.4,.5)},'v35':{'nr.dlss_sr':0,'nr.dlss_rr':0,**F(.4,.35)},'v25':{'nr.dlss_sr':0,'nr.dlss_rr':0,**F(.4,.25)}}
V=os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),'PSVR2Clarity','nvngx_vsr.dll')
N={'nr.dlss_sr':0,'nr.dlss_rr':0}
for i,x in enumerate(('dlaa','qual','bal','perf','ultra')): M['w_'+x]={**F(.55,.5),'nr.dlss_sr_mode':i}; M['d_'+x]={'nr.dlss_only':0,**F(.55,.5),'nr.dlss_sr_mode':i}; M['n_'+x]={**F(.55,.5),'nr.dlss_rr':0,'nr.dlss_sr_mode':i}
def S(l=4,q=4): return {'nr.vsr':l,'nr.vsr_source':q,'nr.vsr_dll':V}
M.update({'s0':{**N,'foveated.enabled':0},'s1':{**N,'foveated.enabled':0,**S()},'s2':{**N,'foveated.enabled':0,**S(4,1)},'s3':{**N,**F(.55,.5),**S()},'s4':{**F(.55,.5),**S()},'s5':{'nr.dlss_only':0,**F(.55,.5),**S()},
 's6':{**F(.55,.5),**S(),'framegen.enabled':1},'s7':{'nr.dlss_only':0,**F(.55,.5),**S(),'advanced.engine_host':1},'s8':{**N,'foveated.enabled':0,**S(4,0)},'s9':{**N,'foveated.enabled':0,**S(1,4)},'s20':{**N,'foveated.enabled':0},
 'sp':{'nr.dlss_only':0,**F(.55,.5),**S(),'post.enabled':1,'post.sharpen':'0.300','post.detail':'0.300'},'sq':{'foveated.enabled':0,'nr.dlss_sr_mode':1,**S(4,1)},'sr':{**N,'foveated.enabled':0,**S(2,4)},'st':{**N,'foveated.enabled':0,**S(3,4)}})
for e in (0,2048,3400,4096,6144,8192): R={'general.eye_width':e}; M.update({'e%d'%e:{**F(.55,.5),**R},'t%d'%e:{'foveated.enabled':0,**R},'m%d'%e:{'nr.dlss_only':0,**F(.55,.5),'framegen.enabled':1,**S(),**R}}) # a jatek felbontasa: e foveated, t egesz kep, m minden egyszerre
for q,x in ((5,'2k'),(1,'4k'),(3,'6k'),(4,'8k'),(6,'10k')): M['q_'+x]={**N,'foveated.enabled':0,**S(4,q)}; M['qf_'+x]={**N,**F(.55,.5),**S(4,q)} # a video merete
KEP={'s2':'video4k.ppm','s20':'video4k.ppm','sq':'video4k.ppm'}; igaz=None
src=None
def hf(a): # finom reszletek: szomszedos pixelek kulonbsege
    a=a.astype(np.float32).mean(2); return (np.abs(np.diff(a,axis=1)).mean()+np.abs(np.diff(a,axis=0)).mean())
for n in sys.argv[1:]:
    peak=[0]; stop=[0]
    def vr():
        while not stop[0]:
            try: peak[0]=max(peak[0],int(subprocess.run(['nvidia-smi','--query-gpu=memory.used','--format=csv,noheader,nounits'],capture_output=True,text=True).stdout.split()[0]))
            except Exception: pass
            time.sleep(.6)
    th=threading.Thread(target=vr,daemon=True); th.start()
    env={'TELJES':'1'}
    if n[0]=='v': env['RAJZOL']=os.environ.get('RAJZ','24')
    d,o,rc=playa('x_'+n,{**A,**M[n]},mp=float(os.environ.get('MP','2')),mv=2,dll=DLL,env=env,kep=KEP.get(n,'video8k.ppm')); stop[0]=1
    off=int((re.search(r'eltolas (\d+)',o) or [0,0])[1]); fps=(re.search(r'valodi.*',o) or [''])[0]
    print('==',n,'kod',rc,'|',fps[:75],'| VRAM csucs',peak[0],'MB')
    f=os.path.join(T,'kep','ki_x_'+n+'_1.ppm')
    if os.path.exists(f):
        src=np.array(Image.open(os.path.join(T,'kep',KEP.get(n,'video8k.ppm'))))
        im=np.array(Image.open(f)); h,w=im.shape[:2]; s=src[:h,off:off+w]
        W=float(M[n].get('foveated.width',.55))
        cx,cy=int(w*.62),int(h*.5); P={'belul':(cx-300,cy-300,600),'kint_bal':(150,300,700),'kint_lent':(300,h-900,700)}
        print('   elesseg az eredetihez kepest:',{q:round(float(hf(im[y:y+z,x:x+z])/max(hf(s[y:y+z,x:x+z]),1e-3)),2) for q,(x,y,z) in P.items()},'atlagszin elteres kint',np.round(im[300:1000,150:850].mean((0,1))-s[300:1000,150:850].mean((0,1)),1).tolist())
        if n[0] in 'sabwdn':
            if igaz is None: igaz=np.array(Image.open(os.path.join(T,'kep','valosag.ppm')))
            g=igaz[:h,off:off+w]; q=(slice(cy-600,cy+600),slice(cx-600,cx+600)); psnr=lambda a,b: round(float(10*np.log10(65025/((a.astype(np.float32)-b)**2).mean())),2)
            print('   a hibatlanhoz: eredeti',psnr(s[q],g[q]),'dB, ez',psnr(im[q],g[q]),'dB | atlagszin elteres bent',np.round(im[q].mean((0,1))-s[q].mean((0,1)),2).tolist())
            def eltol(u,v): # al-pixeles eltolodas
                u=u.astype(np.float32).mean(2); v=v.astype(np.float32).mean(2); ay,ax=np.gradient(u); z=v-u
                return np.round(np.linalg.solve([[(ax*ax).sum(),(ax*ay).sum()],[(ax*ay).sum(),(ay*ay).sum()]],[-(ax*z).sum(),-(ay*z).sum()]),3).tolist()
            print('   eltolodas a hibatlanhoz x,y px: eredeti',eltol(g[q],s[q]),'ez',eltol(g[q],im[q]))
            Image.fromarray(np.concatenate([z[cy-450:cy+450,cx-450:cx+450] for z in (s,im,g)],1)).save(os.path.join(T,'kep','p_'+n+'.png'))
            Image.fromarray(im[cy-450:cy+450,cx-450:cx+450]).save(os.path.join(T,'kep','s_'+n+'.png'))
        Image.fromarray(im).resize((w//4,h//4),Image.LANCZOS).save(os.path.join(T,'kep','x_'+n+'.jpg'),quality=88)
        for i in '123':
            try: os.remove(f.replace('_1.ppm','_'+i+'.ppm'))
            except OSError: pass
    for l in log(d,r'(?i)region \d+x|feature \w* ?\w* ?\w* ?\d+x|feature created|left out|failed|refused|WARN|host|remote:|lost|vrs:|STALL|unavailable|framegen: DLSS Gen|framegen: variable|framegen: ready|framegen: getting|framegen: the|vsr'): print('   ',l[13:190])
