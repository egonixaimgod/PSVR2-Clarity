# az ablak oldalai kepkent a README-hez: kinez.py -> ../kepek/*.png
from ablak import *
K=os.path.join(G,'kepek') if 'G' in globals() else os.path.join(os.path.dirname(T),'kepek'); os.makedirs(K,exist_ok=True)
a=Ablak('kinez',{'nr.dlss_sr':1,'nr.dlss_rr':1,'nr.vsr':4,'framegen.enabled':1,'foveated.enabled':1,'foveated.center':1,'nr.style':1,'nr.local_tone':0}); time.sleep(1.5)
a.katt(900,60); time.sleep(.4)
def ment(n): a.kep('o.png'); Image.open(os.path.join(T,'kep','o.png')).quantize(192,dither=0).save(os.path.join(K,n+'.png'),optimize=True)
ment('jatek')
for _ in range(12): u.SendMessageW(a.h,0x20A,(-120&0xFFFF)<<16,0); time.sleep(.05)
time.sleep(.3); ment('foveated')
a.zar(); os.remove(os.path.join(T,'kep','o.png'))
