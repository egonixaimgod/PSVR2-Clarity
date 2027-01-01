# frame generation fogyo videomemoriaval: vram.py <MB a jateke> [fps-hez: nev ...] (a felhasznalo beallitasaival)
import re,ctypes,threading,subprocess,time,sys; sys.stdout.reconfigure(errors='replace')
from kozos import *
import matrix_alap as MA
k=ctypes.windll.kernel32; k.CreateMutexW.restype=ctypes.c_void_p; m=k.CreateMutexW(None,0,'Local\\PSVR2Clarity.ControlPanel')
DLL=os.environ.get('DLL') or os.path.join(T,'app','layer','PSVR2Clarity_XR.dll'); U={**MA.A,**MA.F(*map(float,os.environ.get('FOV','.5 .5').split())),'nr.vsr':4,'nr.vsr_source':1,'nr.vsr_dll':MA.V}
N={'ki':{},'2x':{'framegen.enabled':1,'framegen.mode':0},'4x':{'framegen.enabled':1,'framegen.mode':2}}
mb=sys.argv[1]
for n in sys.argv[2:]:
    mem=[]; stop=[0]
    def w():
        while not stop[0]:
            try: mem.append(int(subprocess.run(['nvidia-smi','--query-gpu=memory.used','--format=csv,noheader,nounits'],capture_output=True,text=True).stdout))
            except Exception: pass
            time.sleep(.4)
    t=threading.Thread(target=w); t.start(); d,o,rc=playa('vram',{**U,**N[n]},mp=float(os.environ.get('MP','10')),mv=2,dll=DLL,env={'VRAM':mb}); stop[0]=1; t.join()
    print('== FG',n,'jatek',mb,'MB kod',rc,(re.search(r'valodi.*',o) or [o[-200:]])[0][:130],'| VRAM csucs',max(mem or [0]),flush=True)
    for l in log(d,r'status:|WARN|failed|lost|STALL|video memory|crash|message:|0x8')[-7:]: print('  ',l[:330],flush=True)
