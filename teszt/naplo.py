# a naplo: a regi futasok megmaradnak (programonkent 60), es minden sor benne van, ami a hibakereseshez kell
import ablak,glob,re
from ablak import *
hiba=0
def kell(ok,m):
    global hiba; hiba+=not ok; print('OK   ' if ok else 'HIBA ',m)
d=cfg('naplo',{}); ablak.cfg=lambda n,s: d; L=d+r'\PSVR2Clarity\logs'; R=L+r'\regi'
os.makedirs(R,exist_ok=True)
for i in range(65): open(R+r'\app-PSVR2Clarity.exe_2026-01-01_00-%02d-%02d.log'%(i//60,i%60),'w').write('x')
open(R+r'\openxr-Masik.exe_2026-01-01_00-00-00.log','w').write('x')
for i in range(3):
    a=Ablak('naplo'); time.sleep(1.2)
    if i==1: a.katt(900,60); time.sleep(.7)
    a.zar(); time.sleep(1.1)
r=sorted(os.path.basename(f) for f in glob.glob(R+r'\app-*')); print(len(r),r[0],r[-2:])
kell(len(r)==60 and r[-1][21:31]>'2026-01-01','60 marad, a legujabbak'); kell(os.path.exists(R+r'\openxr-Masik.exe_2026-01-01_00-00-00.log'),'mas program regi naploja marad')
t=open(R+'\\'+r[-1],encoding='utf-8',errors='replace').read(); kell('settings changed: general.enabled=1 (was 0)' in t and 'window: closed' in t,'a regi futasban ott a kapcsolas es a bezaras')
t=open(L+r'\app-PSVR2Clarity.exe.log',encoding='utf-8',errors='replace').read()
for q in ('computer: Windows','computer: NVIDIA','settings: [nr]','dll: what','window: opened','window: closed'): kell(q in t,q)
print('hiba',hiba)
