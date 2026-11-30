"""Differential test: every distinct integer instruction form that occurs in
Porsche.exe is lifted to C, compiled for the host, and executed on random
states side by side with Unicorn (reference x86 emulator).

usage: difftest.py Porsche.exe ghidra/functions.tsv [trials_per_sample]
"""
import sys, os, ctypes, random, struct, subprocess, runpy, io, contextlib, collections, tempfile
from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from capstone.x86 import X86_OP_REG, X86_OP_MEM, X86_OP_IMM, X86_REG_INVALID, X86_REG_FS
from unicorn import Uc, UcError, UC_ARCH_X86, UC_MODE_32, UC_PROT_ALL
from unicorn.x86_const import *

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import lift as L

EXE, TSV = sys.argv[1], sys.argv[2]
TRIALS = int(sys.argv[3]) if len(sys.argv) > 3 else 200
SAMPLES_PER_FORM = 4
rng = random.Random(1234)

# ---- collect instruction forms from the real binary ----
sys.argv = ['discover', EXE, TSV, os.devnull]
with contextlib.redirect_stdout(io.StringIO()):
    D = runpy.run_path(os.path.join(os.path.dirname(HERE), 'discover.py'))
img, BASE = D['img'], D['BASE']
md = Cs(CS_ARCH_X86, CS_MODE_32); md.detail = True

CONTROL = ('j', 'call', 'ret', 'loop')
SSE_SCALAR = {'movss', 'comiss', 'ucomiss', 'cvttsd2si'}   # the only SSE the lifter supports
SKIP = {'int3', 'int', 'hlt', 'cpuid', 'rdtsc', 'daa', 'das', 'aaa'}

def form(ins):
    ops = []
    for o in ins.operands:
        if o.type == X86_OP_REG:
            n = ins.reg_name(o.reg)
            ops.append(('r', o.size, n if n in ('esp', 'cl', 'ah', 'bh', 'ch', 'dh') else ''))
        elif o.type == X86_OP_MEM:
            ops.append(('m', o.size, o.mem.base != X86_REG_INVALID, o.mem.index != X86_REG_INVALID,
                        ins.reg_name(o.mem.base) == 'esp' if o.mem.base else False, o.mem.segment == X86_REG_FS))
        else:
            ops.append(('i', o.size))
    return (ins.mnemonic, tuple(ops))

forms = collections.defaultdict(list)
skipped = collections.Counter()
for a in sorted(D['insn_at']):
    ins = next(md.disasm(img[a - BASE:a - BASE + 16], a, 1))
    m = ins.mnemonic
    if m.startswith(CONTROL) or m in SKIP or (m not in SSE_SCALAR and any(g in (ins.group_name(x) for x in ins.groups) for g in ('fpu', 'mmx', '3dnow', 'sse1', 'sse2'))) or m.startswith('f'):
        continue
    if any(o.type == X86_OP_MEM and o.mem.segment == X86_REG_FS for o in ins.operands):
        skipped['fs-segment'] += 1
        continue
    if any(o.type == X86_OP_MEM and o.mem.base == X86_REG_INVALID and o.mem.index == X86_REG_INVALID
           and not (BASE <= (o.mem.disp & 0xffffffff) < BASE + len(img)) for o in ins.operands):
        skipped['absolute address outside image'] += 1
        continue
    f = form(ins)
    if len(forms[f]) < SAMPLES_PER_FORM:
        forms[f].append(ins)

samples = [ins for f in sorted(forms, key=str) for ins in forms[f]]
unsupported = collections.Counter()
lifted = []
for ins in samples:
    try:
        lifted.append((ins, L.lift(ins)))
    except L.Unsupported as e:
        unsupported[f"{ins.mnemonic}: {e}"] += 1
print(f"forms: {len(forms)}  samples: {len(samples)}  lifted: {len(lifted)}  unsupported: {dict(unsupported)}  skipped: {dict(skipped)}")

