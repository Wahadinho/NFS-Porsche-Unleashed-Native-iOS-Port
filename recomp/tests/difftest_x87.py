"""Differential test for x87: every distinct x87 opcode form in Porsche.exe is
lifted to C and compared with Unicorn on random FPU stacks, control words
(precision 24/53 bits, all four rounding modes) and memory operands.

Compared: TOP, empty/valid of all 8 registers, register values bit-exactly
(transcendental ops: within 2 ulp), C0/C2/C3 (+C1 for fxam), integer
registers, memory.

usage: difftest_x87.py Porsche.exe ghidra/functions.tsv [trials]
"""
import sys, os, ctypes, random, subprocess, runpy, io, contextlib, collections, tempfile, struct, math
from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from capstone.x86 import X86_OP_MEM, X86_REG_INVALID, X86_REG_FS
from unicorn import Uc, UcError, UC_ARCH_X86, UC_MODE_32, UC_PROT_ALL, UC_HOOK_INTR
from unicorn.x86_const import *

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import lift as L

EXE, TSV = sys.argv[1], sys.argv[2]
TRIALS = int(sys.argv[3]) if len(sys.argv) > 3 else 200
rng = random.Random(4321)

sys.argv = ['discover', EXE, TSV, os.devnull]
with contextlib.redirect_stdout(io.StringIO()):
    D = runpy.run_path(os.path.join(os.path.dirname(HERE), 'discover.py'))
img, BASE = D['img'], D['BASE']
md = Cs(CS_ARCH_X86, CS_MODE_32); md.detail = True

def opform(ins):
    b = bytes(ins.bytes); i = 0
    while b[i] in L.PREFIXES: i += 1
    op, modrm = b[i], b[i + 1]
    return (op, (modrm >> 3) & 7, 'm') if modrm < 0xc0 else (op, modrm & 0xf8 if op in (0xd8, 0xdc, 0xde, 0xdd) or (op == 0xd9 and modrm < 0xd0) else modrm, 'r')

forms = collections.defaultdict(list)
skipped = collections.Counter()
for a in sorted(D['insn_at']):
    ins = next(md.disasm(img[a - BASE:a - BASE + 16], a, 1))
    if not L.is_x87(ins):
        continue
    if any(o.type == X86_OP_MEM and o.mem.base == X86_REG_INVALID and o.mem.index == X86_REG_INVALID
           and not (BASE <= (o.mem.disp & 0xffffffff) < BASE + len(img)) for o in ins.operands):
        skipped['absolute address outside image'] += 1
        continue
    if any(o.type == X86_OP_MEM and o.mem.segment == X86_REG_FS for o in ins.operands):
        skipped['fs'] += 1
        continue
    f = opform(ins)
    if len(forms[f]) < 6:
        forms[f].append(ins)

lifted, unsupported = [], collections.Counter()
for f in sorted(forms):
    for ins in forms[f]:
        try:
            lifted.append((ins, L.lift_x87(ins), f))
        except L.Unsupported as e:
            unsupported[str(e)] += 1
print(f"x87 forms: {len(forms)}  samples: {sum(len(v) for v in forms.values())}  lifted: {len(lifted)}"
      f"  unsupported: {dict(unsupported)}  skipped: {dict(skipped)}")

work = tempfile.mkdtemp(prefix='difftest87')
src = ['#include "cpu.h"', '#include <setjmp.h>', '#include <sys/mman.h>',
       'uint8_t *MEM; static jmp_buf jb;',
       'void guest_abort(CPU *c, uint32_t eip, const char *why) { c->eip_fault = eip; longjmp(jb, 1); }',
       'void rt_cpuid(CPU *c) {} void rt_rdtsc(CPU *c) {}',
       'unsigned t_sizeof_cpu(void) { return sizeof(CPU); }',
       'uint8_t *t_init(void) { MEM = mmap(0, (1ull << 32) + 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0); return MEM; }']
