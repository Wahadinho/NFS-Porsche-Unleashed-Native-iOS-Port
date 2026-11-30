import sys,json,pefile,collections
from capstone import *
pe=pefile.PE(sys.argv[1]); B=0x400000; img=pe.get_memory_mapped_image()
r=json.load(open(sys.argv[2])); md=Cs(CS_ARCH_X86,CS_MODE_32)
def dis(va,n=4):
    return "; ".join(f"{i.mnemonic} {i.op_str}" for i in list(md.disasm(img[va-B:va-B+40],va))[:n])
print("== rejected direct call:")
for a,why in r['rejected'].get('call',[]): print(a,why,"|",dis(int(a,16),6))
print("== rejected reloc pointers (sample):")
for a,why in r['rejected']['reloc-pointer'][:25]: print(a,why,"|",dis(int(a,16),3))