# ---- build test library ----
work = tempfile.mkdtemp(prefix='difftest')
src = [f'#include "cpu.h"', '#include <setjmp.h>', '#include <sys/mman.h>',
       'uint8_t *MEM; static jmp_buf jb;',
       'void guest_abort(CPU *c, uint32_t eip, const char *why) { c->eip_fault = eip; longjmp(jb, 1); }',
       'void rt_cpuid(CPU *c) {} void rt_rdtsc(CPU *c) {}',
       'unsigned t_sizeof_cpu(void) { return sizeof(CPU); }',
       'uint8_t *t_init(void) { MEM = mmap(0, (1ull << 32) + 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0); return MEM; }',
       'uint32_t t_flags(CPU *c) { return get_eflags(c); }']
for k, (ins, code) in enumerate(lifted):
    src.append(f'static void t_{k}(CPU *c) /* {ins.address:#x}: {ins.mnemonic} {ins.op_str} */\n{code}')
src.append('typedef void (*tf)(CPU *);')
src.append('static const tf T[] = {' + ','.join(f't_{k}' for k in range(len(lifted))) + '};')
src.append('int t_run(int k, CPU *c) { if (setjmp(jb)) return 1; T[k](c); return 0; }')
open(os.path.join(work, 't.c'), 'w').write('\n'.join(src))
lib = os.path.join(work, 't.dylib')
subprocess.run(['clang', '-O1', '-shared', '-fPIC', '-Wno-unused-variable', '-I', os.path.join(os.path.dirname(HERE), 'include'),
                '-o', lib, os.path.join(work, 't.c')], check=True)

class CPU(ctypes.Structure):
    _fields_ = ([('r', ctypes.c_uint32 * 8)] + [(n, ctypes.c_uint32) for n in
                ('fop', 'fres', 'fa', 'fb', 'fsz', 'fcf', 'fexp', 'df', 'fs_base', 'eip_fault')] +
                [('st', ctypes.c_double * 8)] + [(n, ctypes.c_uint32) for n in ('top', 'tagempty', 'cw', 'cc', 'ret_to')] + [('xmm', ctypes.c_uint32 * 32)])

T = ctypes.CDLL(lib)
assert T.t_sizeof_cpu() == ctypes.sizeof(CPU), "CPU struct layout differs between C and ctypes"
T.t_init.restype = ctypes.c_void_p
T.t_flags.restype = ctypes.c_uint32
MEMP = T.t_init()

IMAGE_LO, IMAGE_HI = BASE, BASE + len(img)
SCRATCH, SCRATCH_SZ = 0x20000000, 0x20000
STACK, STACK_SZ = 0x30000000, 0x10000
CODE_AT = 0x40000000
REGS = [UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX, UC_X86_REG_EBX,
        UC_X86_REG_ESP, UC_X86_REG_EBP, UC_X86_REG_ESI, UC_X86_REG_EDI]
RIDX = {n: i for i, n in enumerate(L.REG32)}

uc = Uc(UC_ARCH_X86, UC_MODE_32)
uc.mem_map(IMAGE_LO & ~0xfff, (len(img) + 0x1fff) & ~0xfff, UC_PROT_ALL)
uc.mem_write(IMAGE_LO, bytes(img))
uc.mem_map(SCRATCH, SCRATCH_SZ, UC_PROT_ALL)
uc.mem_map(STACK, STACK_SZ, UC_PROT_ALL)
uc.mem_map(CODE_AT, 0x100000, UC_PROT_ALL)
from unicorn import UC_HOOK_INTR
uc_fault = [False]
def _intr(u, intno, user):
    uc_fault[0] = True
    u.emu_stop()
uc.hook_add(UC_HOOK_INTR, _intr)
ctypes.memmove(MEMP + IMAGE_LO, bytes(img), len(img))

F_CF, F_PF, F_AF, F_ZF, F_SF, F_OF = 1, 4, 0x10, 0x40, 0x80, 0x800
ARITH = F_CF | F_PF | F_AF | F_ZF | F_SF | F_OF

