"""Generate C for every function entry of Porsche.exe.

usage: gen.py IMAGE discovered.json OUT_DIR [tag]

Output (derived from EA's code: never commit or distribute, OUT_DIR is in build/):
  funcs.h          prototypes
  funcs_NNN.c      function bodies
  functable.c      sorted guest address -> host function table
  report.txt       statistics, unsupported instructions, tail calls
"""
import sys, os, json, collections
import pefile
from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_OP_REG, X86_REG_INVALID

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lift as L
import x87cache as XC

exe, disc_path, out = sys.argv[1:4]
TAG = sys.argv[4] if len(sys.argv) > 4 else 'main'   # module tag: table symbol GUEST_FUNCS_<tag>
os.makedirs(out, exist_ok=True)
pe = pefile.PE(exe)
BASE = pe.OPTIONAL_HEADER.ImageBase
import image as _image
img = _image.mapped_image(pe)
disc = json.load(open(disc_path))
primary = set(disc['primary'])
entries = sorted(set(disc['primary']) | set(disc['secondary']))
def code_end(s):
    """end of a code section: VirtualSize, extended over non-zero bytes a patch appended in the raw slack"""
    end = s.VirtualAddress + s.Misc_VirtualSize
    raw = s.get_data()
    last = len(raw.rstrip(b'\0'))
    return max(end, s.VirtualAddress + last)
code_ranges = [(BASE + s.VirtualAddress, BASE + code_end(s))
               for s in pe.sections if s.Characteristics & 0x20000000]   # patches may add code past VirtualSize
jump_tables = {int(k, 16): {int(i): t for i, t in v.items()} for k, v in disc['jump_tables'].items()}

md = Cs(CS_ARCH_X86, CS_MODE_32)
md.detail = True
_cache = {}


def insn(a):
    if a not in _cache:
        _cache[a] = next(md.disasm(img[a - BASE:a - BASE + 16], a, 1), None)
    return _cache[a]


# NFS_EXTERNAL=lo-hi[,lo-hi]: address ranges of other recompiled modules (the patch DLL the exe was
# hooked into). Calls/jumps there are external, like imports: dispatched at runtime.
EXTERNAL = [tuple(int(x, 16) for x in r.split('-')) for r in os.environ.get('NFS_EXTERNAL', '').split(',') if r]
def is_external(va):
    return any(lo <= va < hi for lo, hi in EXTERNAL)

def is_code(a):
    return any(lo <= a < hi for lo, hi in code_ranges)


COND_J = {'j' + k for k in L.CC}
stats = collections.Counter()
unsupported = collections.Counter()
unsupported_at = []
tail_edges = collections.defaultdict(set)


def table_of(i):
    op = i.operands[0]
    if op.type == X86_OP_MEM and op.mem.base == X86_REG_INVALID and op.mem.scale == 4:
        return jump_tables.get(op.mem.disp & 0xffffffff)
    return None


def successors(i):
    """(intra-procedural successor addresses, falls_through)"""
    m = i.mnemonic
    nxt = i.address + i.size
    if m in COND_J or m in ('loop', 'loope', 'loopne', 'jecxz'):
        return [i.operands[0].imm & 0xffffffff, nxt]
    if m == 'jmp':
        op = i.operands[0]
        if op.type == X86_OP_IMM:
            t = op.imm & 0xffffffff
            return [] if is_external(t) else [t]
        t = table_of(i)
        return sorted(set(t.values())) if t else []
    if m in ('ret', 'retf', 'int3', 'hlt', 'int', 'ud2'):
        return []
    return [nxt]


def body_of(entry):
    """Instructions reachable from entry without entering another primary entry."""
    seen, work, ok = set(), [entry], True
    while work:
        a = work.pop()
        if a in seen:
            continue
        if not is_code(a) or insn(a) is None:
            continue
        seen.add(a)
        for s in successors(insn(a)):
            if s in primary and s != entry:
                continue  # becomes a tail call
            work.append(s)
    return sorted(seen)


def fname(a):
    return f"f_{a:08x}"


def goto_or_tail(entry, body, target):
    if target in body:
        return f"goto L_{target:x};"
    if is_external(target):
        stats['external tail calls'] += 1
        return f"{{ dispatch(c, 0x{target:x}u); return; }}"
    if target in primary or target in entries:
        tail_edges[entry].add(target)
        stats['tail calls'] += 1
        return f"{{ {fname(target)}(c); return; }}"
    stats['jump to non-code'] += 1
    return f"guest_abort(c, 0x{target:x}u, \"jump outside known code\");"


