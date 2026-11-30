"""Code discovery for Porsche.exe.

Builds the authoritative set of function entry points and switch jump tables
that the static recompiler will translate.

Safety rule: over-including an entry point only costs code size, while
missing one makes the game abort at runtime with a logged address (never
silent misbehaviour). So we accept every candidate that decodes to valid,
non-overlapping code, and we report everything we reject.

usage: discover.py IMAGE.exe|dll ghidra_functions.tsv|- out.json
"""
import sys, os, json, collections
import pefile
from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_REG_INVALID

exe, ghidra_tsv, out_path = sys.argv[1:4]
# addresses proven (by an earlier run) to be data referenced through a
# displacement; never seed them as functions. Filled automatically below.
BLACKLIST = {int(x, 16) for x in sys.argv[4].split(',')} if len(sys.argv) > 4 and sys.argv[4] else set()
pe = pefile.PE(exe)
BASE = pe.OPTIONAL_HEADER.ImageBase
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import image as _image
img = _image.mapped_image(pe)
def code_end(s):
    """end of a code section: VirtualSize, extended over non-zero bytes a patch appended in the raw slack"""
    end = s.VirtualAddress + s.Misc_VirtualSize
    raw = s.get_data()
    last = len(raw.rstrip(b'\0'))
    return max(end, s.VirtualAddress + last)
CODE = [(BASE + s.VirtualAddress, BASE + code_end(s))
        for s in pe.sections if s.Characteristics & 0x20000000]   # patches may add code past VirtualSize

# NFS_EXTERNAL=lo-hi[,lo-hi]: address ranges of other recompiled modules (the patch DLL the exe was
# hooked into). Calls/jumps there are external, like imports: dispatched at runtime.
EXTERNAL = [tuple(int(x, 16) for x in r.split('-')) for r in os.environ.get('NFS_EXTERNAL', '').split(',') if r]
def is_external(va):
    return any(lo <= va < hi for lo, hi in EXTERNAL)

def is_code(va):
    return any(lo <= va < hi for lo, hi in CODE)

def dword(va):
    return int.from_bytes(img[va - BASE:va - BASE + 4], 'little')

# Every relocated slot holds an absolute address: the ground truth for pointers.
reloc_slots = _image.reloc_slots(pe)   # from the PE, or synthesized (NFS_RELOCS)
# A slot loaded at the preferred base holds an address inside the image. Slots that do not are
# stale: a binary patch overwrote the instruction there (seen in the patched Glide THRASH driver).
_size = pe.OPTIONAL_HEADER.SizeOfImage
stale_relocs = sorted(a for a in reloc_slots if not (BASE <= dword(a) < BASE + _size))
reloc_slots -= set(stale_relocs)
print(f"stale relocations (slot not holding an image address, patched over): {len(stale_relocs)} {[hex(a) for a in stale_relocs[:10]]}")

import_thunks = {}
for d in pe.DIRECTORY_ENTRY_IMPORT:
    for i in d.imports:
        import_thunks[i.address] = f"{d.dll.decode()}!{(i.name or b'#%d' % i.ordinal).decode()}"

md = Cs(CS_ARCH_X86, CS_MODE_32)
md.detail = True

insn_at = {}          # address -> (size, mnemonic)
owner = {}            # every byte covered by a decoded instruction -> insn start
provenance = {}       # insn start -> (seed entry, seed source)
functions = set()
entry_sources = collections.defaultdict(set)   # entry -> {'entry','call','ghidra','reloc-pointer','unreferenced','pointer-into-code'}
pointer_slots = collections.defaultdict(set)   # code address -> relocated slots holding it
jump_tables = {}      # table address -> list of targets
problems = collections.defaultdict(list)

def decode_one(va):
    off = va - BASE
    for ins in md.disasm(img[off:off + 16], va, 1):
        return ins
    return None

def conflicts(va, size):
    """True if [va, va+size) overlaps a different, already-decoded instruction."""
    for b in range(va, va + size):
        o = owner.get(b)
        if o is not None and o != va:
            return True
    return False

unusual_tables = []  # tables needing skipped/negative indices, reported for audit

