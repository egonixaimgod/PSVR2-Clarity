# valosag.ppm: hibatlan szemkep (4096x4176 + 512 margo), video8k / video5k: ugyanaz egy 8K / 5.7K SBS 180 fokos, tomoritett videobol
from PIL import Image,ImageFilter
import io,os
K=os.path.join(os.path.dirname(os.path.abspath(__file__)),'kep'); W,H=4096+512,4176
c=Image.open(K+r'\collins.jpg').convert('RGB'); s=Image.open(K+r'\crew.jpg').convert('RGB')
bg=s.resize((W,int(W*s.height/s.width)),Image.LANCZOS); im=Image.new('RGB',(W,H),(60,60,60)); im.paste(bg,(0,0)); im.paste(bg.transpose(Image.FLIP_TOP_BOTTOM),(0,bg.height))
p=c.resize((1500,int(1500*c.height/c.width)),Image.LANCZOS); im.paste(p,(int(4096*.66)-750+40,H//2-760)); im.save(K+r'\valosag.ppm')
for n,r,q in (('video8k',1.13,82),('video5k',1.6,75),('video4k',2.25,75)):
    v=im.resize((round(W/r),round(H/r)),Image.LANCZOS); b=io.BytesIO(); v.save(b,'JPEG',quality=q,subsampling=2); Image.open(b).convert('RGB').resize((W,H),Image.BILINEAR).save(K+'\\%s.ppm'%n)
x=int(4096*.66); im.crop((x-450,H//2-450,x+450,H//2+450)).save(K+r'\nezet.png'); print('kesz')
