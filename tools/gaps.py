# Classify the bytes of the code sections that discovery did not decode.
import sys,json,pefile,collections
from capstone import *
pe=pefile.PE(sys.argv[1]);B=0x400000;img=pe.get_memory_mapped_image()
r=json.load(open(sys.argv[2]))
md=Cs(CS_ARCH_X86,CS_MODE_32)
relocs=set()
for b in pe.DIRECTORY_ENTRY_BASERELOC:
    for e in b.entries:
        if e.type==3: relocs.add(B+e.rva)
# rebuild covered bytes by re-decoding known insn starts is expensive; discover stores none -> recompute from functions? use owner map dumped
cov=bytearray(open(sys.argv[3],'rb').read())  # coverage bitmap, 1 byte per code byte
lo=B+0x1000
gaps=[];i=0
while i<len(cov):
    if cov[i]==0:
        j=i
        while j<len(cov) and cov[j]==0: j+=1
        gaps.append((lo+i,lo+j)); i=j
    else: i+=1
cls=collections.Counter(); sizes=collections.Counter(); samples=collections.defaultdict(list)
for a,b in gaps:
    d=img[a-B:b-B]
    if all(x in (0xcc,0x90) for x in d): k='padding'
    elif all(x==0 for x in d): k='zeros'
    elif any(s in relocs for s in range(a,b)) and sum(1 for s in range(a,b) if s in relocs)*4 >= (b-a)*0.5: k='pointer-table'
    else:
        # does it decode cleanly as code until a ret/jmp?
        ok=True; n=0
        for ins in md.disasm(d,a):
            n+=ins.size
        k='decodable' if n==len(d) else 'other-data'
    cls[k]+=1; sizes[k]+=b-a
    if len(samples[k])<6: samples[k].append((hex(a),b-a))
for k in cls: print(f"{k:14} gaps={cls[k]:5} bytes={sizes[k]:7}  e.g. {samples[k]}")
