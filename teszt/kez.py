# az egermutato: kez azon, amire kattintani lehet, nyil mashol. kez.py: az ellenorzes; kez.py terkep jatek|jatek2|kinezet|post|dll: kepre rajzolja, hol kez (kep/kez_*.png, 25 mp)
# (az egergomb felengedese lenyomas nelkul nem kattint, de odateszi az egeret es azonnal rajzol: a valodi egerhez nem kell nyulni)
from ablak import *
from PIL import ImageDraw
k32=C.windll.kernel32; u.LoadCursorW.restype=C.c_void_p; u.LoadCursorW.argtypes=[C.c_void_p,C.c_void_p]; u.GetCursor.restype=C.c_void_p; u.GetWindowThreadProcessId.argtypes=[W.HWND,C.c_void_p]
KEZ,NYIL=u.LoadCursorW(None,32649),u.LoadCursorW(None,32512); hiba=0
def kell(ok,mit):
    global hiba; hiba+=not ok; print('OK   ' if ok else 'HIBA ',mit,flush=True)
def csatol(a): u.SetWindowPos(a.h,1,0,0,0,0,0x13); m=W.MSG(); u.PeekMessageW(C.byref(m),None,0,0,0); assert u.AttachThreadInput(k32.GetCurrentThreadId(),u.GetWindowThreadProcessId(a.h,None),1) # a masik ablak mutatoja is latszik; az ablak hatul van, a valodi eger ne szoljon bele
def hol(a,x,y): return int(y*a.k)<<16|int(x*a.k)
def nev(): c=u.GetCursor(); return 'kez' if c==KEZ else 'nyil' if c==NYIL else hex(c or 0)
def mutat(a,x,y): u.SendMessageW(a.h,0x202,0,hol(a,x,y)); return nev()
def gorget(a,n): [u.SendMessageW(a.h,0x20A,((-120 if n>0 else 120)&0xFFFF)<<16,0) for _ in range(abs(n))]
def nez(a,hely,mit,kell_=None):
    for x,y,v in hely:
        n=max(0,math.ceil((y-850)/72)); gorget(a,n); time.sleep(.03*bool(n)); m=mutat(a,x,y-72*n); gorget(a,-n); kell(m==v,'%s (%d, %d): %s'%(mit,x,y,m))