X87CACHE = os.environ.get("X87CACHE", "0") == "1"   # x87 stack caching (x87cache.py): off until checked by the function difftest
CONTROL = set(COND_J) | {'loop', 'loope', 'loopne', 'jecxz', 'jmp', 'call', 'ret', 'int3', 'hlt', 'int', 'ud2', 'retf'}


def fxch_reg(i):
    """k for fxch st(k) (register form d9 c8+k), else None"""
    b = bytes(i.bytes)
    j = 0
    while j < len(b) and b[j] in L.PREFIXES:
        j += 1
    if j + 1 < len(b) and b[j] == 0xd9 and b[j + 1] >> 6 == 3 and (b[j + 1] >> 3) & 7 == 1:
        return b[j + 1] & 7
    return None


def emit_function(entry):
    body = body_of(entry)
    bset = set(body)
    targets = {entry}
    for a in body:
        for s in successors(insn(a)):
            targets.add(s)
    out = [f"void {fname(entry)}(CPU *restrict c) {{"]   # guest memory never overlaps the CPU struct
    if body[0] != entry:
        out.append(f"goto L_{entry:x};")
    run = None   # x87 stack caching over straight-line code (x87cache.py)
    # real jump targets: reached by a goto (not only by falling through to the next emitted line)
    jt = {entry}
    for k, p in enumerate(body):
        pi = insn(p)
        for s2 in successors(pi):
            if s2 == p + pi.size and k + 1 < len(body) and body[k + 1] == s2 and pi.mnemonic not in CONTROL:
                continue
            jt.add(s2)

    def flush():
        nonlocal run
        if run is not None:
            out.append(run.emit())
            run = None
    for idx, a in enumerate(body):
        i = insn(a)
        m = i.mnemonic
        nxt = a + i.size
        if X87CACHE and m not in CONTROL:
            kind, text = None, None
            try:
                text = L.lift_x87(i) if L.is_x87(i) else L.lift(i)
            except L.Unsupported:
                pass
            if text is not None:
                if not L.is_x87(i):
                    kind = 'plain'
                else:
                    k = fxch_reg(i)
                    kind = 'fxch' if k is not None else 'x87' if XC.cacheable(text) else None
            if kind:
                if a in jt:
                    flush()
                    out.append(f"L_{a:x}:")
                if run is None:
                    run = XC.Run()
                if kind == 'plain':
                    run.add_plain(text)
                elif kind == 'fxch':
                    run.add_fxch(k)
                else:
                    run.add_x87(text)
                ft_next = body[idx + 1] if idx + 1 < len(body) else None
                if ft_next != nxt:
                    flush()
                    out.append(goto_or_tail(entry, bset, nxt))
                continue
        flush()
        line = []
        if a in targets:
            line.append(f"L_{a:x}:")
        falls = False
        if m in COND_J:
            line.append(f"if (cond(c, {L.cond_index(m, 'j')})) {goto_or_tail(entry, bset, i.operands[0].imm & 0xffffffff)}")
            falls = True
        elif m in ('loop', 'loope', 'loopne'):
            extra = {'loop': '', 'loope': ' && flag_zf(c)', 'loopne': ' && !flag_zf(c)'}[m]
            line.append(f"c->r[ECX]--; if (c->r[ECX]{extra}) {goto_or_tail(entry, bset, i.operands[0].imm & 0xffffffff)}")
            falls = True
        elif m == 'jecxz':
            line.append(f"if (!c->r[ECX]) {goto_or_tail(entry, bset, i.operands[0].imm & 0xffffffff)}")
            falls = True
        elif m == 'jmp':
            op = i.operands[0]
            if op.type == X86_OP_IMM:
                line.append(goto_or_tail(entry, bset, op.imm & 0xffffffff))
            else:
                x = L.Ctx(i)
                t = table_of(i)
                if t:
                    cases = " ".join(f"case 0x{tg:x}u: {goto_or_tail(entry, bset, tg)}" for tg in sorted(set(t.values())))
                    line.append(f"{{ uint32_t t = {x.read(op, 32)}; switch (t) {{ {cases} "
                                f"default: dispatch(c, t); return; }} }}")
                    stats['switch tables'] += 1
                else:
                    line.append(f"{{ uint32_t t = {x.read(op, 32)}; dispatch(c, t); return; }}")
                    stats['indirect jumps'] += 1
        elif m == 'call':
            op = i.operands[0]
            if op.type == X86_OP_IMM:
                tg = op.imm & 0xffffffff
                callee = fname(tg) + "(c);" if tg in entries else f"dispatch(c, 0x{tg:x}u);"
                line.append(f"push32(c, 0x{nxt:x}u); {callee} if (c->ret_to != 0x{nxt:x}u) ret_mismatch(c, 0x{nxt:x}u);")
                stats['direct calls'] += 1
            else:
                x = L.Ctx(i)
                line.append(f"{{ uint32_t t = {x.read(op, 32)}; push32(c, 0x{nxt:x}u); dispatch(c, t);"
                            f" if (c->ret_to != 0x{nxt:x}u) ret_mismatch(c, 0x{nxt:x}u); }}")
                stats['indirect calls'] += 1
            falls = True
        elif m == 'ret':
            n = i.operands[0].imm if i.operands else 0
            line.append(f"c->ret_to = pop32(c);" + (f" c->r[ESP] += {n}u;" if n else "") + " return;")
        elif m in ('int3', 'hlt', 'int', 'ud2', 'retf'):
            line.append(f"guest_abort(c, 0x{a:x}u, \"{m}\");")
        else:
            try:
                line.append(L.lift_x87(i) if L.is_x87(i) else L.lift(i))
            except L.Unsupported as e:
                unsupported[str(e)] += 1
                unsupported_at.append((a, f"{m} {i.op_str}", str(e)))
                line.append(f"guest_abort(c, 0x{a:x}u, \"unsupported: {m} {i.op_str}\");")
            falls = True
        if falls:
            ft_next = body[idx + 1] if idx + 1 < len(body) else None
            if ft_next != nxt:
                line.append(goto_or_tail(entry, bset, nxt))
        out.append(" ".join(line))
    flush()
    out.append("}")
    stats['instructions emitted'] += len(body)
    return "\n".join(out)


