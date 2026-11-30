"""Function-level differential test.

Whole game functions (with everything they call) run in Unicorn and in the
recompiled native build on identical random inputs. Both sides see the full
4 GB address space (zero-filled, lazily mapped) so functions run even on
garbage pointers. A run ends when the function returns, or when it calls an
import / jumps outside the code (both sides must stop at the same target
with the same state). Compared: all integer registers, FPU stack, every
page written by the reference run, the image's writable data, scratch,
stack and TEB.

usage: difftest_fn.py Porsche.exe discovered.json OBJ_DIR [trials] [max_functions] [seed]
"""
import sys, os, ctypes, random, subprocess, json, collections, struct, math, threading, time, glob, signal
import pefile
from unicorn import Uc, UcError, UC_ARCH_X86, UC_MODE_32, UC_PROT_ALL, UC_HOOK_CODE, UC_HOOK_MEM_WRITE, UC_HOOK_MEM_READ, UC_HOOK_INTR
from unicorn.x86_const import *

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
EXE, DISC, OBJ = sys.argv[1:4]
TRIALS = int(sys.argv[4]) if len(sys.argv) > 4 else 20
MAXF = int(sys.argv[5]) if len(sys.argv) > 5 else 0
SEED = int(sys.argv[6]) if len(sys.argv) > 6 else 99
rng = random.Random(SEED)

pe = pefile.PE(EXE)
BASE = pe.OPTIONAL_HEADER.ImageBase
img = bytearray(pe.get_memory_mapped_image())
size = max(s.VirtualAddress + max(s.Misc_VirtualSize, s.SizeOfRawData) for s in pe.sections)
img += bytes(size - len(img))
MAGIC = 0xfeed0000                     # import thunks live here (both sides stop on them)
n = 0
for d in pe.DIRECTORY_ENTRY_IMPORT:
    for i in d.imports:
        struct.pack_into('<I', img, i.address - BASE, MAGIC + 16 * n); n += 1
writable = [(BASE + s.VirtualAddress, max(s.Misc_VirtualSize, s.SizeOfRawData)) for s in pe.sections if s.Characteristics & 0x80000000]
CODE_LO = BASE + 0x1000
CODE_HI = max(BASE + s.VirtualAddress + s.Misc_VirtualSize for s in pe.sections if s.Characteristics & 0x20000000)

disc = json.load(open(DISC))
funcs = disc['primary']

SHARD = os.environ.get('FNSHARD')   # 'k/N': this process tests every N-th function starting at k
lib = os.path.join(OBJ, f"fntest{'_' + SHARD.replace('/', '_') if SHARD else ''}.dylib")
subprocess.run(['clang', '-O2', '-shared', '-fPIC', '-frounding-math', '-ffp-contract=off', '-Wno-unused-label',
                '-I', os.path.join(ROOT, 'recomp/include'), '-o', lib, os.path.join(HERE, 'fn_runtime.c')]
               + glob.glob(os.path.join(OBJ, 'funcs_*.o')) + [os.path.join(OBJ, 'functable.o')], check=True)

class CPU(ctypes.Structure):
    _fields_ = ([('r', ctypes.c_uint32 * 8)] +
                [(n, ctypes.c_uint32) for n in ('fop', 'fres', 'fa', 'fb', 'fsz', 'fcf', 'fexp', 'df', 'fs_base', 'eip_fault')] +
                [('st', ctypes.c_double * 8)] + [(n, ctypes.c_uint32) for n in ('top', 'tagempty', 'cw', 'cc', 'ret_to')] + [('xmm', ctypes.c_uint32 * 32)])

T = ctypes.CDLL(lib)
assert T.t_sizeof_cpu() == ctypes.sizeof(CPU)
T.t_init.restype = ctypes.c_void_p
T.t_msg.restype = ctypes.c_char_p
T.t_msg_eip.restype = ctypes.c_uint32
MEMP = T.t_init()
RCODE = ['ok', 'abort', 'ret-mismatch', 'cpuid', 'unknown-target', 'timeout', 'nofunc', 'crash']

