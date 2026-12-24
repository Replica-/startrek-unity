"""repaint the registry of the Bridge Commander Galaxy: USS Dauntless NCC-71879 -> U.S.S. ENTERPRISE NCC-1701-D"""
import pickle, numpy as np
from PIL import Image, ImageDraw, ImageFont
P=pickle.load(open('gal.pickle','rb')); done={}
def arc(im,text,cx,cy,size,adv,curve):
    f=ImageFont.truetype('C:/Windows/Fonts/bahnschrift.ttf',size); n=len(text)
    for i,ch in enumerate(text):
        o=(i-(n-1)/2)*adv; t=Image.new('L',(size*2,size*2)); ImageDraw.Draw(t).text((size,size),ch,font=f,fill=255,anchor='mm')
        t=t.rotate(np.degrees(np.arctan(2*curve*o)),Image.BICUBIC); im.paste((38,40,44),(int(cx+o-size),int(cy-curve*o*o-size)),t)
def blank(im,b):
    a=np.asarray(im).copy(); x0,y0,x1,y1=b; ring=np.concatenate([a[y0-6:y0,x0:x1].reshape(-1,3),a[y1:y1+6,x0:x1].reshape(-1,3)]); a[y0:y1,x0:x1]=np.median(ring,0); return Image.fromarray(a)
for p in P:
    n=p.get('imgname')
    if 'image' in p and 'saucer' in n:
        (h,w),data=p['image']
        if n not in done:
            im=Image.fromarray(np.frombuffer(data,np.uint8).reshape(h,w,3)); im.save('before_%s.png'%n)
            if n.startswith('top'): im=blank(im,(400,528,616,582)); arc(im,'U.S.S. ENTERPRISE',508,541,15,10,.0006); arc(im,'NCC-1701-D',508,563,34,20,.0006)
            else: im=blank(im,(408,262,612,312)); arc(im,'NCC-1701-D',510,284,34,20,-.0006)
            im.save('after_%s.png'%n); done[n]=im.tobytes()
        p['image']=((h,w),done[n])
pickle.dump(P,open('gal2.pickle','wb'))
t=Image.new('RGB',(1200,800))
for i,n in enumerate(done):
    b=(350,480,660,620) if n.startswith('top') else (350,220,660,360)
    for j,k in enumerate(('before','after')): t.paste(Image.open('%s_%s.png'%(k,n)).crop(b).resize((600,271)),(j*600,i*280))
t.save('name.png')
