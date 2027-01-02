import math
# a program ablaka: inditas a beallitasok masolataval, kattintas, kep (csak errol az ablakrol)
import ctypes as C, ctypes.wintypes as W, os, subprocess, time, sys, winreg
from PIL import Image
from kozos import cfg,T
u=C.windll.user32; g=C.windll.gdi32; u.SetProcessDpiAwarenessContext(C.c_void_p(-4))
for f in ('FindWindowW','GetDC','CreateCompatibleDC'): pass
u.FindWindowW.restype=W.HWND; u.GetDC.restype=W.HDC; u.GetDC.argtypes=[W.HWND]; u.ReleaseDC.argtypes=[W.HWND,W.HDC]; u.PrintWindow.argtypes=[W.HWND,W.HDC,W.UINT]; u.SendMessageW.argtypes=[W.HWND,W.UINT,W.WPARAM,W.LPARAM]; u.GetClientRect.argtypes=[W.HWND,C.c_void_p]; u.PostMessageW.argtypes=[W.HWND,W.UINT,W.WPARAM,W.LPARAM]; u.GetDpiForWindow.argtypes=[W.HWND]; u.SetWindowPos.argtypes=[W.HWND,W.HWND,C.c_int,C.c_int,C.c_int,C.c_int,W.UINT]
g.CreateCompatibleDC.restype=W.HDC; g.CreateCompatibleDC.argtypes=[W.HDC]; g.CreateCompatibleBitmap.restype=W.HBITMAP; g.CreateCompatibleBitmap.argtypes=[W.HDC,C.c_int,C.c_int]; g.SelectObject.argtypes=[W.HDC,W.HANDLE]; g.GetDIBits.argtypes=[W.HDC,W.HBITMAP,W.UINT,W.UINT,C.c_void_p,C.c_void_p,W.UINT]; g.DeleteObject.argtypes=[W.HANDLE]; g.DeleteDC.argtypes=[W.HDC]
class Ablak:
    def __init__(s,name='app',sets={},exe=None):
        s.d=cfg(name,sets); e=dict(os.environ,LOCALAPPDATA=s.d)
        si=subprocess.STARTUPINFO(); si.dwFlags=1; si.wShowWindow=4
        s.p=subprocess.Popen([exe or os.path.join(T,'app','PSVR2Clarity.exe')],env=e,startupinfo=si)
        for _ in range(100):
            s.h=u.FindWindowW('PSVR2Clarity.Control',None)
            if s.h: break
            time.sleep(.05)
        assert s.h,'nincs ablak'; u.SetWindowPos(s.h,1,0,0,0,0,0x13); s.k=u.GetDpiForWindow(s.h)/96; time.sleep(.3)
    def katt(s,x,y):
        n=max(0,math.ceil((y-850)/72)) # ami lejjebb van az oldalon: odagorget, kattint, visszagorget
        for _ in range(n): u.SendMessageW(s.h,0x20A,(-120&0xFFFF)<<16,0)
        y-=72*n; l=int(y*s.k)<<16|int(x*s.k); time.sleep(.05*bool(n)); u.SendMessageW(s.h,0x201,1,l); u.SendMessageW(s.h,0x202,0,l); time.sleep(.15)
        for _ in range(n): u.SendMessageW(s.h,0x20A,120<<16,0)
    def kep(s,f):
        r=W.RECT(); u.GetClientRect(s.h,C.byref(r)); w,h=r.right,r.bottom; dc=u.GetDC(None); m=g.CreateCompatibleDC(dc); b=g.CreateCompatibleBitmap(dc,w,h); g.SelectObject(m,b); u.PrintWindow(s.h,m,3)
        class BI(C.Structure): _fields_=[('a',W.DWORD),('w',W.LONG),('h',W.LONG),('p',W.WORD),('bc',W.WORD),('x',W.DWORD*6)]
        i=BI(40,w,-h,1,32); buf=C.create_string_buffer(w*h*4); g.GetDIBits(m,b,0,h,buf,C.byref(i),0); im=Image.frombuffer('RGB',(w,h),buf,'raw','BGRX',0,1); im.save(os.path.join(T,'kep',f)); g.DeleteDC(m); g.DeleteObject(b); u.ReleaseDC(None,dc); return im.size
    def ini(s,k):
        sec,key=k.rsplit('.',1); cur=None
        for l in open(s.d+r'\PSVR2Clarity\config.ini',encoding='utf-8'):
            l=l.strip()
            if l.startswith('['): cur=l[1:-1]
            elif cur==sec and l.startswith(key+'='): return l.split('=',1)[1]
    def zar(s):
        u.PostMessageW(s.h,0x10,0,0); s.p.wait(10)
def reteg():
    o=[]
    for k in (r'SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit',r'SOFTWARE\Khronos\Vulkan\ImplicitLayers'):
        try:
            with winreg.OpenKey(winreg.HKEY_CURRENT_USER,k) as h:
                for i in range(winreg.QueryInfoKey(h)[1]):
                    n,v,_=winreg.EnumValue(h,i)
                    if 'PSVR2Clarity' in n or 'NeuralRendering' in n: o.append((os.path.basename(n),v))
        except OSError: pass
    return o
