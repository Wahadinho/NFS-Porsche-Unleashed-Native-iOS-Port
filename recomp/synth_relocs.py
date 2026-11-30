"""Synthesize the relocation table of nfs5.exe (the community rebuild of Porsche.exe, shipped
without relocations) from Porsche.exe.

Both builds have the same section layout; nfs5.exe's code is Porsche.exe's with small insertions.
1. Code: both instruction streams (linear sweep, addresses masked) are aligned with `diff`.
   For every matched instruction pair, a relocated operand field in Porsche.exe marks the same
   field in nfs5.exe as an address.
2. Data (.rdata/.data, same virtual addresses): a Porsche.exe data relocation is carried over
   when nfs5.exe holds an image address at that slot.
3. Unmatched nfs5.exe code (inserted by the patch) and data: an immediate/displacement or dword
   holding an image address counts as an address (heuristic, reported).

usage: synth_relocs.py Porsche.exe nfs5.exe out.json [patch_overlay.bin]
Output: {"relocs": [...], "stats": {...}} (addresses of 4-byte slots in nfs5.exe)
"""
import sys, os, json, subprocess, tempfile, re, struct, collections
import pefile
from capstone import Cs, CS_ARCH_X86, CS_MODE_32

src_path, dst_path, out_path = sys.argv[1:4]
overlay = sys.argv[4] if len(sys.argv) > 4 else None

def load(path, patches=None):
    pe = pefile.PE(path)
    img = bytearray(pe.get_memory_mapped_image())
    if patches:
        d = open(patches, 'rb').read(); i = 0
        while i < len(d):
            addr, n = struct.unpack_from('<II', d, i); i += 8
            img[addr - 0x400000:addr - 0x400000 + n] = d[i:i + n]; i += n
    return pe, bytes(img)

pe_s, img_s = load(src_path)
pe_d, img_d = load(dst_path, overlay)
BASE = 0x400000
SIZE_D = pe_d.OPTIONAL_HEADER.SizeOfImage
md = Cs(CS_ARCH_X86, CS_MODE_32); md.detail = True

src_relocs = set()
for blk in pe_s.DIRECTORY_ENTRY_BASERELOC:
    for e in blk.entries:
        if e.type == 3:
            src_relocs.add(BASE + e.rva)

def sweep(pe, img):
    """linear sweep over executable sections: list of (address, size, normalized text)"""
    out = []
    for s in pe.sections:
        if not s.Characteristics & 0x20000000:
            continue
        lo = s.VirtualAddress; hi = lo + s.Misc_VirtualSize; off = lo
        while off < hi:
            ins = next(md.disasm(img[off:off + 16], BASE + off, 1), None)
            if ins is None:
                out.append((BASE + off, 1, 'db')); off += 1; continue
            out.append((ins.address, ins.size, ins.mnemonic + ' ' + re.sub(r'0x[0-9a-f]{5,}', 'A', ins.op_str)))
            off += ins.size
    return out

S = sweep(pe_s, img_s)
D = sweep(pe_d, img_d)
print(f"instructions: Porsche.exe {len(S)}, nfs5.exe {len(D)}")

tmp = tempfile.mkdtemp()
fa, fb = os.path.join(tmp, 'a'), os.path.join(tmp, 'b')
open(fa, 'w').write('\n'.join(t for _, _, t in S) + '\n')
open(fb, 'w').write('\n'.join(t for _, _, t in D) + '\n')
diff = subprocess.run(['diff', fa, fb], capture_output=True, text=True).stdout

# matched index pairs = everything outside diff hunks
changed_a, changed_b = set(), set()
for line in diff.splitlines():
    m = re.match(r'^(\d+)(?:,(\d+))?([acd])(\d+)(?:,(\d+))?$', line)
    if not m:
        continue
    a1, a2, op, b1, b2 = m.group(1), m.group(2) or m.group(1), m.group(3), m.group(4), m.group(5) or m.group(4)
    if op in 'cd':
        changed_a.update(range(int(a1) - 1, int(a2)))
    if op in 'ca':
        changed_b.update(range(int(b1) - 1, int(b2)))
ia = [i for i in range(len(S)) if i not in changed_a]
ib = [i for i in range(len(D)) if i not in changed_b]
assert len(ia) == len(ib), (len(ia), len(ib))
pairs = list(zip(ia, ib))
print(f"matched instructions: {len(pairs)} ({100 * len(pairs) / len(D):.2f}% of nfs5.exe)")

code_map = {S[i][0]: D[j][0] for i, j in pairs}   # instruction start -> instruction start

def in_image(v):
    return BASE <= v < BASE + SIZE_D

relocs = set()
stats = collections.Counter()
# 1. code: carried over from matched instructions (same encoding length required)
for i, j in pairs:
    a, sz, _ = S[i]; b, szb, _ = D[j]
    if sz != szb:
        stats['matched but different length'] += 1
        continue
    for k in range(sz - 3):
        if a + k in src_relocs:
            slot = b + k
            v = struct.unpack_from('<I', img_d, slot - BASE)[0]
            if in_image(v):
                relocs.add(slot); stats['code: carried over'] += 1
            else:
                stats['code: carried over slot not an address (dropped)'] += 1
