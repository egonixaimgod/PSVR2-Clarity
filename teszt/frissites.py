# a frissites es a parancsikon: egy "build 001" peldany (VERZIO=1 bash build.sh, telep.sh) a GitHub valodi legujabb buildjere frissul, kulon mappaban
from ablak import *
import shutil,glob
L=os.path.join(T,'la'); PR=os.path.join(L,'fr prog'); DK=os.environ['NVR_TEST_DESKTOP']; EXE=os.path.join(PR,'PSVR2Clarity.exe'); hiba=0
def kell(ok,mit):
    global hiba; hiba+=not ok; print('OK   ' if ok else 'HIBA ',mit,flush=True)
def ps(c): return subprocess.run(['powershell','-NoProfile','-Command',c],capture_output=True,text=True).stdout.strip()
def cel(f): return ps("(New-Object -ComObject WScript.Shell).CreateShortcut('%s').TargetPath"%f)
def ver(f): return ps("(Get-Item '%s').VersionInfo.FileVersion"%f)
def doboz(a): # a kerdezo ablak bal felso sarka
    r=W.RECT(); u.GetClientRect(a.h,C.byref(r)); w,h=r.right/a.k,r.bottom/a.k; return (w-460)/2,(h-262)/2,h
def ujcfg(s): # cfg() a beallitasokkal, utana ugyanaz a mappa marad
    d=cfg('fr',s); return d
for f in (PR,DK): shutil.rmtree(f,ignore_errors=True)
shutil.copytree(os.path.join(T,'app'),PR); os.makedirs(DK); open(PR+r'\nvngx_dlss.dll','w').write('nvidia'); open(PR+r'\shaders\regi_build.cso','w').write('x')
# 1. elso inditas: parancsikon, kerdezo ablak
a=Ablak('fr',{'general.update_notice':1,'nr.vsr':3},exe=EXE)
for _ in range(60):
    if glob.glob(DK+r'\*.lnk'): break
    time.sleep(.1)
kell(os.listdir(DK)==['PSVR2 Clarity.lnk'] and cel(DK+r'\PSVR2 Clarity.lnk').lower()==EXE.lower(),'elso inditas: parancsikon az asztalon'); time.sleep(2.5); a.kep('f1.png')
x,y,H=doboz(a); g=a.ini
a.katt(400,60); kell(g('general.enabled')=='0','a kerdes mogott nem lehet kattintani')
a.katt(x+100,y+155); kell(g('general.update_notice')=='0','pipa: ne jelenjen meg'); a.kep('f2.png'); a.katt(x+100,y+155); kell(g('general.update_notice')=='1','pipa le')
a.katt(x+400,y+220); a.katt(400,60); kell(g('general.enabled')=='1','Kesobb: bezarul, minden kattinthato'); a.katt(400,60)
a.katt(100,300-50); time.sleep(.2); a.kep('f3.png'); a.katt(100,35); time.sleep(.2); a.kep('f4.png') # Post-processing, aztan a logo
a.katt(100,H-84); time.sleep(2.5); a.katt(x+100,y+155); kell(g('general.update_notice')=='0','Frissitesek keresese: ujra megkerdezi'); a.zar()
# 2. a pipa utan indulaskor nem kerdez; a parancsikon ugyanott marad
os.rename(DK+r'\PSVR2 Clarity.lnk',DK+r'\Sajat nev.lnk'); ps("$s=(New-Object -ComObject WScript.Shell).CreateShortcut('%s\\Sajat nev.lnk');$s.TargetPath='C:\\regi hely\\PSVR2Clarity.exe';$s.Save()"%DK); ps("$s=(New-Object -ComObject WScript.Shell).CreateShortcut('%s\\Jegyzet.lnk');$s.TargetPath='C:\\Windows\\notepad.exe';$s.Save()"%DK)
ini=open(a.d+r'\PSVR2Clarity\config.ini',encoding='utf-8',newline='').read()
import ablak,kozos; D=a.d; ablak.cfg=lambda n,s: D
a=Ablak('fr',exe=EXE); time.sleep(2.5); a.katt(400,60); kell(a.ini('general.enabled')=='1','bepipalva indulaskor nem kerdez'); a.katt(400,60)
kell(sorted(os.listdir(DK))==['Jegyzet.lnk','Sajat nev.lnk'] and cel(DK+r'\Sajat nev.lnk').lower()==EXE.lower() and cel(DK+r'\Jegyzet.lnk').lower().endswith('notepad.exe'),'a meglevo parancsikont irja at, mast nem bant'); a.zar()
os.remove(DK+r'\Sajat nev.lnk'); a=Ablak('fr',exe=EXE); time.sleep(1.5); kell(os.listdir(DK)==['Jegyzet.lnk'],'ha letorolted, nem rakja vissza')
# 3. frissites a GitHubrol
a.katt(100,H-84); time.sleep(2.5); regi=a.p.pid; a.katt(x+250,y+220); time.sleep(.25); a.kep('f5.png')
try: a.p.wait(40); print('a regi kilepett, kod',a.p.returncode)
except subprocess.TimeoutExpired: kell(0,'nem lepett ki'); a.kep('f6.png')
h=None
for _ in range(100):
    h=u.FindWindowW('PSVR2Clarity.Control',None)
    if h: break
    time.sleep(.1)
time.sleep(1.5); pid=W.DWORD(); u.GetWindowThreadProcessId(h,C.byref(pid)); uj=ver(EXE); print('uj:',uj,'pid',regi,'->',pid.value)
kell(bool(h) and pid.value!=regi and uj!='build 001','az uj build fut'); kell(open(PR+r'\nvngx_dlss.dll').read()=='nvidia','az NVIDIA DLL maradt'); kell(not os.path.exists(PR+r'\shaders\regi_build.cso') and not os.path.exists(PR+r'\frissites.uj'),'regi shader, atmeneti mappa eltakaritva')
a.h=h; kell(a.ini('nr.vsr')=='3','a beallitasok maradtak'); kell(len(reteg())==2,'a reteg bejegyezve'); a.kep('f7.png'); u.PostMessageW(h,0x10,0,0); time.sleep(1.5); kell(reteg()==[],'bezaras utan semmi nem marad')
# 4. a kovetkezo inditas kitorli a regi fajlokat (.regi), ha az uj build mar tud ilyet
n=len(glob.glob(PR+r'\**\*.regi',recursive=True)); shutil.copy(os.path.join(T,'app','PSVR2Clarity.exe'),EXE); a=Ablak('fr',exe=EXE); time.sleep(1); m=len(glob.glob(PR+r'\**\*.regi',recursive=True)); a.zar(); kell(m==0,'regi fajlok: %d -> %d'%(n,m)); print('hiba:',hiba)
