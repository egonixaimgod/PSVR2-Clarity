# a keszitett koztes kep osszevetese az igazival, foveateddel: fgkep.py [nev ...]  (kivul / belul / a szelen; hiba 0-255)
import sys,os,subprocess,ctypes
import numpy as np
from PIL import Image
from kozos import *
R=os.path.join(T,'la','fgkep'); os.makedirs(R,exist_ok=True)
import shutil; shutil.copytree(os.path.join(T,'shadercache'),os.path.join(R,'PSVR2Clarity','shadercache'),dirs_exist_ok=True) # a leforditott shaderek (nelkuluk percekig forditana)
if sys.argv[1:2]==['-egy']:
    os.environ['LOCALAPPDATA']=R; d=ctypes.WinDLL(os.path.join(T,'app','layer','PSVR2Clarity_XR.dll')); b=ctypes.create_unicode_buffer(4000); ok=d.Nvr_FgSelfTest(b,4000); print(ok,b.value,flush=True); os._exit(0)
W=H=2048; c=('.5','.5')
# nev: (ablak, kulso, tekintet A, tekintet B, jelenet)
N={'egesz':(None,0,c,c,0),'fix50':(.5,.5,c,c,0),'fix30':(.3,.25,c,c,0),'mozog':(.3,.25,('.45','.5'),('.52','.53'),0),'ugrik':(.3,.25,('.3','.3'),('.7','.65'),0),'sarok':(.3,.25,('.05','.95'),('.02','.98'),0),
   'seta':(.5,.5,c,c,5),'gyors30':(.3,.25,c,c,2),'bot':(.5,.5,c,c,4),'bot_e':(None,0,c,c,4),'nagybot':(.5,.5,c,c,1),'nagybot_e':(None,0,c,c,1),'seta_e':(None,0,c,c,5),'gyors':(.5,.5,c,c,2),'gyors_e':(None,0,c,c,2),'vagas':(.5,.5,c,c,9),'vagas_e':(None,0,c,c,9)}
M={}; Z={}
def egy(n):
    w,o,a,b,sc=N[n]; r=os.path.join(R,n); os.makedirs(r,exist_ok=True); e=dict(os.environ,NVR_TEST_FG_SIZE=f'{W} {H}',NVR_TEST_FG_METHOD='2',NVR_TEST_FG_SCENE=str(sc),NVR_TEST_FG_DETAIL=os.environ.get('RESZLET','500'),NVR_TEST_FG_DUMP=r,NVR_TEST_DLSSG_DLL=os.path.normpath(os.path.join(T,'..','PSVR2Clarity','nvngx_dlssg.dll')))
    if w: e['NVR_TEST_FG_FOV']=f'{w} {w} {o}'; e['NVR_TEST_FG_GAZE']=' '.join(a+b)
    p=subprocess.run([sys.executable,'-B',__file__,'-egy'],env=e,capture_output=True,text=True,errors='replace',timeout=60); kep=lambda i: np.asarray(Image.open(os.path.join(r,'fg_'+i+'.ppm'))).astype(np.float32)
    g,t=kep('generated'),kep('truth'); h=np.abs(g-t).mean(2)
    y,x=np.mgrid[0:H,0:W]; u=(float(a[0])+float(b[0]))/2; v=(float(a[1])+float(b[1]))/2; q=np.hypot(((x+.5)/W-u)/(.5*(w or .5)),((y+.5)/H-v)/(.5*(w or .5))); k=(x>40)&(x<W-40)&(y>40)&(y<H-40)
    S=[(0,.6),(.6,.9),(.9,1),(1,1.15),(1.35,9)]; z=[h[k&(q>=l)&(q<m)].mean() for l,m in S]; M[n]=(sc,h,q,k,S,p.stdout.strip()[:60].replace('\n',' / ')); Z[n]=z
    os.makedirs(os.path.join(T,'kep'),exist_ok=True); Image.fromarray(g.clip(0,255).astype(np.uint8)).save(os.path.join(T,'kep','x_fg_'+n+'.png'))
    return n
if __name__=='__main__':
    from concurrent.futures import ThreadPoolExecutor
    with ThreadPoolExecutor(3) as ex:
        L=list(ex.map(egy,sys.argv[1:] or list(N)))
    print('hiba 0-255, sugar szerint: kozep, belul, a szelen belul, atmenet, kivul; zarojelben ugyanott a teljes felbontasu valtozat')
    for n in L:
        sc,h,q,k,S,s=M[n]; r=next((M[m][1] for m in M if N[m][0] is None and M[m][0]==sc),None)
        print('== %-8s '%n+'  '.join('%.2f (%s)'%(a,'%.2f'%r[k&(q>=l)&(q<m)].mean() if r is not None else '-') for a,(l,m) in zip(Z[n],S)),'|',s,flush=True)