for k, (ins, code, f) in enumerate(lifted):
    src.append(f'static void t_{k}(CPU *c) /* {ins.address:#x}: {ins.mnemonic} {ins.op_str} */\n{code}')
src.append('typedef void (*tf)(CPU *);')
src.append('static const tf T[] = {' + ','.join(f't_{k}' for k in range(len(lifted))) + '};')
src.append('int t_run(int k, CPU *c) { fsync_round(c); if (setjmp(jb)) { fesetround(FE_TONEAREST); return 1; } T[k](c); fesetround(FE_TONEAREST); return 0; }')
open(os.path.join(work, 't.c'), 'w').write('\n'.join(src))
lib = os.path.join(work, 't.dylib')
subprocess.run(['clang', '-O1', '-shared', '-fPIC', '-frounding-math', '-ffp-contract=off', '-Wno-unused-variable',
                '-I', os.path.join(os.path.dirname(HERE), 'include'), '-o', lib, os.path.join(work, 't.c')], check=True)

class CPU(ctypes.Structure):
    _fields_ = ([('r', ctypes.c_uint32 * 8)] +
                [(n, ctypes.c_uint32) for n in ('fop', 'fres', 'fa', 'fb', 'fsz', 'fcf', 'fexp', 'df', 'fs_base', 'eip_fault')] +
                [('st', ctypes.c_double * 8)] + [(n, ctypes.c_uint32) for n in ('top', 'tagempty', 'cw', 'cc', 'ret_to')] + [('xmm', ctypes.c_uint32 * 32)])

T = ctypes.CDLL(lib)
assert T.t_sizeof_cpu() == ctypes.sizeof(CPU), "CPU struct layout differs between C and ctypes"; T.t_init.restype = ctypes.c_void_p
MEMP = T.t_init()

SCRATCH, SCRATCH_SZ = 0x20000000, 0x20000
STACK, STACK_SZ = 0x30000000, 0x10000
CODE_AT = 0x40000000
PARAM = 0x50000000          # control word + initial stack values for the Unicorn prologue
REGS = [UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX, UC_X86_REG_EBX,
        UC_X86_REG_ESP, UC_X86_REG_EBP, UC_X86_REG_ESI, UC_X86_REG_EDI]
RIDX = {n: i for i, n in enumerate(L.REG32)}

uc = Uc(UC_ARCH_X86, UC_MODE_32)
uc.mem_map(BASE, (len(img) + 0xfff) & ~0xfff, UC_PROT_ALL); uc.mem_write(BASE, bytes(img))
uc.mem_map(SCRATCH, SCRATCH_SZ, UC_PROT_ALL); uc.mem_map(STACK, STACK_SZ, UC_PROT_ALL)
uc.mem_map(CODE_AT, 0x200000, UC_PROT_ALL); uc.mem_map(PARAM, 0x1000, UC_PROT_ALL)
ctypes.memmove(MEMP + BASE, bytes(img), len(img))
fault = [False]
uc.hook_add(UC_HOOK_INTR, lambda u, n, d: (fault.__setitem__(0, True), u.emu_stop()))

def f80_to_float(mant, exp):
    """Exact conversion of Unicorn's (mantissa, sign|exponent) to a Python float, or None if not representable."""
    sign = -1.0 if exp & 0x8000 else 1.0
    e = exp & 0x7fff
    if e == 0x7fff:
        if (mant << 1) & ((1 << 64) - 1):
            if mant & 0x7ff: return None
            frac = (mant & ((1 << 63) - 1)) >> 11
            return struct.unpack('<d', struct.pack('<Q', ((exp & 0x8000) << 48) | (0x7ff << 52) | frac))[0]
        return sign * math.inf
    if mant == 0:
        return sign * 0.0
    if mant & 0x7ff:          # more than 53 significant bits: not a double
        return None
    v = sign * math.ldexp(mant, (e if e else 1) - 16383 - 63)
    return v

