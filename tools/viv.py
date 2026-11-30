"""List or extract EA BIGF (.viv) archives.  usage: viv.py ARCHIVE [OUT_DIR]"""
import sys, struct, os
def read(path):
    d=open(path,'rb').read()
    if d[:2]==b'\xc0\xfb':  # compact EA archive: u16 hdr, u16 count, u24 offset, u24 size, name
        hdr,count=struct.unpack('>HH',d[2:6]); p=6; out=[]
        for _ in range(count):
            off=int.from_bytes(d[p:p+3],'big'); size=int.from_bytes(d[p+3:p+6],'big'); p+=6
            e=d.index(b'\0',p); name=d[p:e].decode('latin-1'); p=e+1
            assert off+size<=len(d), (name,off,size)
            out.append((name,off,size))
        return d,len(d),out
    assert d[:4]==b'BIGF', "not a BIGF/C0FB archive"
    total,count,hdr=struct.unpack('>III',d[4:16])
    p=16; out=[]
    for _ in range(count):
        off,size=struct.unpack('>II',d[p:p+8]); p+=8
        e=d.index(b'\0',p); name=d[p:e].decode('latin-1'); p=e+1
        assert off+size<=len(d), (name,off,size)
        out.append((name,off,size))
    return d,total,out
if __name__=='__main__':
    d,total,ents=read(sys.argv[1])
    print(f"{sys.argv[1]}: {len(ents)} files, header total={total}, actual={len(d)}")
    for n,o,s in ents:
        print(f"  {o:10d} {s:10d}  {n}")
        if len(sys.argv)>2:
            dst=os.path.join(sys.argv[2],os.path.basename(n.replace('\\','/')))
            os.makedirs(sys.argv[2],exist_ok=True); open(dst,'wb').write(d[o:o+s])