# 1b. switch jump tables (data inside .text, so not matched as instructions): for a matched
#     `jmp [table + reg*4]`, the nfs5.exe table has the entries Porsche.exe's table has
from capstone.x86 import X86_OP_MEM, X86_REG_INVALID
disc_src = os.environ.get('SRC_DISCOVERED')
if disc_src:
    tables = {int(k, 16): [int(i) for i in v] for k, v in json.load(open(disc_src))['jump_tables'].items()}
    for i, j in pairs:
        a = S[i][0]; b = D[j][0]
        if not S[i][2].startswith('jmp '):
            continue
        ia_ = next(md.disasm(img_s[a - BASE:a - BASE + 16], a, 1)); ib_ = next(md.disasm(img_d[b - BASE:b - BASE + 16], b, 1))
        oa, ob = ia_.operands[0], ib_.operands[0]
        if oa.type != X86_OP_MEM or ob.type != X86_OP_MEM or oa.mem.scale != 4 or oa.mem.base != X86_REG_INVALID:
            continue
        tp, tn = oa.mem.disp & 0xffffffff, ob.mem.disp & 0xffffffff
        if tp not in tables:
            continue
        for idx in tables[tp]:
            slot = tn + 4 * idx
            v = struct.unpack_from('<I', img_d, slot - BASE)[0]
            if in_image(v):
                relocs.add(slot); stats['jump table entries'] += 1
            else:
                stats['jump table entry not an address (dropped)'] += 1
# 3a. unmatched code: operand fields holding image addresses
unmatched = set(range(len(D))) - set(ib)
for j in unmatched:
    a, sz, _ = D[j]
    ins = next(md.disasm(img_d[a - BASE:a - BASE + 16], a, 1), None)
    if ins is None:
        continue
    for field in (ins.imm_offset, ins.disp_offset):
        if field and field + 4 <= sz:
            v = struct.unpack_from('<I', img_d, a - BASE + field)[0]
            if in_image(v):
                relocs.add(a + field); stats['code: heuristic (unmatched instruction)'] += 1
# 2/3b. data
src_data = {r for r in src_relocs}
for s in pe_d.sections:
    if s.Characteristics & 0x20000000:
        continue
    lo = BASE + s.VirtualAddress; hi = lo + max(s.Misc_VirtualSize, 0)
    for slot in range(lo, hi - 3):
        v = struct.unpack_from('<I', img_d, slot - BASE)[0]
        if slot in src_data:
            if in_image(v):
                relocs.add(slot); stats['data: carried over'] += 1
            else:
                stats['data: carried over slot not an address (dropped)'] += 1
        elif slot % 4 == 0 and in_image(v):
            # not a relocation in Porsche.exe at the same place: only accept if the original held a
            # different value here (i.e. this is new/moved data), never plain numbers that matched
            vs = struct.unpack_from('<I', img_s, slot - BASE)[0] if slot - BASE + 4 <= len(img_s) else None
            if vs != v and (vs is None or not in_image(vs)):
                relocs.add(slot); stats['data: heuristic (new data)'] += 1
print(dict(stats))
json.dump({'relocs': sorted(relocs), 'stats': stats, 'code_map_size': len(code_map)}, open(out_path, 'w'))
# function seeds (Ghidra's list for Porsche.exe) carried over to nfs5.exe addresses
gt = os.environ.get('GHIDRA_TSV')
if gt:
    lines = open(gt).read().splitlines()
    out = [lines[0]]; lost = 0
    for l in lines[1:]:
        a = int(l.split('\t')[0], 16)
        if a in code_map: out.append(f"{code_map[a]:x}" + l[len(l.split('\t')[0]):])
        else: lost += 1
    open(out_path.replace('.json', '_functions.tsv'), 'w').write('\n'.join(out) + '\n')
    print(f"function seeds mapped: {len(out) - 1}, not mapped: {lost}")
    # plus every entry point the (complete) Porsche.exe discovery found
    if disc_src:
        dd = json.load(open(disc_src)); have = {l.split('\t')[0] for l in out[1:]}
        added = 0; lost2 = 0
        for a in dd['primary'] + dd['secondary']:
            if a in code_map:
                h = f"{code_map[a]:x}"
                if h not in have: out.append(h + "\t0\tPORSCHE_" + f"{a:x}" + "\tunknown\t0\tfalse"); have.add(h); added += 1
            else: lost2 += 1
        open(out_path.replace('.json', '_functions.tsv'), 'w').write('\n'.join(out) + '\n')
        print(f"Porsche.exe entries added: {added}, not mapped: {lost2}")
print(f"{len(relocs)} relocation slots -> {out_path}")