def bits(v):
    return struct.unpack('<Q', struct.pack('<d', v))[0]

CWS = [0x27f, 0x27f, 0x27f, 0x07f, 0x07f, 0xe7f, 0x67f, 0xa7f, 0x07f | 0xc00]
TRANSC = {(0xd9, 0xf0), (0xd9, 0xf1), (0xd9, 0xf2), (0xd9, 0xf3), (0xd9, 0xfe), (0xd9, 0xff)}

SPECIALS = [math.inf, -math.inf, 0.0, -0.0,
            struct.unpack('<d', struct.pack('<Q', 0x7ff8000000000000))[0],
            struct.unpack('<d', struct.pack('<Q', 0xfff8000000000000))[0],
            struct.unpack('<d', struct.pack('<Q', 0x7ff8123456789abc & ~0x7ff))[0],
            struct.unpack('<d', struct.pack('<Q', 0xfffc000000000800))[0]]
def rval(kind=None):
    if rng.random() < 0.06:
        return rng.choice(SPECIALS)
    k = rng.randrange(10)
    if k == 0: return rng.choice([0.0, -0.0, 1.0, -1.0, 0.5, 2.0, 3.0, 10.0, 100.0, 65536.0])
    if k == 1: return float(rng.randrange(-100000, 100000))
    if k == 2: return struct.unpack('f', struct.pack('f', rng.uniform(-1000, 1000)))[0]
    if k == 3: return rng.uniform(-1, 1) * 2.0 ** rng.randrange(-60, 60)
    if k == 4: return float(rng.randrange(-2**31, 2**31)) + rng.choice([0, 0.5, 0.25, 0.75])
    return rng.uniform(-1000, 1000)

