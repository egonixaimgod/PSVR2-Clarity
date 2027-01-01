from ablak import *
a=Ablak('app'); time.sleep(2.5); print('meret',a.kep('ab1.png'),'dpi',a.k,'reteg',reteg())
a.katt(100,150); a.kep('ab2.png'); a.katt(100,200); a.kep('ab3.png'); a.katt(100,250); a.kep('ab4.png')
print({k:a.ini(k) for k in ('general.enabled','general.fork_rev','nr.preset','nr.style','nr.local_tone','nr.skin_structure','nr.auto_mask','nr.dlss_only','game:playavr.exe.post','game:playavr.exe.eye_width')})
a.zar(); print('zaras utan reteg',reteg(),'kod',a.p.returncode)