def defined_flags(ins, regs_in):
    m = ins.mnemonic.replace('lock ', '')
    ops = ins.operands
    def count():
        if len(ops) < 2 and m not in ('shld', 'shrd'):
            return 1
        o = ops[-1]
        return (o.imm if o.type == X86_OP_IMM else regs_in[1]) & 31
    if m in ('and', 'or', 'xor', 'test'):
        return ARITH & ~F_AF
    if m in ('shl', 'sal', 'shr', 'sar', 'shld', 'shrd'):
        n = count()
        if n == 0:
            return ARITH
        f = ARITH & ~F_AF
        if n != 1: f &= ~F_OF
        if n > ops[0].size * 8: f &= ~F_CF
        return f
    if m in ('rol', 'ror', 'rcl', 'rcr'):
        n = count()
        return ARITH if n == 1 or n == 0 else ARITH & ~F_OF
    if m in ('mul', 'imul'):
        return F_CF | F_OF
    if m in ('div', 'idiv'):
        return 0
    if m in ('bt', 'bts', 'btr', 'btc'):
        return F_CF | F_ZF
    return ARITH

def place_mem(ins, regs):
    """Choose base/index register values so memory operands land in SCRATCH."""
    for o in ins.operands:
        if o.type != X86_OP_MEM:
            continue
        b = ins.reg_name(o.mem.base) if o.mem.base != X86_REG_INVALID else None
        x = ins.reg_name(o.mem.index) if o.mem.index != X86_REG_INVALID else None
        if not b and not x:
            continue  # absolute address: lives in the image
        target = SCRATCH + 0x8000 + rng.randrange(-0x400, 0x400)
        if x:
            iv = rng.randrange(0, 64) if b else None
            if b:
                regs[RIDX[x]] = iv
                regs[RIDX[b]] = (target - o.mem.disp - iv * o.mem.scale) & 0xffffffff
            else:
                regs[RIDX[x]] = ((target - o.mem.disp) // o.mem.scale) & 0xffffffff
        else:
            regs[RIDX[b]] = (target - o.mem.disp) & 0xffffffff
        return

def rand_f32():
    """float bit patterns: ordinary values, zeros, infinities, NaNs, random bits"""
    k = rng.random()
    if k < 0.05: return rng.choice([0, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0x7f800001, 0xffc00001])
    if k < 0.6: return struct.unpack('<I', struct.pack('<f', rng.uniform(-1000, 1000)))[0]
    if k < 0.7: return struct.unpack('<I', struct.pack('<f', float(rng.randrange(-4, 5))))[0]
    return rng.getrandbits(32)

def rand32():
    k = rng.randrange(6)
    if k == 0: return rng.choice([0, 1, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000, 0xffffffff])
    if k == 1: return rng.randrange(0, 256)
    return rng.getrandbits(32)

fails = collections.defaultdict(list)
checked = 0
for k, (ins, code) in enumerate(lifted):
    m = ins.mnemonic
    for t in range(TRIALS):
        regs = [rand32() for _ in range(8)]
        regs[RIDX['esp']] = STACK + 0x8000
        regs[RIDX['ebp']] = STACK + 0x8800 if m == 'leave' else regs[RIDX['ebp']]
        if any(s in m for s in ('movs', 'stos', 'scas', 'cmps', 'lods')):
            regs[RIDX['esi']] = SCRATCH + 0x4000 + rng.randrange(0, 0x100)
            regs[RIDX['edi']] = SCRATCH + 0xc000 + rng.randrange(0, 0x100)
            regs[RIDX['ecx']] = rng.randrange(0, 40)
            if 'scas' in m or 'cmps' in m:
                regs[0] = rng.randrange(0, 4)
        if m == 'xlatb':
            regs[RIDX['ebx']] = SCRATCH + 0x100
        place_mem(ins, regs)
        if m.startswith('bt') and ins.operands[0].type == X86_OP_MEM and ins.operands[1].type == X86_OP_REG:
            regs[RIDX[ins.reg_name(ins.operands[1].reg)]] = rng.randrange(-256, 256) & 0xffffffff
        flags_in = rng.getrandbits(12) & ARITH
        df = 1 if ('movs' in m or 'stos' in m) and rng.random() < 0.3 else 0
        scratch = bytes(rng.getrandbits(8) for _ in range(64)) * (SCRATCH_SZ // 64)
        stack = bytes(rng.getrandbits(8) for _ in range(64)) * (STACK_SZ // 64)
        if 'scas' in m or 'cmps' in m:
            scratch = bytes(rng.randrange(0, 4) for _ in range(64)) * (SCRATCH_SZ // 64)
        # reference
        uc.mem_write(SCRATCH, scratch); uc.mem_write(STACK, stack)
        at = CODE_AT + 16 * k
        uc.mem_write(at, bytes(ins.bytes))
        for i, r in enumerate(REGS): uc.reg_write(r, regs[i])
        uc.reg_write(UC_X86_REG_EFLAGS, flags_in | 0x202 | (0x400 if df else 0))
        xmm_in = [[rand_f32() for _ in range(4)] for _ in range(8)]
        for i in range(8):
            uc.reg_write(UC_X86_REG_XMM0 + i, sum(v << (32 * j) for j, v in enumerate(xmm_in[i])))
        ref_fault = False
        uc_fault[0] = False
        try:
            uc.emu_start(at, at + ins.size, count=0 if 'rep' in m else 1)
        except UcError:
            ref_fault = True
        ref_fault = ref_fault or uc_fault[0] or uc.reg_read(UC_X86_REG_EIP) != at + ins.size
        # ours
        ctypes.memmove(MEMP + SCRATCH, scratch, SCRATCH_SZ); ctypes.memmove(MEMP + STACK, stack, STACK_SZ)
        c = CPU(); c.r[:] = regs; c.fop = 0; c.fexp = flags_in; c.df = df
        for i in range(8):
            for j in range(4): c.xmm[4 * i + j] = xmm_in[i][j]
        our_fault = bool(T.t_run(k, ctypes.byref(c)))
        checked += 1
        if ref_fault or our_fault:
            if ref_fault != our_fault:
                fails[k].append(f"fault mismatch ref={ref_fault} ours={our_fault} regs={[hex(v) for v in regs]}")
            continue
        out_ref = [uc.reg_read(r) for r in REGS]
        if list(c.r) != out_ref:
            diff = [(L.REG32[i], hex(regs[i]), hex(out_ref[i]), hex(c.r[i])) for i in range(8) if c.r[i] != out_ref[i]]
            fails[k].append(f"regs (name,in,ref,ours): {diff}")
            continue
        xr = [uc.reg_read(UC_X86_REG_XMM0 + i) for i in range(8)]
        xo = [sum(c.xmm[4 * i + j] << (32 * j) for j in range(4)) for i in range(8)]
        if xr != xo:
            fails[k].append(f"xmm differs: {[(i, hex(xr[i]), hex(xo[i])) for i in range(8) if xr[i] != xo[i]]}")
            continue
        fm = defined_flags(ins, regs)
        fr = uc.reg_read(UC_X86_REG_EFLAGS) & fm
        fo = T.t_flags(ctypes.byref(c)) & fm
        if fr != fo:
            fails[k].append(f"flags in={flags_in:#x} ref={fr:#x} ours={fo:#x} mask={fm:#x} regs={[hex(v) for v in regs]}")
            continue
        if uc.mem_read(SCRATCH, SCRATCH_SZ) != ctypes.string_at(MEMP + SCRATCH, SCRATCH_SZ) or \
           uc.mem_read(STACK, STACK_SZ) != ctypes.string_at(MEMP + STACK, STACK_SZ):
            fails[k].append("memory differs")

print(f"executed {checked} trials over {len(lifted)} instruction samples")
bad_forms = collections.Counter()
for k, msgs in fails.items():
    ins = lifted[k][0]
    bad_forms[ins.mnemonic] += 1
    print(f"FAIL {ins.address:#x}: {ins.mnemonic} {ins.op_str}  ({len(msgs)}/{TRIALS})  e.g. {msgs[0]}")
print("RESULT:", "ALL PASS" if not fails else f"{len(fails)} failing samples {dict(bad_forms)}")