def terkep(a,f,lx=32,ly=22):
    w,h=a.kep(f); im=Image.open(os.path.join(T,'kep',f)); d=ImageDraw.Draw(im); t=time.time(); n=0
    for y in range(ly//2,int(h/a.k),ly):
        for x in range(214,int(w/a.k),lx):
            n+=1; z=mutat(a,x,y)=='kez'; r=4 if z else 1; d.ellipse([x*a.k-r,y*a.k-r,x*a.k+r,y*a.k+r],fill=(255,0,255) if z else (120,120,120))
    im.save(os.path.join(T,'kep',f)); print(f,n,'pont','%.1f s'%(time.time()-t),flush=True)
if __name__=='__main__':
    a=Ablak('kez'); time.sleep(1); csatol(a)
    if sys.argv[1:2]==['terkep']:
        n=sys.argv[2]; i={'kinezet':1,'post':2,'dll':3}.get(n,0); a.katt(100,100+50*i); time.sleep(.3)
        if n=='jatek2': gorget(a,12)
        if n=='dll': time.sleep(3)
        terkep(a,'kez_%s.png'%n); a.zar(); sys.exit()
    r=W.RECT(); u.GetClientRect(a.h,C.byref(r)); w,H=r.right/a.k,r.bottom/a.k
    varj=lambda: (time.sleep(.15),nev())[1]
    nez(a,[(100,35,'kez'),(100,100,'kez'),(100,250,'kez'),(100,H-84,'kez'),(100,H-36,'kez'),(100,400,'nyil'),(100,H-150,'nyil')],'oldalsav')
    nez(a,[(400,60,'kez'),(900,60,'kez'),(600,135,'nyil'),(600,195,'nyil'),(324,250,'kez'),(500,378,'kez'),(785,506,'kez'),(500,506,'nyil'),(810,634,'kez'),(734,762,'kez'),(500,890,'kez'),(320,975,'kez'),(652,964,'kez'),(884,964,'kez'),(600,1040,'nyil')],'Jatek')
    # a mozdulatlan eger alatt valtozik az oldal
    mutat(a,500,378); gorget(a,12); time.sleep(.1); gorget(a,-12); kell(varj()=='kez','gorgetes oda-vissza'); mutat(a,600,195); k=nev(); gorget(a,3); kell((k,varj())==('nyil','kez'),'odagorditett kapcsolo alatt kez'); gorget(a,-3); kell(varj()=='nyil','visszagorgetve nyil')
    # a Windows kerdese (WM_SETCURSOR): a kez marad, a cimsoron nyil
    mutat(a,400,60); u.SetCursor(C.c_void_p(NYIL)); v=u.SendMessageW(a.h,0x20,a.h,0x200<<16|1); kell((v,nev())==(1,'kez'),'WM_SETCURSOR az ablakban: kez'); u.SendMessageW(a.h,0x20,a.h,0x200<<16|2); kell(nev()=='nyil','WM_SETCURSOR a cimsoron: nyil'); u.SendMessageW(a.h,0x20,a.h,0x200<<16|1); kell(nev()=='kez','vissza az ablakba: kez') # (a valodi eger minden mozdulata kuld ilyet)
    # huzas
    a.katt(100,150); time.sleep(.3); e=a.ini('nr.intensity'); mutat(a,382,400); u.SendMessageW(a.h,0x201,1,hol(a,382,400)); u.SendMessageW(a.h,0x200,1,hol(a,420,700)); k=varj(); kell(k=='kez','csuszka huzasa kozben a csuszkan kivul is: '+k); kell(mutat(a,420,700)=='nyil','elengedve nyil'); kell(a.ini('nr.intensity')!=e,'a csuszka allitott')
    u.SendMessageW(a.h,0x201,1,hol(a,600,135)); u.SendMessageW(a.h,0x200,1,hol(a,400,60)); kell(varj()=='nyil','uresen lenyomva, gomb fole huzva nyil'); kell(mutat(a,400,60)=='kez' and a.ini('general.enabled')=='0','ott elengedve kez, de nem kattint')
    nez(a,[(785,196,'kez'),(652,400,'kez'),(368,770,'kez'),(700,770,'nyil')],'DLSS 5 kinezete')
    a.katt(100,200); time.sleep(.3); nez(a,[(450,332,'nyil'),(500,514,'kez')],'Post-processing kikapcsolva'); a.katt(500,196); nez(a,[(450,332,'kez'),(900,414,'kez')],'Post-processing bekapcsolva')
    a.zar()
    # a kerdes az uj buildrol: la/kez001.exe (VERZIO=1 bash build.sh, a PSVR2Clarity.exe masolata)
    import shutil; X=os.path.join(T,'la','kez001.exe'); P1=os.path.join(T,'la','kez prog')
    if os.path.exists(X):
        shutil.rmtree(P1,ignore_errors=True); shutil.copytree(os.path.join(T,'app'),P1); shutil.copy(X,P1+r'\PSVR2Clarity.exe')
        a=Ablak('kez1',{'general.update_notice':1},exe=P1+r'\PSVR2Clarity.exe'); csatol(a); time.sleep(3); x,y=(w-460)/2,(H-262)/2
        nez(a,[(x+100,y+155,'kez'),(x+400,y+220,'kez'),(x+250,y+220,'kez'),(x+200,y+40,'nyil'),(400,60,'nyil'),(100,100,'nyil'),(100,H-84,'nyil')],'kerdezo ablak')
        mutat(a,x+400,y+220); a.katt(x+400,y+220); nez(a,[(100,100,'kez'),(400,60,'kez')],'bezarva'); a.zar(); shutil.rmtree(P1)
    else: print('a kerdezo ablak kimaradt: nincs la/kez001.exe')
    kell(reteg()==[],'bezaras utan semmi nem marad'); print('hiba:',hiba)
