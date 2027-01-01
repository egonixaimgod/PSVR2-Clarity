from ablak import *
import shutil
def f9(): 
    u.keybd_event(0x11,0,0,0); u.keybd_event(0x78,0,0,0); time.sleep(.06); u.keybd_event(0x78,0,2,0); u.keybd_event(0x11,0,2,0); time.sleep(.7)
hiba=0
def kell(ok,m):
    global hiba; hiba+=not ok; print('OK   ' if ok else 'HIBA ',m)
a=Ablak('f9'); time.sleep(1.5); s=lambda:(a.ini('general.enabled'),a.ini('nr.dlss_only'))
a.katt(900,60); kell(s()==('1','1'),'Without be'); f9(); kell(s()[0]=='0','Ctrl+F9: ki %s'%(s(),)); f9(); kell(s()==('1','1'),'Ctrl+F9: vissza ugyanaz %s'%(s(),)); a.katt(400,60); f9(); f9(); kell(s()==('1','0'),'DLSS 5-tel is %s'%(s(),)); a.kep('f9.png')
a.zar(); e=s(); f9(); kell(s()==e,'bezart ablaknal a Ctrl+F9 semmit sem csinal'); kell(subprocess.run('tasklist',capture_output=True,text=True,errors='replace').stdout.count('PSVR2Clar')==0,'semmi nem fut')
# elso inditas: ures mappa, se beallitas, se dll
d=os.path.join(T,'la','ures'); shutil.rmtree(d,ignore_errors=True); os.makedirs(d)
import ablak; ablak.cfg=lambda n,s: d
a=Ablak('ures'); time.sleep(2.5); a.kep('u1.png'); a.katt(400,60); kell(os.path.exists(d+r'\PSVR2Clarity\config.ini'),'sajat beallitasfajl lett'); print({k:a.ini(k) for k in ('general.enabled','nr.dlss_only','nr.style','nr.intensity','nr.local_structure','nr.local_tone','nr.skin_structure','nr.auto_mask','nr.working_scale','nr.passes','nr.dlss_sr','nr.dlss_sr_mode','nr.dlss_rr','nr.vsr','framegen.enabled','foveated.enabled','foveated.width','foveated.outer_scale','foveated.center','post.enabled','general.eye_width','nr.dll')})
a.katt(100,250); time.sleep(4); a.kep('u2.png'); a.zar(); print(os.listdir(d+r'\PSVR2Clarity'),'reteg',reteg(),'kod',a.p.returncode,'hiba',hiba)
