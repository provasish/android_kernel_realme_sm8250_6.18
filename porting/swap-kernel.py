# swapk.py base.img Image out.img : replace the kernel in a v2 boot image, keep all other sections
import sys,struct,hashlib
def parse(b):
    assert b[:8]==b'ANDROID!'
    ks,ka,rs,ra,ss,sa,ta,ps,ver,osv=struct.unpack_from('<10I',b,8); assert ver==2,ver
    ds,=struct.unpack_from('<I',b,1632); do,=struct.unpack_from('<Q',b,1636); hs,=struct.unpack_from('<I',b,1644); assert hs==1660,hs
    ts,=struct.unpack_from('<I',b,1648)
    o=ps; sec=[]
    for n in (ks,rs,ss,ds,ts):
        sec.append(bytes(b[o:o+n])); assert len(sec[-1])==n
        if len(sec)==4 and n: assert do==o,(do,o)
        o+=(n+ps-1)//ps*ps
    return ps,sec
def ident(sec):
    h=hashlib.sha1()
    for s in sec: h.update(s); h.update(struct.pack('<I',len(s)))
    return h.digest()
b=open(sys.argv[1],'rb').read(); ps,sec=parse(b)
print('base id matches our hash:', b[576:596]==ident(sec),'| sections',[len(s) for s in sec],'| kernel starts',sec[0][:4])
assert b[576:596]==ident(sec)
new=[open(sys.argv[2],'rb').read()]+sec[1:]; assert new[0][56:60]==b'ARMd'
h=bytearray(b[:ps]); struct.pack_into('<I',h,8,len(new[0]))
pad=lambda s: s+b'\0'*(-len(s)%ps)
off=ps+sum(len(pad(s)) for s in new[:3])
if new[3]: struct.pack_into('<Q',h,1636,off)
h[576:608]=ident(new).ljust(32,b'\0')
out=bytes(h)+b''.join(pad(s) for s in new); open(sys.argv[3],'wb').write(out)
ps2,s2=parse(out); assert s2==new and s2[1:]==sec[1:]; print('new image ok',len(out))