def try_jump_table(ins, local_owner):
    """jmp dword ptr [reg*4 + TABLE] -> {index: target} from relocated slots.

    Plain tables start at index 0. Hand-written CRT memcpy/memmove uses two
    variants: tables whose first 1-3 entries are never indexed (and overlap the
    jmp), and tables indexed by -4..-1. Slots that belong to an instruction
    (e.g. the jmp's own displacement) are never table entries."""
    op = ins.operands[0]
    if op.type != X86_OP_MEM or op.mem.base != X86_REG_INVALID or op.mem.scale != 4:
        return None
    table = op.mem.disp & 0xffffffff

    def entry_ok(i):
        slot = table + 4 * i
        if slot not in reloc_slots or not is_code(dword(slot)):
            return False
        return not any(x in owner or x in local_owner or ins.address <= x < ins.address + ins.size
                       for x in range(slot, slot + 4))

    for first in (0, 1, 2, 3, -4):
        if entry_ok(first):
            break
    else:
        return table, {}
    cases = {}
    i = first
    while entry_ok(i) and (first >= 0 or i < 0):
        cases[i] = dword(table + 4 * i)
        i += 1
    if first != 0:
        unusual_tables.append((ins.address, table, sorted(cases)))
    return table, cases

def reloc_mismatch(ins):
    """A relocated slot inside an instruction must be exactly its 32-bit
    displacement or immediate field; otherwise we are decoding data."""
    for slot in range(ins.address, ins.address + ins.size):
        if slot in reloc_slots:
            rel = slot - ins.address
            if not ((ins.disp_size == 4 and rel == ins.disp_offset) or
                    (ins.imm_size == 4 and rel == ins.imm_offset)):
                return True
    return False

data_bytes = set()   # bytes known to be jump-table data
data_refs = set()    # code-section addresses that instructions read/write as data
disp_slots = set()   # relocated slots that are memory displacements: always data references
imm_slots = set()    # relocated slots that are 32-bit immediates: may be code pointers

def m_is_not_jmp(ins):
    return ins.mnemonic != 'jmp'

def explore(entry, provisional, source=''):
    """Recursive descent from entry. With provisional=True, nothing is
    committed unless the whole reachable body decodes cleanly."""
    local_insn, local_owner, local_calls, local_tables = {}, {}, set(), {}
    local_disp, local_imm = set(), set()
    work, seen = [entry], set()
    while work:
        va = work.pop()
        while True:
            if va in seen or va in insn_at:
                break
            if is_external(va):
                break   # jump into another module: an external tail call
            if not is_code(va):
                return f"flows out of code at {va:#x}"
            ins = decode_one(va)
            if ins is None:
                return f"invalid instruction at {va:#x}"
            if reloc_mismatch(ins):
                return f"decodes over pointer data at {va:#x}"
            if any(b in data_bytes for b in range(va, va + ins.size)):
                return f"decodes over a jump table at {va:#x}"
            if conflicts(va, ins.size) or any(local_owner.get(b, va) != va for b in range(va, va + ins.size)):
                o = next((owner[b] for b in range(va, va + ins.size) if b in owner and owner[b] != va), None)
                who = provenance.get(o, ('?', '?')) if o is not None else ('self', '')
                return f"overlaps another instruction at {va:#x} (owned by insn {o and hex(o)} from seed {who[0] if isinstance(who[0], str) else hex(who[0])}/{who[1]})"
            seen.add(va)
            if ins.disp_size == 4:
                local_disp.add(va + ins.disp_offset)
            if ins.imm_size == 4:
                local_imm.add(va + ins.imm_offset)
            for op in ins.operands:
                if op.type == X86_OP_MEM and is_code(op.mem.disp & 0xffffffff) and m_is_not_jmp(ins):
                    data_refs.add(op.mem.disp & 0xffffffff)
            local_insn[va] = (ins.size, ins.mnemonic)
            for b in range(va, va + ins.size):
                local_owner[b] = va
            m = ins.mnemonic
            nxt = va + ins.size
            if m == 'call':
                op = ins.operands[0]
                if op.type == X86_OP_IMM:
                    tgt = op.imm & 0xffffffff
                    if is_external(tgt):
                        pass   # call into another module
                    elif not is_code(tgt):
                        return f"call outside code at {va:#x}"
                    else:
                        local_calls.add(tgt)
                va = nxt
                continue
            if m == 'jmp':
                op = ins.operands[0]
                if op.type == X86_OP_IMM:
                    work.append(op.imm & 0xffffffff)
                elif op.type == X86_OP_MEM and (op.mem.disp & 0xffffffff) in import_thunks:
                    pass  # tail call to an import
                else:
                    jt = try_jump_table(ins, local_owner)
                    if jt and jt[1]:
                        local_tables[jt[0]] = jt[1]
                        work.extend(jt[1].values())
                    elif jt is not None:
                        return f"unresolved jump table at {va:#x}"
                break
            if m.startswith('j') or m in ('loop', 'loope', 'loopne', 'jecxz'):
                work.append(ins.operands[0].imm & 0xffffffff)
                va = nxt
                continue
            if m in ('ret', 'retf', 'hlt', 'int3', 'ud2'):
                break
            va = nxt
    # commit
    insn_at.update(local_insn)
    owner.update(local_owner)
    for a in local_insn:
        provenance[a] = (entry, source)
    jump_tables.update(local_tables)
    disp_slots.update(local_disp)
    imm_slots.update(local_imm)
    for t, cases in local_tables.items():
        for i in cases:
            data_bytes.update(range(t + 4 * i, t + 4 * i + 4))
    return local_calls

