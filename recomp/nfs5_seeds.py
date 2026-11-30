"""Entry-point seeds for nfs5.exe beyond the carried-over function list.

usage: nfs5_seeds.py GAME_DIR patches.bin functions.tsv out_secondary.txt
- Porsche.exe secondary entries carried into functions.tsv are moved to the secondary list.
- Places nfs5.dll returns to after a hook: the first original instructions after each patched
  code range, and nfs5.dll dwords that are instruction starts of nfs5.exe (linear sweep).
"""
import sys, json, struct
import pefile
from capstone import Cs, CS_ARCH_X86, CS_MODE_32

game, patches, tsv, out = sys.argv[1:5]
BASE = 0x400000
pe = pefile.PE(f"{game}/nfs5.exe"); img = pe.get_memory_mapped_image()
t = pe.sections[0]; lo, hi = BASE + t.VirtualAddress, BASE + t.VirtualAddress + t.Misc_VirtualSize
md = Cs(CS_ARCH_X86, CS_MODE_32)
starts = set(); off = t.VirtualAddress
while off < t.VirtualAddress + t.Misc_VirtualSize:
    ins = next(md.disasm(img[off:off + 16], BASE + off, 1), None)
    if ins is None: off += 1; continue
    starts.add(ins.address); off += ins.size

seeds = set()
d = open(patches, 'rb').read(); i = 0
while i < len(d):
    a, n = struct.unpack_from('<II', d, i); i += 8 + n
    if not (lo <= a < hi): continue
    found = 0
    for x in range(a + n, a + n + 32):
        if x in starts:
            seeds.add(x); found += 1
            if found == 3: break
dll = pefile.PE(f"{game}/nfs5.dll").get_memory_mapped_image()
seeds |= {v for v in (struct.unpack_from('<I', dll, k)[0] for k in range(len(dll) - 3)) if v in starts}

sec = set(json.load(open('recomp/discovered.json'))['secondary'])
lines = open(tsv).read().splitlines(); keep = [lines[0]]
for l in lines[1:]:
    f = l.split('\t')
    if len(f) > 2 and f[2].startswith('PORSCHE_') and int(f[2][8:], 16) in sec: seeds.add(int(f[0], 16))
    else: keep.append(l)
open(tsv, 'w').write('\n'.join(keep) + '\n')
open(out, 'w').write('\n'.join(f"{s:x}" for s in sorted(seeds)) + '\n')
print(f"secondary seeds: {len(seeds)}")
