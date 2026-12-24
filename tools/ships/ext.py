import struct, zlib, sys
D='D:/development/startrek-unity/cd/data/'
d=open(D+'STTNG.DIR.orig','rb').read(); z=open(D+'STTNG.ZIP','rb')
p=20; idx={}
while d[p:p+4]==b'PK\x01\x02':
    nl,el,cl=struct.unpack_from('<HHH',d,p+28); n=d[p+46:p+46+nl].decode('latin1').lower()
    idx[n]=(struct.unpack_from('<H',d,p+10)[0],struct.unpack_from('<I',d,p+20)[0],struct.unpack_from('<I',d,p+42)[0]); p+=46+nl+el+cl
for n in sys.argv[1:]:
    m,cs,off=idx[n.lower()]; z.seek(off); h=z.read(30); nl,el=struct.unpack_from('<HH',h,26); z.seek(off+30+nl+el); c=z.read(cs)
    open(n.lower(),'wb').write(zlib.decompress(c,-15) if m==8 else c); print(n)