def add_function(va, source, provisional):
    entry_sources[va].add(source)
    if va in functions:
        return True
    res = explore(va, provisional, source)
    if isinstance(res, str):
        problems[source].append((va, res))
        entry_sources[va].discard(source)
        return False
    functions.add(va)
    pending.extend((c, 'call', False) for c in res)
    return True

pending = [(BASE + pe.OPTIONAL_HEADER.AddressOfEntryPoint, 'entry', False)]

def drain():
    while pending:
        va, src, prov = pending.pop()
        add_function(va, src, prov)

# 1. Direct control flow from the entry point: highest confidence.
drain()
# 2. Exported functions (DLLs) and Ghidra's functions ('-' = no Ghidra seeds).
if hasattr(pe, 'DIRECTORY_ENTRY_EXPORT'):
    for e in pe.DIRECTORY_ENTRY_EXPORT.symbols:
        if is_code(BASE + e.address):
            pending.append((BASE + e.address, 'export', False))
    drain()
if ghidra_tsv != '-':
    for line in open(ghidra_tsv).read().splitlines()[1:]:
        pending.append((int(line.split('\t')[0], 16), 'ghidra', True))
drain()
# 2b. NFS_SECONDARY_SEEDS=<file of hex addresses>: places a patch DLL jumps back to (after its hook)
#     inside existing functions. They become secondary entries (labels callable from outside), so
#     loops through them stay inside one C function.
if os.environ.get('NFS_SECONDARY_SEEDS'):
    for line in open(os.environ['NFS_SECONDARY_SEEDS']).read().split():
        pending.append((int(line, 16), 'patch-return', True))
    drain()
# 3. Relocated pointers into code (vtables, callbacks, push offset func, ...).
#    A relocated value is a possible function pointer only when it is an
#    immediate operand or sits in data. Memory displacements ([table + eax])
#    are data references (e.g. byte-index switch tables in .text) and
#    jump-table entries are case labels: neither starts a function.
def pointer_candidates(allow_uncovered_text):
    jt = {t + 4 * i for t, cases in jump_tables.items() for i in cases}
    for slot in sorted(reloc_slots):
        v = dword(slot)
        if not is_code(v) or slot in jt or slot in disp_slots:
            continue
        if is_code(slot) and slot not in imm_slots:
            if slot in owner or not allow_uncovered_text:
                continue   # inside an instruction but not its immediate, or not decided yet
        yield slot, v

seeded_from = {}
tried = set()
def seed_pointers(allow_uncovered_text):
    n = 0
    for slot, v in pointer_candidates(allow_uncovered_text):
        pointer_slots[v].add(slot)
        if v in functions or v in tried or v in BLACKLIST:
            continue
        tried.add(v)
        seeded_from.setdefault(v, slot)
        if v not in insn_at:
            pending.append((v, 'reloc-pointer', True)); n += 1
        else:
            # pointer to an already-decoded instruction: must be callable indirectly
            functions.add(v); entry_sources[v].add('pointer-into-code'); n += 1
    drain()
    return n

while seed_pointers(False):
    pass
# every seed must still be justified now that all code is decoded
wrong = [(hex(v), hex(sl)) for v, sl in seeded_from.items() if sl in disp_slots or (is_code(sl) and sl in owner and sl not in imm_slots)]
print(f"pointer seeds later found to be data references: {len(wrong)} (must be 0) {wrong[:5]}")
jt_slots = {t + 4 * i for t, cases in jump_tables.items() for i in cases}

# 4. Unreferenced but valid-looking code (dead library code). Harmless to
#    include; skipped when the gap holds pointers or is referenced as data.
FILLERS = [bytes.fromhex(h) for h in ('8da42400000000', '8d642400', '8d4900', '8bff', '8bc0', '90', 'cc')]
def gap_starts():
    for lo, hi in CODE:
        a = lo
        while a < hi:
            if a in owner or a in data_bytes:
                a += 1
                continue
            b = a
            while b < hi and b not in owner and b not in data_bytes:
                b += 1
            x = a
            while x < b:
                f = next((f for f in FILLERS if img[x - BASE:x - BASE + len(f)] == f and x + len(f) <= b), None)
                if not f:
                    break
                x += len(f)
            if x < b:
                yield x, b
            a = b
