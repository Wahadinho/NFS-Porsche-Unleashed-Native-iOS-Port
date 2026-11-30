# Linear-sweep .text and print one normalized line per instruction (addresses/immediates masked) for diffing builds.
import sys,pefile,re
from capstone import *
pe=pefile.PE(sys.argv[1]); img=pe.get_memory_mapped_image(); s=pe.sections[0]
md=Cs(CS_ARCH_X86,CS_MODE_32); d=img[s.VirtualAddress:s.VirtualAddress+s.Misc_VirtualSize]; off=0; a=0x400000+s.VirtualAddress
out=sys.stdout
while off<len(d):
    got=False
    for i in md.disasm(d[off:off+16],a+off,1):
        got=True; off+=i.size
        out.write(i.mnemonic+" "+re.sub(r'0x[0-9a-f]{5,}','A',i.op_str)+"\n")
    if not got: off+=1; out.write("db\n")
