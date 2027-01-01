# a felhasznalo VALODI beallitasaival megy (a vegen visszairja oket): a telepitett program a parancsikonrol + szemkovetes (hamis Toolkit-szerver) + PLAY'A-helyettes: kapcsolgatas az ablakban, jatek kozben
from ablak import *
import ablak,threading,numpy as np,re,shutil
import alszem,atexit
D=os.environ['LOCALAPPDATA']; ini=D+r'\PSVR2Clarity\config.ini'; ment=open(ini,'rb').read(); atexit.register(lambda: open(ini,'wb').write(ment)); ablak.cfg=lambda n,s: D
import kozos; open(ini,'wb').write(kozos.put(ment.decode('utf-8'),'general','update_notice','0').encode('utf-8')); os.startfile(os.path.join(kozos.P,'PSVR2Clarity.exe')); h=None
for _ in range(100):
    h=u.FindWindowW('PSVR2Clarity.Control',None)
    if h: break
    time.sleep(.05)
a=Ablak.__new__(Ablak); a.h=h; a.d=D; a.k=u.GetDpiForWindow(h)/96; time.sleep(1.5); print('reteg',reteg())
R=os.path.join(kozos.P,'layer','PSVR2Clarity_XR.dll')
p=subprocess.Popen([os.path.join(T,'playa','PlayaVR.exe'),R,os.path.join(T,'kep','video8k.ppm'),'34','2',os.path.join(T,'kep','ki_vegso'),'1'],stdout=subprocess.PIPE,stderr=subprocess.STDOUT); time.sleep(4); a.kep('v0.png')
L=[('DLSS 5 be',(400,60)),('SR 4',(1001,506)),('SR ki',(785,506)),('FG 2x',(877,634)),('FG ki',(810,634)),('Without',(900,60)),('mindketto ki',(900,60))]
for n,(x,y) in L: a.katt(x,y); time.sleep(4); a.kep('v_%d.png'%(1+[q[0] for q in L].index(n))); print(n,'|','el' if p.poll() is None else 'KILEPETT')
o=p.communicate(timeout=30)[0].decode('utf-8','replace'); print('kod',p.returncode,(re.search(r'valodi.*',o) or [''])[0][:110])
u.PostMessageW(h,0x10,0,0); time.sleep(1.5); print('ablak bezarva, reteg',reteg(),'fut meg:',subprocess.run('tasklist',capture_output=True,text=True,errors='replace').stdout.count('PSVR2Clar'))
for f in os.listdir(D+r'\PSVR2Clarity\logs'):
    if 'Playa' in f:
        for l in open(D+r'\PSVR2Clarity\logs\\'+f,encoding='utf-8',errors='replace'):
            if re.search(r'(?i)gate|running|fail|refused|gaze|eye track|made|lost|error|switched off - its',l): print('   ',l.strip()[:170])