unreferenced_seeds = 0
for start, end in list(gap_starts()):
    # Relocations inside the gap are fine: explore() accepts the code only if
    # every relocation lands exactly on an address field of an instruction.
    if start in data_refs:
        continue
    if any(d in data_refs for d in range(start, end)):
        continue
    unreferenced_seeds += 1
    pending.append((start, 'unreferenced', True))
drain()
print(f"unreferenced gap seeds tried: {unreferenced_seeds}")

# 3b. Pointers stored in data tables inside .text (only now, when all code
#     reachable any other way is decoded, can such a slot be told apart from
#     an instruction field).
while seed_pointers(False) or seed_pointers(True):
    pass
wrong = [(hex(v), hex(sl)) for v, sl in seeded_from.items() if sl in disp_slots or (is_code(sl) and sl in owner and sl not in imm_slots)]
print(f"pointer seeds that are data references after all: {len(wrong)} (must be 0) {wrong[:5]}")
if wrong and __name__ == '__main__':
    # restart from scratch without them: their bogus decoding may have hidden real code
    bl = sorted(BLACKLIST | {int(v, 16) for v, _ in wrong})
    print(f"restarting discovery with {len(bl)} blacklisted seeds", flush=True)
    os.execv(sys.executable, [sys.executable, os.path.abspath(__file__), exe, ghidra_tsv, out_path, ','.join(hex(b) for b in bl)])

jt_slots = {t + 4 * i for t, cases in jump_tables.items() for i in cases}

bad = sorted({owner[b] for b in data_bytes if b in owner})
if bad:
    print("ERROR: decoded instructions overlap jump-table data:", [hex(a) for a in bad[:20]])
# every relocated slot in code must be explained by an instruction field or a jump table
explained = set(jt_slots)
in_data_gap = 0
for a, (size, _) in insn_at.items():
    for slot in range(a, a + size):
        if slot in reloc_slots:
            explained.add(slot)
unexplained = sorted(r for r in reloc_slots if is_code(r) and r not in explained)
# a relocated slot that no instruction covers is a pointer stored in a data table inside .text
covered_by_insn = [r for r in unexplained if r in owner]
print(f"relocated slots inside instructions but not an address field: {len(covered_by_insn)} (must be 0)")
print(f"relocated slots in code: {sum(1 for r in reloc_slots if is_code(r))}, unexplained: {len(unexplained)}")
code_bytes = sum(hi - lo for lo, hi in CODE)
covered = sum(s for s, _ in insn_at.values())
# Final classification. Primary entries start real functions; jumps to them
# from other functions are tail calls. Secondary entries are addresses inside
# code that are only reachable indirectly (pointers into a function) or that
# turned out to be switch case labels: they get their own C function for
# indirect calls, but local jumps to them stay gotos.
def is_primary(f):
    src = entry_sources[f] - {'pointer-into-code'}
    if src & {'entry', 'call', 'ghidra', 'unreferenced'}:
        return True
    if 'reloc-pointer' in src:
        return any(sl not in jt_slots and sl not in disp_slots for sl in pointer_slots[f])
    return False
primary = sorted(f for f in functions if is_primary(f))
secondary = sorted(f for f in functions if not is_primary(f))
print(f"primary entries: {len(primary)}  secondary entries: {len(secondary)}")
result = {
    "blacklisted_seeds": [f"{b:#x}" for b in sorted(BLACKLIST)],
    "functions": sorted(functions),
    "primary": primary,
    "secondary": secondary,
    "sources": {f"{f:#x}": sorted(entry_sources[f]) for f in sorted(functions)},
    "jump_tables": {f"{k:#x}": {str(i): t for i, t in v.items()} for k, v in sorted(jump_tables.items())},
    "unexplained_code_relocs": [f"{a:#x}" for a in unexplained],
    "rejected": {k: [(f"{a:#x}", why) for a, why in v] for k, v in problems.items()},
}
json.dump(result, open(out_path, 'w'), indent=1)
for at, t, idx in sorted(set((a, t, tuple(i)) for a, t, i in unusual_tables)):
    print(f"audit: jmp at {at:#x} table {t:#x} uses indices {list(idx)}")
print(f"functions: {len(functions)}  instructions: {len(insn_at)}  jump tables: {len(jump_tables)}"
      f" ({sum(len(v) for v in jump_tables.values())} cases)")
print(f"code coverage: {covered}/{code_bytes} bytes ({100 * covered / code_bytes:.1f}%)")
for k, v in problems.items():
    reasons = collections.Counter(why.split(' at ')[0] for _, why in v)
    print(f"rejected from {k}: {len(v)}  {dict(reasons)}")
