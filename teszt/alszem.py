# ugy valaszol, mint a PSVR2 Toolkit 0.2.1 (ipc_protocol.h, 2-es valtozat): a szem jobbra es kicsit fel nez
import os,socket,struct,threading,math,time
def eye(x,y,z): return struct.pack('<?3f?3f?f???f',True,0,0,0,True,x,y,z,True,3.0,True,False,False,0.0)
def hol(): # MOZOG=1: masodpercenkent ketszer ugrik, kozben lassan kovet valamit
    if not os.environ.get('MOZOG'): return -.2,.1
    s=time.time(); k=int(s*2); return .5*math.sin(k*2.4)+.12*math.sin(s*3),.3*math.cos(k*1.7)+.06*math.sin(s*2)
def szolga(c):
    try:
        while True:
            h=c.recv(1024)
            if not h: break
            t,_,n=struct.unpack('<HHi',h[:8])
            if t==2: c.sendall(struct.pack('<HHi',3,0,4)+struct.pack('<BBH',1,0,3))
            elif t==4:
                x,y=hol(); l=math.sqrt(x*x+y*y+.94); e=eye(x/l,y/l,.97/l); assert len(e)==38; c.sendall(struct.pack('<HHi',5,0,76)+e+e)
    except OSError: pass
def indit():
    s=socket.socket(); s.bind(('127.0.0.1',3364)); s.listen(5)
    def f():
        while True:
            try: c,_=s.accept()
            except OSError: return
            threading.Thread(target=szolga,args=(c,),daemon=True).start()
    threading.Thread(target=f,daemon=True).start(); return s