CHUNK = 120
files = []
for n in range(0, len(entries), CHUNK):
    chunk = entries[n:n + CHUNK]
    path = os.path.join(out, f"funcs_{n // CHUNK:03d}.c")
    with open(path, 'w') as f:
        f.write('#include "cpu.h"\n#include "funcs.h"\n')
        for e in chunk:
            f.write(emit_function(e) + "\n\n")
    files.append(path)

with open(os.path.join(out, 'funcs.h'), 'w') as f:
    f.write('#pragma once\n#include "cpu.h"\n')
    for e in entries:
        f.write(f"void {fname(e)}(CPU *c);\n")
with open(os.path.join(out, 'functable.c'), 'w') as f:
    f.write('#include "funcs.h"\n#include "functable.h"\n')
    f.write(f"const GuestFunc GUEST_FUNCS_{TAG}[{len(entries)}] = {{\n")
    for e in entries:
        f.write(f"  {{0x{e:x}u, {fname(e)}}},\n")
    f.write("};\n")
    f.write(f"const unsigned GUEST_FUNCS_{TAG}_COUNT = {len(entries)};\n")

# tail-call cycles would turn guest loops into unbounded C recursion
def find_cycles():
    color, cyc = {}, []
    def dfs(u, stack):
        color[u] = 1
        stack.append(u)
        for v in tail_edges.get(u, ()):
            if color.get(v) == 1:
                cyc.append(stack[stack.index(v):] + [v])
            elif v not in color:
                dfs(v, stack)
        stack.pop()
        color[u] = 2
    sys.setrecursionlimit(100000)
    for u in list(tail_edges):
        if u not in color:
            dfs(u, [])
    return cyc

cycles = find_cycles()
with open(os.path.join(out, 'report.txt'), 'w') as f:
    f.write(f"entries: {len(entries)} (primary {len(primary)})\n")
    for k, v in sorted(stats.items()):
        f.write(f"{k}: {v}\n")
    f.write(f"tail-call cycles: {len(cycles)}\n")
    for cy in cycles[:50]:
        f.write("  cycle: " + " -> ".join(hex(x) for x in cy) + "\n")
    f.write(f"unsupported instructions emitted as aborts: {len(unsupported_at)}\n")
    for k, v in unsupported.most_common():
        f.write(f"  {v:5d}  {k}\n")
    for a, txt, why in unsupported_at:
        f.write(f"  {a:#x}  {txt}\n")
print(open(os.path.join(out, 'report.txt')).read().split("unsupported instructions")[0])
print(f"unsupported emitted as aborts: {len(unsupported_at)}  kinds: {dict(unsupported.most_common(12))}")
print(f"wrote {len(files)} C files to {out}")