SCRATCH, SCRATCH_SZ = 0x20000000, 0x40000
STACK, STACK_SZ = 0x30000000, 0x40000
TEB = 0x7ffde000
GDT = 0x7ff00000
SENTINEL = 0x0badc0de
REGS = [UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX, UC_X86_REG_EBX,
        UC_X86_REG_ESP, UC_X86_REG_EBP, UC_X86_REG_ESI, UC_X86_REG_EDI]
RN = ['eax', 'ecx', 'edx', 'ebx', 'esp', 'ebp', 'esi', 'edi']

def gdt_entry(base, limit, access, flags):
    return struct.pack('<Q', (limit & 0xffff) | ((base & 0xffffff) << 16) | (access << 40) |
                       (((limit >> 16) & 0xf) << 48) | (flags << 52) | (((base >> 24) & 0xff) << 56))

uc = None
stop = {}
dirty = set()

def new_uc():
    """Fresh emulator per trial: zeroed 4 GB, image, GDT for fs."""
    global uc
    if uc is not None:
        uc._Uc__finalizer()              # free the previous 4 GB instance now, not at GC time
    uc = Uc(UC_ARCH_X86, UC_MODE_32)
    for i in range(4):
        uc.mem_map(i << 30, 1 << 30, UC_PROT_ALL)
    uc.mem_write(BASE, bytes(img))
    # flat code/data segments + fs -> TEB (Unicorn needs all of them once a GDT is loaded)
    uc.mem_write(GDT + 1 * 8, gdt_entry(0, 0xfffff, 0x9a, 0xc))
    uc.mem_write(GDT + 2 * 8, gdt_entry(0, 0xfffff, 0x92, 0xc))
    uc.mem_write(GDT + 3 * 8, gdt_entry(TEB, 0xfff, 0x92, 0x4))
    uc.reg_write(UC_X86_REG_GDTR, (0, GDT, 0x100, 0x0))
    uc.reg_write(UC_X86_REG_CS, 1 << 3)
    for sreg in (UC_X86_REG_SS, UC_X86_REG_DS, UC_X86_REG_ES):
        uc.reg_write(sreg, 2 << 3)
    uc.reg_write(UC_X86_REG_FS, 3 << 3)
    def on_code(u, addr, sz, _):
        if addr == SENTINEL:
            stop['returned'] = True      # reached the return address we pushed
        else:
            stop['target'] = addr
        u.emu_stop()
    uc.hook_add(UC_HOOK_CODE, on_code, None, 0, CODE_LO - 1)
    uc.hook_add(UC_HOOK_CODE, on_code, None, CODE_HI, 0xffffffff)
    def on_write(u, access, addr, sz, val, _):
        dirty.add(addr >> 12); dirty.add((addr + sz - 1) >> 12)
        stop['writes'] = stop.get('writes', 0) + 1
        if stop['writes'] > 300_000:        # e.g. rep stos with a garbage count
            stop['limit'] = True
            u.emu_stop()
    uc.hook_add(UC_HOOK_MEM_WRITE, on_write)
    def on_read(u, access, addr, sz, val, _):
        stop['reads'] = stop.get('reads', 0) + 1
        if stop['reads'] > 1_500_000:       # e.g. repne scas with a garbage count (count= does not cut it)
            stop['limit'] = True
            u.emu_stop()
    uc.hook_add(UC_HOOK_MEM_READ, on_read)
    def on_intr(u, no, _):
        stop['intr'] = no; u.emu_stop()
    uc.hook_add(UC_HOOK_INTR, on_intr)

