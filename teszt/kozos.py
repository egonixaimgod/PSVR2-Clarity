import os,re,subprocess,shutil,time
T=os.path.dirname(os.path.abspath(__file__)); G=os.path.dirname(T); B=os.path.join(G,"source","build"); P=os.path.join(G,"PSVR2Clarity"); AL=os.path.join(T,'alap.ini')
os.environ['NVR_TEST_DESKTOP']=os.path.join(T,'la','asztal'); os.makedirs(os.environ['NVR_TEST_DESKTOP'],exist_ok=True) # a program parancsikonja ide kerul, nem az igazi asztalra
def put(t,sec,k,v):
    nl='\r\n' if '\r\n' in t else '\n'; m=re.search(r'(?ms)^\[%s\]\r?\n(.*?)(?=^\[|\Z)'%re.escape(sec),t)
    if not m: t=t.rstrip()+nl+nl+'[%s]'%sec+nl; m=re.search(r'(?ms)^\[%s\]\r?\n(.*?)(?=^\[|\Z)'%re.escape(sec),t)
    b=m.group(1); o=re.search(r'(?m)^%s=([^\r\n]*)'%re.escape(k),b); b=b[:o.start(1)]+str(v)+b[o.end(1):] if o else '%s=%s%s'%(k,v,nl)+b
    return t[:m.start(1)]+b+t[m.end(1):]
def cfg(name,sets):
    t=open(AL,encoding='utf-8',newline='').read()
    for k,f in (('general.nr_dll','dlssnr'),('nr.dlss_sr_dll','dlss'),('nr.dlss_rr_dll','dlssd'),('nr.vsr_dll','vsr'),('framegen.dlssg_dll','dlssg')): t=put(t,*k.split('.'),os.path.join(P,'nvngx_%s.dll'%f))
    for k,v in sets.items(): t=put(t,*k.rsplit('.',1),v)
    d=os.path.join(T,'la',name); shutil.rmtree(d,ignore_errors=True); os.makedirs(d+r'\PSVR2Clarity'); open(d+r'\PSVR2Clarity\config.ini','w',encoding='utf-8',newline='').write(t)
    c=os.path.join(T,'shadercache')
    if os.path.isdir(c): shutil.copytree(c,d+r'\PSVR2Clarity\shadercache')
    return d
def log(d,pat):
    L=d+r'\PSVR2Clarity\logs'; r=[]
    for f in sorted(os.listdir(L)) if os.path.isdir(L) else []:
        if not f.endswith('.log'): continue
        for l in open(os.path.join(L,f),encoding='utf-8',errors='replace'):
            if re.search(pat,l): r.append(l.strip()[:210])
    return r
def playa(name,sets,kep='video8k.ppm',mp=4,mv=2,own=1,dll=None,env={}):
    d=cfg(name,{'general.enabled':1,**sets}); e=dict(os.environ,LOCALAPPDATA=d,**env)
    a=[os.path.join(T,'playa','PlayaVR.exe'),dll or os.path.join(B,'PSVR2Clarity_XR.dll'),os.path.join(T,'kep',kep),str(mp),str(mv),os.path.join(T,'kep','ki_'+name),str(own)]
    try: r=subprocess.run(a,env=e,capture_output=True,timeout=int(os.environ.get("IDO","60"))); o=r.stdout.decode('utf-8','replace'); rc=r.returncode
    except subprocess.TimeoutExpired as x: o=(x.stdout or b'').decode('utf-8','replace'); rc='IDOTULLEPES'
    return d,o,rc
def bench(name,sets,w=4096,h=4176,frames=60,env={}):
    d=cfg('b_'+name,{'general.enabled':1,**sets}); X='NVR_TEST_'; g=lambda s,k,df: str(sets.get(s+'.'+k,df))
    e=dict(os.environ,LOCALAPPDATA=d,NVR_GAME_EXE='PlayaVR.exe',**{X+'EYE_W':str(w),X+'EYE_H':str(h),X+'BENCH':str(frames),X+'BENCH_STEREO':'1',X+'KEEP':'1',X+'SCALE':g('nr','working_scale','1.0'),X+'CADENCE':g('nr','cadence','1'),X+'FOVEA_W':g('foveated','width','0.445'),X+'FOVEA_H':g('foveated','height','0.407')},**env)
    o=subprocess.run([os.path.join(T,'runst.exe'),os.path.join(B,'PSVR2Clarity_XR.dll')],env=e,capture_output=True,timeout=80).stdout.decode('utf-8','replace'); m=re.search(r'Bench: (.*)',o); return m.group(1) if m else 'NINCS '+o[-300:]
if not os.path.exists(os.path.join(T,'kep','video4k.ppm')): # a nagy probakepek a ket fotobol keszulnek, az elso futaskor
    import sys; subprocess.run([sys.executable,os.path.join(T,'kepek.py')],check=True)
