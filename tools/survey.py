# Recursive-descent survey of Porsche.exe: function count, instruction classes, indirect branches.
import sys, pefile, collections
from capstone import *
from capstone.x86 import *
pe=pefile.PE(sys.argv[1]); base=pe.OPTIONAL_HEADER.ImageBase
img=pe.get_memory_mapped_image()
def sec(va):
    for s in pe.sections:
        if s.VirtualAddress<=va-base<s.VirtualAddress+max(s.Misc_VirtualSize,s.SizeOfRawData): return s.Name.rstrip(b'\0').decode()
code_secs=[s for s in pe.sections if s.Characteristics&0x20000000]
def is_code(va): return any(s.VirtualAddress<=va-base<s.VirtualAddress+s.Misc_VirtualSize for s in code_secs)
relocs=[]
if hasattr(pe,'DIRECTORY_ENTRY_BASERELOC'):
    for b in pe.DIRECTORY_ENTRY_BASERELOC:
        for e in b.entries:
            if e.type==3: relocs.append(e.rva+base)
print("code sections:",[s.Name for s in code_secs],"relocs:",len(relocs))
# pointers to code found in relocated slots
ptr_targets=collections.Counter()
for r in relocs:
    v=pe.get_dword_at_rva(r-base)
    if is_code(v): ptr_targets[(sec(r),)] +=1
print("reloc slots pointing into code, by slot section:",dict(ptr_targets))
md=Cs(CS_ARCH_X86,CS_MODE_32); md.detail=True
seeds={base+pe.OPTIONAL_HEADER.AddressOfEntryPoint}
# data-section code pointers = vtables/callbacks/jumptables -> candidate entries
for r in relocs:
    v=pe.get_dword_at_rva(r-base)
    if is_code(v) and not is_code(r): seeds.add(v)
funcs=set(seeds); work=list(seeds); seen=set(); stats=collections.Counter(); groups=collections.Counter()
indirect_call=0; indirect_jmp=0; jt=0
while work:
    f=work.pop(); q=[f]
    while q:
        a=q.pop()
        if a in seen or not is_code(a): continue
        off=a-base
        for ins in md.disasm(img[off:off+16*4096],a):
            if ins.address in seen: break
            seen.add(ins.address); stats['insn']+=1
            for g in ins.groups: groups[md.group_name(g)]+=1
            if ins.mnemonic.startswith('f') : stats['x87']+=1
            m=ins.mnemonic
            if m=='call':
                op=ins.operands[0]
                if op.type==X86_OP_IMM:
                    if op.imm not in funcs: funcs.add(op.imm); work.append(op.imm)
                else: indirect_call+=1
            elif m=='jmp' or m.startswith('j') or m in('loop','jecxz'):
                op=ins.operands[0]
                if op.type==X86_OP_IMM: q.append(op.imm)
                else:
                    indirect_jmp+=1
                if m=='jmp': break
            elif m in('ret','retf','int3','hlt'): break
import json; json.dump(sorted(funcs),open(sys.argv[2],"w")) if len(sys.argv)>2 else None
print("functions found:",len(funcs),"instructions:",stats['insn'],"x87 insns:",stats['x87'])
print("indirect calls:",indirect_call,"indirect jmps:",indirect_jmp)
print("insn groups:",{k:v for k,v in groups.most_common() if k not in('branch_relative','jump','call','ret','int','privilege','not64bitmode','mode32','mode64')})
tot=sum(s.Misc_VirtualSize for s in code_secs)
print("code bytes covered: %d / %d (%.1f%%)"%(len(seen)*0, tot,0) if False else "")