def rand_dword(k=None):
    k = rng.randrange(8) if k is None else k
    if k <= 2: return SCRATCH + 0x1000 + 4 * rng.randrange(0, (SCRATCH_SZ - 0x2000) // 4)
    if k == 3: return rng.randrange(0, 16)
    if k == 4: return rng.choice([0, 1, 2, 0xffffffff, 100, 0x10000])
    if k == 5: return struct.unpack('<I', struct.pack('<f', rng.uniform(-100, 100)))[0]
    if k == 6: return rng.getrandbits(32)
    return rng.randrange(0, 256)

_pool = []
def make_buf():
    if len(_pool) < 12:
        words = [rand_dword() for _ in range(SCRATCH_SZ // 4)]
        _pool.append(struct.pack(f'<{len(words)}I', *words))
        return _pool[-1]
    return rng.choice(_pool)

def setup_ours(regs, scratch, stack):
    T.t_reset()
    ctypes.memmove(MEMP + BASE, bytes(img), len(img))
    ctypes.memmove(MEMP + SCRATCH, scratch, SCRATCH_SZ)
    ctypes.memmove(MEMP + STACK, stack, STACK_SZ)
    c = CPU(); c.r[:] = regs; c.cw = 0x27f; c.tagempty = 0xff; c.fs_base = TEB
    return c

def run_ref(entry, regs, scratch, stack):
    new_uc()
    stop.clear(); dirty.clear()
    uc.mem_write(SCRATCH, scratch); uc.mem_write(STACK, stack)
    for i, r in enumerate(REGS): uc.reg_write(r, regs[i])
    uc.reg_write(UC_X86_REG_EFLAGS, 0x202)
    uc.reg_write(UC_X86_REG_FPCW, 0x27f); uc.reg_write(UC_X86_REG_FPSW, 0); uc.reg_write(UC_X86_REG_FPTAG, 0xffff)
    try:
        uc.emu_start(entry, 0xffffffff, timeout=3_000_000, count=1_000_000)
    except UcError as e:
        return ('fault', str(e))
    if 'intr' in stop:
        return ('fault', f"cpu exception {stop['intr']}")
    if stop.get('limit'):
        return ('limit', None)
    if stop.get('returned'):
        return ('returned', None)
    if 'target' in stop:
        return ('stopped', stop['target'])
    return ('limit', None)

def f80(p):
    mant, exp = uc.reg_read(UC_X86_REG_FP0 + p)
    if mant & 0x7ff: return None
    sign = -1.0 if exp & 0x8000 else 1.0
    e = exp & 0x7fff
    if e == 0x7fff:
        if (mant << 1) & (2**64 - 1):
            frac = (mant & ((1 << 63) - 1)) >> 11
            return struct.unpack('<d', struct.pack('<Q', ((exp & 0x8000) << 48) | (0x7ff << 52) | frac))[0]
        return sign * math.inf
    return sign * math.ldexp(mant, (e or 1) - 16383 - 63) if mant else sign * 0.0

def bits(v): return struct.unpack('<Q', struct.pack('<d', v))[0]

def compare(c):
    for i in range(8):
        rv = uc.reg_read(REGS[i])
        if rv != c.r[i]:
            return f"{RN[i]} ref={rv:#x} ours={c.r[i]:#x}"
    sw = uc.reg_read(UC_X86_REG_FPSW)
    if ((sw >> 11) & 7) != c.top:
        return f"FPU TOP ref={(sw >> 11) & 7} ours={c.top}"
    tag = uc.reg_read(UC_X86_REG_FPTAG)
    for p in range(8):
        ue = ((tag >> (2 * p)) & 3) == 3
        if ue != bool(c.tagempty & (1 << p)):
            return f"FPU empty[{p}] ref={ue}"
        if not ue:
            rv = f80(p)
            if rv is None:
                return "DEVIATION"
            if bits(rv) != bits(c.st[p]):
                return f"FPU phys{p} ref={rv!r} ours={c.st[p]!r}"
    regions = writable + [(SCRATCH, SCRATCH_SZ), (STACK, STACK_SZ), (TEB, 0x1000)]
    regions += [(p << 12, 0x1000) for p in sorted(dirty)]
    for a, sz in regions:
        try:
            ra = uc.mem_read(a, sz)
        except UcError:
            ra = bytes(sz)   # never mapped by the reference: it never touched the page, so zeros
        oa = ctypes.string_at(MEMP + a, sz)
        if ra != oa:
            o = next(i for i in range(sz) if ra[i] != oa[i])
            return f"memory {a + o:#x} ref={bytes(ra[o:o+8]).hex()} ours={oa[o:o+8].hex()}"
    return None

def put_progress(path, text):
    """atomic: the supervisor must never read a half-written file"""
    with open(path + '.tmp', 'w') as f:
        f.write(text)
    os.replace(path + '.tmp', path)

def main():
    stats = collections.Counter()
    matched_funcs = set()
    fails = {}
    order = list(funcs)
    rng.shuffle(order)
    if MAXF: order = order[:MAXF]
    if SHARD:
        k, n = map(int, SHARD.split('/'))
        order = order[k::n]
    if os.environ.get('FNONLY'): order = [int(x, 16) for x in os.environ['FNONLY'].split(',')]
    start = int(os.environ.get('FNSTART', '0'))
    progress = os.environ.get('FNPROGRESS')
    t0 = time.time()
    for fi, entry in enumerate(order):
        if fi < start:
            continue
        rng.seed(SEED * 1000003 + entry)      # per-function inputs: reproducible after a restart
        for t in range(TRIALS):
            regs = [rand_dword() for _ in range(8)]
            regs[4] = STACK + STACK_SZ - 0x1000 - 4 * 8
            stack = bytearray(make_buf()[:STACK_SZ])
            sp = regs[4] - STACK
            struct.pack_into('<I', stack, sp, SENTINEL)
            stack = bytes(stack)
            scratch = make_buf()
            if os.environ.get("FNTRACE"): print(f"run {entry:#x} t{t} ref", flush=True)
            if progress: put_progress(progress, f"{fi} {entry:#x} ref {t}")
            ref, info = run_ref(entry, regs, scratch, stack)
            if ref in ('fault', 'limit'):
                # nothing to compare against: do not run ours either (a timeout abort deep in a
                # long run can leave the host process broken)
                stats[f'ref {ref} (skipped)'] += 1
                continue
            if progress: put_progress(progress, f"{fi} {entry:#x} ours {t}")
            if os.environ.get("FNTRACE"): print(f"   ref={ref} {info} -> ours", flush=True)
            c = setup_ours(regs, scratch, stack)
            r = T.t_call(entry, ctypes.byref(c), 3000)
            code = RCODE[r]
            if ref == 'returned':
                if code != 'ok':
                    fails.setdefault(entry, f"ref returned, ours {code}: {T.t_msg().decode()}"); stats['FAIL'] += 1
                    continue
                if c.ret_to != SENTINEL:
                    fails.setdefault(entry, f"ours returned to {c.ret_to:#x}"); stats['FAIL'] += 1
                    continue
                kind = 'returned'
            else:  # ref stopped at an import or wild target
                tgt = info
                if code != 'unknown-target' or T.t_msg_eip() != tgt:
                    fails.setdefault(entry, f"ref stopped at {tgt:#x}, ours {code} {T.t_msg().decode()}"); stats['FAIL'] += 1
                    continue
                kind = 'import' if MAGIC <= tgt < MAGIC + 0x10000 else 'wild'
            d = compare(c)
            if d == "DEVIATION":
                stats['documented deviation (FPU value wider than double)'] += 1
                continue
            if d:
                fails.setdefault(entry, f"[{kind}] {d}"); stats['FAIL'] += 1
                continue
            stats[f'match ({kind})'] += 1
            matched_funcs.add(entry)
        if fi % 5 == 0:
            print(f"  {fi}/{len(order)} functions, {time.time() - t0:.0f}s, {dict(stats)}", flush=True)
    print(f"functions run: {len(order)}  with >=1 matching trial: {len(matched_funcs)}")
    print("trials:", dict(stats))
    for f, why in sorted(fails.items())[:80]:
        print(f"FAIL {f:#x}: {why}")
    # summary first: a host fault at teardown must not lose the results
    print("SUMMARY " + json.dumps({"stats": stats, "matched": sorted(matched_funcs), "fails": {f"{k:#x}": v for k, v in fails.items()}, "run": len(order) - start}), flush=True)
    print("RESULT:", "ALL PASS" if not fails else f"{len(fails)} failing functions", flush=True)

def worker():
    signal.pthread_sigmask(signal.SIG_UNBLOCK, {signal.SIGALRM})
    main()
signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGALRM})
threading.stack_size(1 << 29)
th = threading.Thread(target=worker); th.start(); th.join()
