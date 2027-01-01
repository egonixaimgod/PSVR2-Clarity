# egy koztes kep reszeinek ideje a kartyan: fgido.py <szelesseg/magassag ablak:kulso> ... (0 = foveated nelkul); FG=0 2x, 2 4x
import re,ctypes,sys; sys.stdout.reconfigure(errors='replace')
from kozos import *
import matrix_alap as MA
k=ctypes.windll.kernel32; k.CreateMutexW.restype=ctypes.c_void_p; m=k.CreateMutexW(None,0,'Local\\PSVR2Clarity.ControlPanel')
DLL=os.environ.get('DLL') or os.path.join(T,'app','layer','PSVR2Clarity_XR.dll')
for n in sys.argv[1:]:
    w,_,o=n.partition(':')
    S={**MA.A,**(MA.F(float(w),float(o)) if o else {'foveated.enabled':0}),'nr.dlss_sr':1,'nr.dlss_rr':1,'nr.vsr':0,'framegen.enabled':1,'framegen.mode':int(os.environ.get('FG','2'))}
    d,out,rc=playa('fgido',S,mp=float(os.environ.get('MP','12')),mv=2,dll=DLL)
    print('==',n,'kod',rc,(re.search(r'valodi.*',out) or [out[-200:]])[0][:110],flush=True)
    for l in log(d,r'GPU time for|feature for view 0|WARN|failed')[-4:]: print('  ',l[:260],flush=True)