def place_mem(ins, regs):
    for o in ins.operands:
        if o.type != X86_OP_MEM: continue
        b = ins.reg_name(o.mem.base) if o.mem.base != X86_REG_INVALID else None
        x = ins.reg_name(o.mem.index) if o.mem.index != X86_REG_INVALID else None
        if not b and not x: return o.mem.disp & 0xffffffff
        target = SCRATCH + 0x8000 + rng.randrange(-0x400, 0x400) // 8 * 8
        if x:
            iv = rng.randrange(0, 64) if b else 0
            if b:
                regs[RIDX[x]] = iv; regs[RIDX[b]] = (target - o.mem.disp - iv * o.mem.scale) & 0xffffffff
            else:
                target = target // o.mem.scale * o.mem.scale + (o.mem.disp % o.mem.scale)
                regs[RIDX[x]] = ((target - o.mem.disp) // o.mem.scale) & 0xffffffff
        else:
            regs[RIDX[b]] = (target - o.mem.disp) & 0xffffffff
        return target
    return None

def mem_value(f):
    """bytes for a memory source operand of form f"""
    op, reg, kind = f
    if op == 0xd8 or (op == 0xd9 and reg == 0): return struct.pack('<f', rval())
    if op == 0xdc or (op == 0xdd and reg == 0): return struct.pack('<d', rval())
    if op == 0xda or (op == 0xdb and reg == 0): return struct.pack('<i', rng.randrange(-2**31, 2**31) if rng.random() < .5 else rng.randrange(-1000, 1000))
    if op == 0xde or (op == 0xdf and reg == 0): return struct.pack('<h', rng.randrange(-32768, 32768))
    if op == 0xdf and reg == 5: return struct.pack('<q', rng.randrange(-2**53, 2**53))
    if op == 0xd9 and reg == 5: return struct.pack('<H', rng.choice(CWS))
    if op == 0xdb and reg == 5:
        v = rval()
        while not math.isfinite(v): v = rval()
        s = 0x8000 if math.copysign(1, v) < 0 else 0
        if v == 0: return struct.pack('<QH', 0, s)
        m, e = math.frexp(abs(v)); return struct.pack('<QH', int(math.ldexp(m, 64)), s | (e - 1 + 16383))
    return None

def asm_prologue(cw, vals):
    code = bytes.fromhex('dbe3') + b'\xd9\x2d' + struct.pack('<I', PARAM)       # fninit; fldcw [PARAM]
    for i in reversed(range(len(vals))):
        code += b'\xdd\x05' + struct.pack('<I', PARAM + 8 + 8 * i)             # fld qword [PARAM+8+8i]
    return code

fails = collections.defaultdict(list)
deviations = collections.Counter()
checked = 0
from fractions import Fraction
# 64-bit-mantissa constants / m80 loads cannot be held in a double: documented deviation
WIDE_SOURCES = {(0xd9, 0xe9), (0xd9, 0xea), (0xd9, 0xeb), (0xd9, 0xec), (0xd9, 0xed)}
ENV_IGNORE = set(range(2, 4)) | set(range(6, 8)) | set(range(10, 28))   # reserved halves, FIP/FCS/FDP/FDS
for k, (ins, code, f) in enumerate(lifted):
    op, reg, kind = f
    modrm = None if kind == 'm' else reg
    pushes = (kind == 'm' and ((op in (0xd9, 0xdd) and reg == 0) or (op in (0xdb, 0xdf) and reg in (0, 5)))) or \
             (kind == 'r' and op == 0xd9 and (reg & 0xf8) == 0xc0) or (op == 0xd9 and modrm in L.CONSTS) or (op == 0xd9 and modrm == 0xf2)
    for t in range(TRIALS):
        depth = rng.randrange(2, 8 if pushes else 9)
        if kind == 'r' and op in (0xd8, 0xdc, 0xde, 0xdd) or (op == 0xd9 and modrm is not None and modrm < 0xd0):
            depth = max(depth, (bytes(ins.bytes)[-1] & 7) + 1)
            if pushes: depth = min(depth, 7)
        vals = [rval() for _ in range(depth)]
        if (op, modrm) in {(0xd9, 0xf1)}: vals[0] = abs(vals[0]) or 1.0
        if (op, modrm) in {(0xd9, 0xf0)}: vals[0] = rng.uniform(-1, 1)
        if (op, modrm) in {(0xd9, 0xfa)}: vals[0] = abs(vals[0])
        if (op, modrm) in {(0xd9, 0xfe), (0xd9, 0xff), (0xd9, 0xf2)}: vals[0] = rng.uniform(-10, 10)
        if (op, modrm) in {(0xd9, 0xf8), (0xd9, 0xf5)}: vals[1] = vals[1] or 3.0
        if (op, modrm) in {(0xd9, 0xfd)}: vals[1] = float(rng.randrange(-40, 40))
        cw = rng.choice(CWS)
        regs = [rng.getrandbits(32) for _ in range(8)]
        regs[RIDX['esp']] = STACK + 0x8000
        target = place_mem(ins, regs)
        scratch = bytes(rng.getrandbits(8) for _ in range(64)) * (SCRATCH_SZ // 64)
        mv = mem_value(f) if kind == 'm' else None
        if mv is not None and target is not None and SCRATCH <= target < SCRATCH + SCRATCH_SZ:
            o = target - SCRATCH
            scratch = scratch[:o] + mv + scratch[o + len(mv):]
        elif mv is None and kind == 'm' and target is not None and not (SCRATCH <= target < SCRATCH + SCRATCH_SZ) \
                and op not in (0xd9, 0xdd, 0xdb, 0xdf):
            pass
        if kind == 'm' and op in (0xd9, 0xdd) and reg in (4,):   # fldenv/frstor need a sane image: skip (covered by unit check)
            continue
        # Unicorn
        uc.mem_write(SCRATCH, scratch); uc.mem_write(STACK, bytes(STACK_SZ))
        uc.mem_write(PARAM, struct.pack('<H', cw) + b'\0' * 6 + b''.join(struct.pack('<d', v) for v in vals))
        pro = asm_prologue(cw, vals)
        at = CODE_AT + 256 * k
        uc.mem_write(at, pro + bytes(ins.bytes))
        for i, r in enumerate(REGS): uc.reg_write(r, regs[i])
        fault[0] = False
        try:
            uc.emu_start(at, at + len(pro) + ins.size)
        except UcError:
            fault[0] = True
        ref_fault = fault[0] or uc.reg_read(UC_X86_REG_EIP) != at + len(pro) + ins.size
        # ours
        ctypes.memmove(MEMP + SCRATCH, scratch, SCRATCH_SZ); ctypes.memmove(MEMP + STACK, bytes(STACK_SZ), STACK_SZ)
        c = CPU(); c.r[:] = regs; c.cw = cw; c.top = (8 - depth) & 7; c.tagempty = 0xff
        for i, v in enumerate(vals):
            p = (c.top + i) & 7; c.st[p] = v; c.tagempty &= ~(1 << p)
        our_fault = bool(T.t_run(k, ctypes.byref(c)))
        checked += 1
        if ref_fault or our_fault:
            if ref_fault != our_fault:
                fails[k].append(f"fault mismatch ref={ref_fault} ours={our_fault}")
            continue
        sw = uc.reg_read(UC_X86_REG_FPSW)
        utop = (sw >> 11) & 7
        fprem_exact = (op, modrm) in ((0xd9, 0xf8), (0xd9, 0xf5)) and math.isfinite(vals[0]) and math.isfinite(vals[1]) and vals[1] != 0
        # Unicorn's legacy QEMU helpers for these compute via host double and do not follow
        # the SDM for special inputs (e.g. fyl2x does not pop on invalid): not a reference there.
        if ((op, modrm) in ((0xd9, 0xf8), (0xd9, 0xf5)) and not fprem_exact) or \
           ((op, modrm) == (0xd9, 0xf1) and not (math.isfinite(vals[0]) and vals[0] > 0 and math.isfinite(vals[1]))):
            deviations['special input to fprem/fprem1/fyl2x (Unicorn not exact)'] += 1
            continue
        # fisttp out of range / NaN / inf: the SDM stores the integer indefinite (0x80..0);
        # Unicorn saturates instead. Not a reference there.
        if kind == 'm' and op in (0xdb, 0xdf, 0xdd) and reg == 1:
            lim = {0xdf: 2**15, 0xdb: 2**31, 0xdd: 2**63}[op]
            if not math.isfinite(vals[0]) or not (-lim <= math.trunc(vals[0]) < lim):
                deviations['fisttp out of range (Unicorn saturates)'] += 1
                continue
        msg = None
        if utop != c.top:
            msg = f"TOP ref={utop} ours={c.top}"
        else:
            tag = uc.reg_read(UC_X86_REG_FPTAG)
            for p in range(8):
                ue = ((tag >> (2 * p)) & 3) == 3
                oe = bool(c.tagempty & (1 << p))
                if ue != oe:
                    msg = f"empty[{p}] ref={ue} ours={oe}"; break
                if ue: continue
                mant, exp = uc.reg_read(UC_X86_REG_FP0 + p)
                rv = f80_to_float(mant, exp)
                ov = c.st[p]
                if rv is None and ((op, modrm) in WIDE_SOURCES or (op, reg, kind) == (0xdb, 5, 'm')):
                    deviations[ins.mnemonic] += 1
                    continue
                if fprem_exact and p == c.top:
                    continue   # fprem result checked against exact arithmetic below
                if (op, modrm) == (0xd9, 0xfd) and p == c.top:
                    exact = math.ldexp(vals[0], int(vals[1]))
                    if bits(ov) != bits(exact):
                        msg = f"fscale exact={exact!r} ours={ov!r}"; break
                    if bits(rv) != bits(exact):
                        deviations['fscale: Unicorn applies PC'] += 1
                    continue
                if rv is None:
                    msg = f"st phys {p}: reference not representable as double ({mant:#x},{exp:#x}) ours={ov!r} cw={cw:#x} in={vals}"; break
                if (op, modrm) in TRANSC:
                    if math.isnan(rv) or math.isnan(ov):
                        if bits(rv) != bits(ov):
                            msg = f"st phys {p}: NaN ref={bits(rv):#x} ours={bits(ov):#x} cw={cw:#x} in={[hex(bits(v)) if v != v else v for v in vals]}"; break
                    elif not (rv == ov or abs(rv - ov) <= 2 * math.ulp(max(abs(rv), abs(ov)))):
                        msg = f"st phys {p}: ref={rv!r} ours={ov!r} cw={cw:#x} in={vals}"; break
                elif bits(rv) != bits(ov):
                    msg = f"st phys {p}: ref={rv!r}/{bits(rv):#x} ours={ov!r}/{bits(ov):#x} cw={cw:#x} in={vals}"; break
            ccm = 0x4500 | (0x200 if (op, modrm) == (0xd9, 0xe5) else 0)
            if fprem_exact:
                a_, b_ = Fraction(vals[0]), Fraction(vals[1])
                qx = int(a_ / b_) if modrm == 0xf8 else round(a_ / b_)   # fprem: trunc, fprem1: nearest-even
                rx = float(a_ - qx * b_)
                qb = abs(qx) & 7
                ccx = (0x200 if qb & 1 else 0) | (0x4000 if qb & 2 else 0) | (0x100 if qb & 4 else 0)
                if msg is None and bits(c.st[c.top]) != bits(rx) and not (rx == 0 and c.st[c.top] == 0):
                    msg = f"fprem exact={rx!r} ours={c.st[c.top]!r} in={vals[:2]}"
                if msg is None and (c.cc & 0x4700) != ccx:
                    msg = f"fprem cc exact={ccx:#x} ours={c.cc & 0x4700:#x} in={vals[:2]}"
                ccm = 0
            if msg is None and (sw & ccm) != (c.cc & ccm):
                msg = f"cc ref={sw & ccm:#x} ours={c.cc & ccm:#x} cw={cw:#x} in={vals}"
            if msg is None and [uc.reg_read(r) for r in REGS] != list(c.r):
                msg = f"int regs ref={[hex(uc.reg_read(r)) for r in REGS]} ours={[hex(v) for v in c.r]}"
            a = bytearray(uc.mem_read(SCRATCH, SCRATCH_SZ)); b = bytearray(ctypes.string_at(MEMP + SCRATCH, SCRATCH_SZ))
            if kind == 'm' and ((op, reg) in ((0xd9, 6), (0xdd, 6))) and target is not None:
                for o in ENV_IGNORE:
                    a[target - SCRATCH + o] = b[target - SCRATCH + o] = 0
                if (op, reg) == (0xdd, 6):            # fnsave: contents of empty registers are garbage
                    for i in range(depth, 8):
                        for o in range(28 + 10 * i, 38 + 10 * i):
                            a[target - SCRATCH + o] = b[target - SCRATCH + o] = 0
            if msg is None and a != b:
                o = next(i for i in range(SCRATCH_SZ) if a[i] != b[i])
                msg = f"memory @+{o:#x} ref={bytes(a[o:o+10]).hex()} ours={bytes(b[o:o+10]).hex()} cw={cw:#x} in={vals}"
        if msg:
            fails[k].append(msg)

print(f"executed {checked} trials over {len(lifted)} x87 samples")
bad = collections.Counter()
for k, msgs in sorted(fails.items()):
    ins = lifted[k][0]
    bad[ins.mnemonic] += 1
    print(f"FAIL {ins.address:#x}: {ins.bytes.hex()} {ins.mnemonic} {ins.op_str}  ({len(msgs)}/{TRIALS})  e.g. {msgs[0]}")
print("documented deviations (64-bit-mantissa sources held as double):", dict(deviations))
print("RESULT:", "ALL PASS" if not fails else f"{len(fails)} failing samples {dict(bad)}")
