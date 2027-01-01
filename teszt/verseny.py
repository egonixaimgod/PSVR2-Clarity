# ket szal a jatek DirectX 11 eszkozen: a foveated hivasai es a frame generation egyszerre: verseny.py [ismetles] [reteg dll]
import re,ctypes,sys; sys.stdout.reconfigure(errors='replace')
from kozos import *
import matrix_alap as MA
k=ctypes.windll.kernel32; k.CreateMutexW.restype=ctypes.c_void_p; m=k.CreateMutexW(None,0,'Local\\PSVR2Clarity.ControlPanel')
DLL=sys.argv[2] if len(sys.argv)>2 else os.path.join(T,'app','layer','PSVR2Clarity_XR.dll')
S={**MA.A,**MA.F(.5,.5),'nr.dlss_sr':0,'nr.dlss_rr':0,'nr.vsr':0,'framegen.enabled':int(os.environ.get('FGBE','1')),'framegen.mode':int(os.environ.get('FG','0')),'foveated.game_vrs':int(os.environ.get('VRS','1'))}; rossz=0
if os.environ.get('MIND'): import alszem; sz=alszem.indit(); S.update({'foveated.center':1,'foveated.width':'0.300','foveated.height':'0.275','foveated.outer_scale':.25,'nr.vsr':4,'nr.vsr_source':4,'nr.vsr_dll':MA.V,'nr.dlss_sr':1,'nr.dlss_rr':1}) # minden egyszerre, szemkovetessel
for i in range(int(sys.argv[1]) if len(sys.argv)>1 else 3):
    d,o,rc=playa('verseny',S,mp=float(os.environ.get('MP','8')),mv=2,dll=DLL,env={'KOTES':os.environ.get('KOTES','3000'),'MELEG':'2000'}); rossz+=rc!=0
    print('kod',rc if isinstance(rc,str) else '0x%X'%(rc&0xFFFFFFFF),(re.search(r'valodi.*',o) or ['OSSZEOMLOTT'])[0][:110],'|',' / '.join(l[:230] for l in log(d,r'exception|crash|device removed')[-2:]),flush=True)
print('hibas futas:',rossz)
