import os
A={'nr.dlss_only':1,'nr.dlss_sr':1,'nr.dlss_sr_mode':0,'nr.dlss_rr':1,'framegen.enabled':0,'foveated.enabled':1,'foveated.center':0,'foveated.width':'0.550','foveated.height':'0.504','foveated.roundness':'1.000','foveated.feather':'0.200','foveated.outer_scale':'0.50','foveated.game_vrs':1,'foveated.periphery':1,'post.enabled':0,'game:playavr.exe.post':0,'general.eye_width':4096,'framegen.mode':0}
def F(w,o): return {'foveated.width':w,'foveated.height':round(min(1,w*.916),3),'foveated.outer_scale':o,'foveated.game_vrs':int(o<1)}
V=os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),'PSVR2Clarity','nvngx_vsr.dll')
