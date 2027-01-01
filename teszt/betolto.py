from ablak import *
def jatek(d,mit):
    e=dict(os.environ,LOCALAPPDATA=d,XR_RUNTIME_JSON=os.path.join(T,'betolto','hamis.json')); r=subprocess.run([os.path.join(T,'betolto','BetoltoProba.exe')],env=e,cwd=os.path.join(T,'betolto'),capture_output=True,text=True,timeout=20); print('%-26s'%mit,r.stdout.strip(),r.stderr.strip()[:200],'kod',r.returncode)
a=Ablak('betolto'); time.sleep(1.2); jatek(a.d,'ablak nyitva, minden ki:'); a.katt(400,60); time.sleep(.3); jatek(a.d,'DLSS 5 be:'); a.zar(); jatek(a.d,'ablak bezarva:'); print('reteg',reteg())
a=Ablak('betolto'); time.sleep(1.2); u.GetWindowThreadProcessId.argtypes=[W.HWND,C.POINTER(W.DWORD)]; a.p.kill(); a.p.wait(); print('kilove az ablakot (mintha lefagyna):',reteg()); jatek(a.d,'kilove:'); print('utana:',reteg()); jatek(a.d,'kovetkezo jatek:'); a=Ablak('betolto'); time.sleep(1.2); a.zar(); print('ujra nyitva-zarva:',reteg())
