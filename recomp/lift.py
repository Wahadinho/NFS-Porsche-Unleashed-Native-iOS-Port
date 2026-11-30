"""Translate one x86-32 instruction (capstone, detail=True) into C statements.

Control flow (jcc/jmp/call/ret/loop) is emitted by the function generator;
here we only provide cond_index() for it. Everything that is not supported
raises Unsupported, so nothing is ever silently mistranslated.
"""
from capstone.x86 import (X86_OP_REG, X86_OP_MEM, X86_OP_IMM, X86_REG_INVALID,
                          X86_REG_FS, X86_REG_ES, X86_REG_DS, X86_REG_SS, X86_REG_CS)


class Unsupported(Exception):
    pass


REG32 = ['eax', 'ecx', 'edx', 'ebx', 'esp', 'ebp', 'esi', 'edi']
REG16 = ['ax', 'cx', 'dx', 'bx', 'sp', 'bp', 'si', 'di']
REG8 = ['al', 'cl', 'dl', 'bl', 'ah', 'ch', 'dh', 'bh']
REGIDX = {}
for i, n in enumerate(REG32): REGIDX[n] = (32, i)
for i, n in enumerate(REG16): REGIDX[n] = (16, i)
for i, n in enumerate(REG8): REGIDX[n] = (8, i)

CC = {'o': 0, 'no': 1, 'b': 2, 'c': 2, 'nae': 2, 'ae': 3, 'nb': 3, 'nc': 3, 'e': 4, 'z': 4,
      'ne': 5, 'nz': 5, 'be': 6, 'na': 6, 'a': 7, 'nbe': 7, 's': 8, 'ns': 9, 'p': 10, 'pe': 10,
      'np': 11, 'po': 11, 'l': 12, 'nge': 12, 'ge': 13, 'nl': 13, 'le': 14, 'ng': 14, 'g': 15, 'nle': 15}


def cond_index(mnemonic, prefix):
    """'jne' with prefix 'j' -> 5"""
    return CC[mnemonic[len(prefix):]]


def mask(sz):
    return (1 << sz) - 1


class Ctx:
    def __init__(self, ins):
        self.ins = ins
        self.regname = ins.reg_name

    def reg(self, r):
        name = self.regname(r)
        if name not in REGIDX:
            raise Unsupported(f"register {name}")
        return REGIDX[name]

    def addr(self, op):
        m = op.mem
        parts = []
        if m.base != X86_REG_INVALID:
            sz, i = self.reg(m.base)
            if sz != 32:
                raise Unsupported("16-bit addressing")
            parts.append(f"c->r[{i}]")
        if m.index != X86_REG_INVALID:
            sz, i = self.reg(m.index)
            parts.append(f"c->r[{i}]" + (f"*{m.scale}u" if m.scale != 1 else ""))
        if m.disp or not parts:
            parts.append(f"0x{m.disp & 0xffffffff:x}u")
        if m.segment == X86_REG_FS:
            parts.append("c->fs_base")
        elif m.segment not in (X86_REG_INVALID, X86_REG_DS, X86_REG_SS, X86_REG_ES, X86_REG_CS):
            raise Unsupported(f"segment {self.regname(m.segment)}")
        return "(uint32_t)(" + " + ".join(parts) + ")"

    def size(self, op):
        return op.size * 8

    def read(self, op, sz=None):
        sz = sz or self.size(op)
        if op.type == X86_OP_REG:
            rsz, i = self.reg(op.reg)
            return {32: f"c->r[{i}]", 16: f"(uint32_t)get16(c,{i})", 8: f"(uint32_t)get8(c,{i})"}[rsz]
        if op.type == X86_OP_IMM:
            return f"0x{op.imm & mask(sz):x}u"
        if op.type == X86_OP_MEM:
            return {32: f"rd32({self.addr(op)})", 16: f"(uint32_t)rd16({self.addr(op)})",
                    8: f"(uint32_t)rd8({self.addr(op)})"}[sz]
        raise Unsupported("operand type")

    def write(self, op, val):
        sz = self.size(op)
        if op.type == X86_OP_REG:
            rsz, i = self.reg(op.reg)
            return {32: f"c->r[{i}] = {val};", 16: f"set16(c,{i},(uint16_t)({val}));",
                    8: f"set8(c,{i},(uint8_t)({val}));"}[rsz]
        if op.type == X86_OP_MEM:
            return {32: f"wr32({self.addr(op)}, {val});", 16: f"wr16({self.addr(op)}, (uint16_t)({val}));",
                    8: f"wr8({self.addr(op)}, (uint8_t)({val}));"}[sz]
        raise Unsupported("write to operand type")


ARITH = {'add': 'FOP_ADD', 'sub': 'FOP_SUB', 'cmp': 'FOP_SUB', 'and': 'FOP_LOGIC',
         'or': 'FOP_LOGIC', 'xor': 'FOP_LOGIC', 'test': 'FOP_LOGIC', 'adc': 'FOP_ADC', 'sbb': 'FOP_SBB'}
OPER = {'add': '+', 'sub': '-', 'cmp': '-', 'and': '&', 'or': '|', 'xor': '^', 'test': '&'}
STRSZ = {'b': 8, 'w': 16, 'd': 32}
NOPS = {'nop', 'wait', 'prefetcht0', 'prefetchw', 'prefetchnta', 'prefetcht1', 'prefetcht2'}


def xmm_index(ins, op):
    name = ins.reg_name(op.reg)
    if not name.startswith('xmm'):
        raise Unsupported(f"register {name}")
    return int(name[3:])


def lift_sse_scalar(x, ins, m, ops):
    d, s_ = ops
    if m == 'cvttsd2si':   # truncate a double to int32; out of range / NaN -> 0x80000000 (integer indefinite)
        if s_.type == X86_OP_MEM:
            src = f"rdf64({x.addr(s_)})"
        else:
            src = f"xmm_d(c, {xmm_index(ins, s_)})"
        return "{ " + f"double v = {src}; double t = trunc(v); " + x.write(d, "(uint32_t)((t >= -2147483648.0 && t <= 2147483647.0) ? (int32_t)t : (int32_t)0x80000000)") + " }"
    if m == 'movss':
        if d.type == X86_OP_REG and s_.type == X86_OP_MEM:     # load: upper lanes zeroed
            return "{ " + f"c->xmm[{xmm_index(ins, d)}][0] = rd32({x.addr(s_)}); c->xmm[{xmm_index(ins, d)}][1] = c->xmm[{xmm_index(ins, d)}][2] = c->xmm[{xmm_index(ins, d)}][3] = 0;" + " }"
        if d.type == X86_OP_MEM:                                 # store low lane
            return "{ " + f"wr32({x.addr(d)}, c->xmm[{xmm_index(ins, s_)}][0]);" + " }"
        return "{ " + f"c->xmm[{xmm_index(ins, d)}][0] = c->xmm[{xmm_index(ins, s_)}][0];" + " }"   # reg-reg: low lane only
    # comiss / ucomiss: same flags as fcomi (exception differences are not modelled)
    a = f"(double)xmm_f(c, {xmm_index(ins, d)})"
    if s_.type == X86_OP_MEM:
        b = f"rdf32({x.addr(s_)})"
    else:
        b = f"(double)xmm_f(c, {xmm_index(ins, s_)})"
    return "{ " + f"fcomi(c, {a}, {b});" + " }"


def lift(ins):
    """Return C code (a single block) for a non-control-flow instruction."""
    x = Ctx(ins)
    m = ins.mnemonic
    ops = ins.operands
    E = []

    if m.startswith('lock '):
        m = m[5:]

    if m in ('emms', 'femms'):
        return "{ c->tagempty = 0xffu; }"   # exact: marks all x87 registers empty
    # scalar SSE float moves/compares (used by compiler-generated code in the OpenGL driver)
    if m in ('movss', 'comiss', 'ucomiss', 'cvttsd2si'):
        return lift_sse_scalar(x, ins, m, ops)
    if m.startswith('cmov'):
        return "{ " + f"if (cond(c, {cond_index(m, 'cmov')})) {{ {x.write(ops[0], x.read(ops[1], x.size(ops[0])))} }}" + " }"
    groups = {ins.group_name(g) for g in ins.groups}
    if groups & {'mmx', '3dnow', 'sse1', 'sse2', 'sse3', 'ssse3', 'sse41', 'sse42', 'avx'}:
        raise Unsupported(f"SIMD {ins.mnemonic}")   # game is told via cpuid that there is no SIMD

    if m in NOPS:
        return "{ }"

    if m == 'mov':
        E.append(x.write(ops[0], x.read(ops[1], x.size(ops[0]))))
    elif m in ('movzx', 'movsx'):
        ssz, dsz = x.size(ops[1]), x.size(ops[0])
        v = x.read(ops[1])
        if m == 'movsx':
            v = f"(uint32_t)(int32_t)(int{ssz}_t)({v})"
        E.append(x.write(ops[0], f"({v}) & 0x{mask(dsz):x}u"))
    elif m == 'lea':
        E.append(x.write(ops[0], x.addr(ops[1])))
    elif m in ARITH:
        sz = x.size(ops[0])
        E.append(f"uint32_t a = {x.read(ops[0])}, b = {x.read(ops[1], sz)};")
        if m in ('adc', 'sbb'):
            sign = '+' if m == 'adc' else '-'
            E.append(f"uint32_t cf = flag_cf(c); uint32_t r = a {sign} b {sign} cf;")
            E.append("c->fcf = cf;")
        else:
            E.append(f"uint32_t r = a {OPER[m]} b;")
        E.append(f"setf(c, {ARITH[m]}, {sz}, r, a, b);")
        if m not in ('cmp', 'test'):
            E.append(x.write(ops[0], f"r & 0x{mask(sz):x}u"))
    elif m in ('inc', 'dec'):
        sz = x.size(ops[0])
        E.append(f"uint32_t a = {x.read(ops[0])}; uint32_t cf = flag_cf(c);")
        E.append(f"uint32_t r = a {'+' if m == 'inc' else '-'} 1u; c->fcf = cf;")
        E.append(f"setf(c, {'FOP_INC' if m == 'inc' else 'FOP_DEC'}, {sz}, r, a, 1u);")
        E.append(x.write(ops[0], f"r & 0x{mask(sz):x}u"))
    elif m == 'neg':
        sz = x.size(ops[0])
        E.append(f"uint32_t a = {x.read(ops[0])}; uint32_t r = 0u - a;")
        E.append(f"setf(c, FOP_SUB, {sz}, r, 0u, a);")
        E.append(x.write(ops[0], f"r & 0x{mask(sz):x}u"))
    elif m == 'not':
        sz = x.size(ops[0])
        E.append(x.write(ops[0], f"~{x.read(ops[0])} & 0x{mask(sz):x}u"))
    elif m in ('shl', 'sal', 'shr', 'sar'):
        E += lift_shift(x, m, ops)
    elif m in ('rol', 'ror', 'rcl', 'rcr'):
        E += lift_rotate(x, m, ops)
    elif m in ('shld', 'shrd'):
        sz = x.size(ops[0])
        if sz != 32:
            raise Unsupported("16-bit shld/shrd")
        E.append(f"uint32_t n = ({x.read(ops[2], 8)}) & 31u;")
        E.append(f"if (n) {{ uint32_t d = {x.read(ops[0])}, s = {x.read(ops[1])}; uint32_t r, cf;")
        if m == 'shld':
            E.append("r = (uint32_t)((((uint64_t)d << 32 | s) << n) >> 32); cf = (d >> (32 - n)) & 1u;")
        else:
            E.append("r = (uint32_t)((((uint64_t)s << 32 | d) >> n)); cf = (d >> (n - 1)) & 1u;")
        E.append("setf_szp(c, 32, r, cf, ((r ^ d) >> 31) & 1u, 0);")
        E.append(x.write(ops[0], "r") + " }")
    elif m == 'imul':
        E += lift_imul(x, ops)
    elif m == 'mul':
        sz = x.size(ops[0])
        if sz == 32:
            E.append(f"uint64_t p = (uint64_t)c->r[EAX] * {x.read(ops[0])};")
            E.append("c->r[EAX] = (uint32_t)p; c->r[EDX] = (uint32_t)(p >> 32);")
            E.append("setf_szp(c, 32, (uint32_t)p, (p >> 32) != 0, (p >> 32) != 0, 0);")
        elif sz == 8:
            E.append(f"uint32_t p = (c->r[EAX] & 0xffu) * {x.read(ops[0])};")
            E.append("set16(c, EAX, (uint16_t)p); setf_szp(c, 8, p, (p >> 8) != 0, (p >> 8) != 0, 0);")
        else:
            raise Unsupported("mul16")
    elif m in ('div', 'idiv'):
        E += lift_div(x, m, ops)
    elif m == 'cdq':
        E.append("c->r[EDX] = (uint32_t)((int32_t)c->r[EAX] >> 31);")
    elif m == 'cwde':
        E.append("c->r[EAX] = (uint32_t)(int32_t)(int16_t)c->r[EAX];")
    elif m == 'cbw':
        E.append("set16(c, EAX, (uint16_t)(int16_t)(int8_t)c->r[EAX]);")
    elif m == 'cwd':
        E.append("set16(c, EDX, (uint16_t)((int16_t)c->r[EAX] >> 15));")
    elif m.startswith('set'):
        E.append(x.write(ops[0], f"(uint32_t)cond(c, {cond_index(m, 'set')})"))
    elif m in ('bt', 'bts', 'btr', 'btc'):
        E += lift_bt(x, m, ops)
    elif m == 'bswap':
        E.append(x.write(ops[0], f"__builtin_bswap32({x.read(ops[0])})"))
    elif m == 'xchg':
        E.append(f"uint32_t a = {x.read(ops[0])}, b = {x.read(ops[1])};")
        E.append(x.write(ops[0], "b"))
        E.append(x.write(ops[1], "a"))
    elif m == 'push':
        sz = x.size(ops[0]) if ops[0].type != X86_OP_IMM else 32
        if sz == 32:
            E.append(f"uint32_t v = {x.read(ops[0], 32)}; push32(c, v);")
        elif sz == 16:
            E.append(f"uint32_t v = {x.read(ops[0])}; push16(c, (uint16_t)v);")
        else:
            raise Unsupported("push size")
    elif m == 'pop':
        sz = x.size(ops[0])
        if sz == 32:
            E.append("uint32_t v = pop32(c);")
        elif sz == 16:
            E.append("uint32_t v = pop16(c);")
        else:
            raise Unsupported("pop size")
        E.append(x.write(ops[0], "v"))
    elif m == 'pushfd':
        E.append("push32(c, get_eflags(c));")
    elif m == 'popfd':
        E.append("set_eflags(c, pop32(c));")
    elif m == 'pushal':
        E.append("uint32_t sp = c->r[ESP]; for (int i = 0; i < 8; i++) push32(c, i == ESP ? sp : c->r[i]);")
    elif m == 'popal':
        E.append("for (int i = 7; i >= 0; i--) { uint32_t v = pop32(c); if (i != ESP) c->r[i] = v; }")
    elif m == 'leave':
        E.append("c->r[ESP] = c->r[EBP]; c->r[EBP] = pop32(c);")
    elif m == 'cld':
        E.append("c->df = 0;")
    elif m == 'std':
        E.append("c->df = 1;")
    elif m == 'sahf':
        E.append("uint32_t f = get_flags(c); uint32_t ah = (c->r[EAX] >> 8) & 0xffu;")
        E.append("set_flags_explicit(c, (f & F_OF) | (ah & (F_SF | F_ZF | F_AF | F_PF | F_CF)));")
    elif m == 'lahf':
        E.append("set8(c, 4, (uint8_t)((get_flags(c) & (F_SF | F_ZF | F_AF | F_PF | F_CF)) | 2u));")
    elif m == 'xlatb':
        E.append("set8(c, 0, rd8(c->r[EBX] + (c->r[EAX] & 0xffu)));")
    elif m == 'cpuid':
        E.append("rt_cpuid(c);")
    elif m == 'rdtsc':
        E.append("rt_rdtsc(c);")
    else:
        s = lift_string(m, ins)
        if s is None:
            raise Unsupported(m)
        E.append(s)
    return "{ " + " ".join(E) + " }"


def lift_shift(x, m, ops):
    sz = x.size(ops[0])
    cnt = x.read(ops[1], 8) if len(ops) > 1 else "1u"
    E = [f"uint32_t n = ({cnt}) & 31u;",
         f"if (n) {{ uint32_t a = {x.read(ops[0])}; uint32_t r; int cf, of;"]
    if m in ('shl', 'sal'):
        E.append(f"uint64_t w = (uint64_t)a << n; r = (uint32_t)w & 0x{mask(sz):x}u;"
                 f" cf = (int)((w >> {sz}) & 1u); of = (int)(((r >> {sz - 1}) & 1u) ^ (uint32_t)cf);")
    elif m == 'shr':
        E.append(f"r = (uint32_t)((uint64_t)a >> n); cf = (int)(((uint64_t)a >> (n - 1)) & 1u);"
                 f" of = (int)((a >> {sz - 1}) & 1u);")
    else:
        E.append(f"int64_t s = (int64_t)(int{sz}_t)a; r = (uint32_t)(s >> n) & 0x{mask(sz):x}u;"
                 f" cf = (int)((s >> (n - 1)) & 1); of = 0;")
    E.append(f"setf_szp(c, {sz}, r, cf, of, 0);")
    E.append(x.write(ops[0], "r") + " }")
    return E


def lift_rotate(x, m, ops):
    sz = x.size(ops[0])
    cnt = x.read(ops[1], 8) if len(ops) > 1 else "1u"
    E = [f"uint32_t n = ({cnt}) & 31u;"]
    if m in ('rol', 'ror'):
        E.append(f"if (n) {{ uint32_t a = {x.read(ops[0])}; uint32_t k = n % {sz}u; uint32_t r;")
        if m == 'rol':
            E.append(f"r = k ? ((a << k) | (a >> ({sz}u - k))) & 0x{mask(sz):x}u : a;"
                     f" int cf = r & 1u; int of = (int)(((r >> {sz - 1}) & 1u) ^ (uint32_t)cf);")
        else:
            E.append(f"r = k ? ((a >> k) | (a << ({sz}u - k))) & 0x{mask(sz):x}u : a;"
                     f" int cf = (r >> {sz - 1}) & 1u; int of = (int)(((r >> {sz - 1}) ^ (r >> {sz - 2})) & 1u);")
    else:
        E.append(f"uint32_t k = n % {sz + 1}u;")
        E.append(f"if (n) {{ uint32_t a = {x.read(ops[0])}; uint32_t r = a; int cf = flag_cf(c); int of;")
        E.append("for (uint32_t i = 0; i < k; i++) {")
        if m == 'rcl':
            E.append(f"int out = (r >> {sz - 1}) & 1u; r = ((r << 1) | (uint32_t)cf) & 0x{mask(sz):x}u; cf = out; }}"
                     f" of = (int)(((r >> {sz - 1}) & 1u) ^ (uint32_t)cf);")
        else:
            E.append(f"int out = r & 1u; r = (r >> 1) | ((uint32_t)cf << {sz - 1}); cf = out; }}"
                     f" of = (int)(((r >> {sz - 1}) ^ (r >> {sz - 2})) & 1u);")
    E.append("uint32_t f = get_flags(c) & ~(F_CF | F_OF);"
             " set_flags_explicit(c, f | (cf ? F_CF : 0) | (of ? F_OF : 0));")
    E.append(x.write(ops[0], "r") + " }")
    return E


def lift_imul(x, ops):
    if len(ops) == 1:
        sz = x.size(ops[0])
        if sz == 32:
            return [f"int64_t p = (int64_t)(int32_t)c->r[EAX] * (int32_t){x.read(ops[0])};",
                    "c->r[EAX] = (uint32_t)p; c->r[EDX] = (uint32_t)((uint64_t)p >> 32);",
                    "int ov = p != (int64_t)(int32_t)p; setf_szp(c, 32, (uint32_t)p, ov, ov, 0);"]
        if sz == 8:
            return [f"int32_t p = (int32_t)(int8_t)c->r[EAX] * (int8_t){x.read(ops[0])};",
                    "set16(c, EAX, (uint16_t)p);",
                    "int ov = p != (int32_t)(int8_t)p; setf_szp(c, 8, (uint32_t)p, ov, ov, 0);"]
        raise Unsupported("imul16")
    sz = x.size(ops[0])
    if sz != 32:
        raise Unsupported("imul16")
    a = x.read(ops[1]) if len(ops) == 3 else x.read(ops[0])
    b = x.read(ops[2], 32) if len(ops) == 3 else x.read(ops[1], 32)
    return [f"int64_t p = (int64_t)(int32_t){a} * (int32_t){b};",
            "int ov = p != (int64_t)(int32_t)p; setf_szp(c, 32, (uint32_t)p, ov, ov, 0);",
            x.write(ops[0], "(uint32_t)p")]


def lift_div(x, m, ops):
    sz = x.size(ops[0])
    eip = f"0x{x.ins.address:x}u"
    if sz == 32:
        if m == 'div':
            return [f"uint64_t n = ((uint64_t)c->r[EDX] << 32) | c->r[EAX]; uint32_t d = {x.read(ops[0])};",
                    f"if (!d || n / d > 0xffffffffu) guest_abort(c, {eip}, \"divide error\");",
                    "c->r[EAX] = (uint32_t)(n / d); c->r[EDX] = (uint32_t)(n % d);"]
        return [f"int64_t n = (int64_t)(((uint64_t)c->r[EDX] << 32) | c->r[EAX]); int32_t d = (int32_t){x.read(ops[0])};",
                f"if (!d || (n == INT64_MIN) || n / d > INT32_MAX || n / d < INT32_MIN) guest_abort(c, {eip}, \"divide error\");",
                "c->r[EAX] = (uint32_t)(int32_t)(n / d); c->r[EDX] = (uint32_t)(int32_t)(n % d);"]
    if sz == 8:
        if m == 'div':
            return [f"uint32_t n = c->r[EAX] & 0xffffu; uint32_t d = {x.read(ops[0])};",
                    f"if (!d || n / d > 0xffu) guest_abort(c, {eip}, \"divide error\");",
                    "set8(c, 0, (uint8_t)(n / d)); set8(c, 4, (uint8_t)(n % d));"]
        return [f"int32_t n = (int16_t)c->r[EAX]; int32_t d = (int8_t){x.read(ops[0])};",
                f"if (!d || n / d > 127 || n / d < -128) guest_abort(c, {eip}, \"divide error\");",
                "set8(c, 0, (uint8_t)(n / d)); set8(c, 4, (uint8_t)(n % d));"]
    raise Unsupported("div16")


def lift_bt(x, m, ops):
    sz = x.size(ops[0])
    if sz != 32:
        raise Unsupported("bt16")
    E = []
    if ops[0].type == X86_OP_MEM and ops[1].type == X86_OP_REG:
        E.append(f"int32_t off = (int32_t){x.read(ops[1])};"
                 f" uint32_t ad = {x.addr(ops[0])} + (uint32_t)((off >> 5) * 4); uint32_t bit = (uint32_t)off & 31u;"
                 " uint32_t v = rd32(ad);")
        store = "wr32(ad, v2);"
    else:
        E.append(f"uint32_t bit = {x.read(ops[1], 8)} & 31u; uint32_t v = {x.read(ops[0])};")
        store = x.write(ops[0], "v2")
    E.append("int cf = (v >> bit) & 1u;")
    if m != 'bt':
        op = {'bts': 'v | (1u << bit)', 'btr': 'v & ~(1u << bit)', 'btc': 'v ^ (1u << bit)'}[m]
        E.append(f"uint32_t v2 = {op}; {store}")
    E.append("set_flags_explicit(c, (get_flags(c) & ~F_CF) | (cf ? F_CF : 0));")
    return E


STRING_OPCODES = {0xa4, 0xa5, 0xa6, 0xa7, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf}


def lift_string(m, ins=None):
    if ins is not None and ins.opcode[0] not in STRING_OPCODES:
        return None   # e.g. SSE2 movsd/cmpsd share the mnemonic
    rep = None
    if m.startswith(('rep ', 'repe ', 'repne ')):
        rep, m = m.split(' ', 1)
    base, sfx = m[:-1], m[-1]
    if base not in ('movs', 'stos', 'scas', 'cmps', 'lods') or sfx not in STRSZ:
        return None
    sz = STRSZ[sfx]
    n = sz // 8
    rd = {8: 'rd8', 16: 'rd16', 32: 'rd32'}[sz]
    wr = {8: 'wr8', 16: 'wr16', 32: 'wr32'}[sz]
    acc = {8: '(c->r[EAX] & 0xffu)', 16: '(c->r[EAX] & 0xffffu)', 32: 'c->r[EAX]'}[sz]
    step = f"(c->df ? (uint32_t)-{n} : {n}u)"
    body = {
        'movs': f"{wr}(c->r[EDI], {rd}(c->r[ESI])); c->r[ESI] += {step}; c->r[EDI] += {step};",
        'stos': f"{wr}(c->r[EDI], ({'uint8_t' if sz == 8 else 'uint16_t' if sz == 16 else 'uint32_t'}){acc}); c->r[EDI] += {step};",
        'lods': (f"c->r[EAX] = {rd}(c->r[ESI]);" if sz == 32 else
                 f"{'set8(c,0,' if sz == 8 else 'set16(c,0,'}{rd}(c->r[ESI]));") + f" c->r[ESI] += {step};",
        'scas': f"{{ uint32_t a = {acc}, b = {rd}(c->r[EDI]); setf(c, FOP_SUB, {sz}, a - b, a, b); }} c->r[EDI] += {step};",
        'cmps': f"{{ uint32_t a = {rd}(c->r[ESI]), b = {rd}(c->r[EDI]); setf(c, FOP_SUB, {sz}, a - b, a, b); }}"
                f" c->r[ESI] += {step}; c->r[EDI] += {step};",
    }[base]
    if rep is None:
        return body
    if rep == 'rep' and base in ('scas', 'cmps'):
        rep = 'repe'
    stop = {'rep': '', 'repe': ' if (!flag_zf(c)) break;', 'repne': ' if (flag_zf(c)) break;'}[rep]
    return f"while (c->r[ECX]) {{ {body} c->r[ECX]--;{stop} }}"


# ------------------------------------------------------------------ x87 ----
# Decoded from the opcode bytes (not capstone mnemonics, which are
# ambiguous for fsub/fsubr in the DC/DE register forms).

PREFIXES = {0x26, 0x2e, 0x36, 0x3e, 0x64, 0x65, 0x66, 0x67, 0x9b}
# D8 /r and DC/DA/DE memory forms: dst = a OP b, a = ST0, b = source
OPS_ST0 = {0: '{a} + {b}', 1: '{a} * {b}', 4: '{a} - {b}', 5: '{b} - {a}', 6: '{a} / {b}', 7: '{b} / {a}'}
# DC/DE register forms: dst = ST(i), a = ST(i), b = ST0 (Intel: DC E8+i = FSUB ST(i),ST(0) ...)
OPS_STI = {0: '{a} + {b}', 1: '{a} * {b}', 4: '{b} - {a}', 5: '{a} - {b}', 6: '{b} / {a}', 7: '{a} / {b}'}
CONSTS = {0xe8: '1.0', 0xe9: 'M_LN10 / M_LN2', 0xea: 'M_LOG2E', 0xeb: 'M_PI', 0xec: 'M_LN2 / M_LN10',
          0xed: 'M_LN2', 0xee: '0.0'}


def is_x87(ins):
    b = bytes(ins.bytes)
    i = 0
    while i < len(b) and b[i] in PREFIXES:
        i += 1
    return i < len(b) and 0xd8 <= b[i] <= 0xdf


def lift_x87(ins):
    x = Ctx(ins)
    b = bytes(ins.bytes)
    i = 0
    while b[i] in PREFIXES:
        i += 1
    op, modrm = b[i], b[i + 1]
    mod, reg, rm = modrm >> 6, (modrm >> 3) & 7, modrm & 7
    mem = next((o for o in ins.operands if o.type == X86_OP_MEM), None)
    A = x.addr(mem) if mod != 3 else None
    E = []

    def bad():
        raise Unsupported(f"x87 {op:02x} {modrm:02x} ({ins.mnemonic})")

    if mod != 3:
        # ---------------- memory forms ----------------
        if op in (0xd8, 0xdc, 0xda, 0xde):
            src = {0xd8: f"rdf32({A})", 0xdc: f"rdf64({A})",
                   0xda: f"(double)(int32_t)rd32({A})", 0xde: f"(double)(int16_t)rd16({A})"}[op]
            E.append(f"double s = {src};")
            if reg in (2, 3):
                E.append("fcompare(c, ST(0), s);")
                if reg == 3:
                    E.append("fpop(c);")
            else:
                E.append("ST(0) = farith(c, " + OPS_ST0[reg].format(a='ST(0)', b='s') + ", ST(0), s);")
        elif op == 0xd9:
            if reg == 0: E.append(f"fpush(c, rdf32({A}));")
            elif reg == 2: E.append(f"wrf32({A}, ST(0));")
            elif reg == 3: E.append(f"wrf32({A}, ST(0)); fpop(c);")
            elif reg == 4: E.append(f"fldenv(c, {A});")
            elif reg == 5: E.append(f"fldcw(c, rd16({A}));")
            elif reg == 6: E.append(f"fnstenv(c, {A});")
            elif reg == 7: E.append(f"wr16({A}, (uint16_t)c->cw);")
            else: bad()
        elif op == 0xdb:
            if reg == 0: E.append(f"fpush(c, (double)(int32_t)rd32({A}));")
            elif reg == 1: E.append(f"wr32({A}, (uint32_t)fistt32(ST(0))); fpop(c);")    # fisttp m32
            elif reg == 2: E.append(f"wr32({A}, (uint32_t)fist32(ST(0)));")
            elif reg == 3: E.append(f"wr32({A}, (uint32_t)fist32(ST(0))); fpop(c);")
            elif reg == 5: E.append(f"fpush(c, rdf80({A}));")
            elif reg == 7: E.append(f"wrf80({A}, ST(0)); fpop(c);")
            else: bad()
        elif op == 0xdd:
            if reg == 0: E.append(f"fpush(c, rdf64({A}));")
            elif reg == 1: E.append(f"wr64({A}, (uint64_t)fistt64x(ST(0))); fpop(c);")    # fisttp m64
            elif reg == 2: E.append(f"wrf64({A}, ST(0));")
            elif reg == 3: E.append(f"wrf64({A}, ST(0)); fpop(c);")
            elif reg == 4: E.append(f"frstor(c, {A});")
            elif reg == 6: E.append(f"fnsave(c, {A});")
            elif reg == 7: E.append(f"wr16({A}, fstsw(c));")
            else: bad()
        elif op == 0xdf:
            if reg == 0: E.append(f"fpush(c, (double)(int16_t)rd16({A}));")
            elif reg == 1: E.append(f"wr16({A}, (uint16_t)fistt16(ST(0))); fpop(c);")    # fisttp m16
            elif reg == 2: E.append(f"wr16({A}, (uint16_t)fist16(ST(0)));")
            elif reg == 3: E.append(f"wr16({A}, (uint16_t)fist16(ST(0))); fpop(c);")
            elif reg == 5: E.append(f"fpush(c, fild64((int64_t)rd64({A})));")
            elif reg == 7: E.append(f"wr64({A}, (uint64_t)fist64x(ST(0))); fpop(c);")
            else: bad()
        else:
            bad()
        return "{ " + " ".join(E) + " }"

    # ---------------- register forms ----------------
    si = f"ST({rm})"
    if op == 0xd8:
        if reg in (2, 3):
            E.append(f"fcompare(c, ST(0), {si});" + (" fpop(c);" if reg == 3 else ""))
        else:
            E.append("ST(0) = farith(c, " + OPS_ST0[reg].format(a='ST(0)', b=si) + f", ST(0), {si});")
    elif op in (0xdc, 0xde):
        if reg in (2, 3):
            if op == 0xde and modrm == 0xd9:
                E.append("fcompare(c, ST(0), ST(1)); fpop(c); fpop(c);")  # fcompp
            elif op == 0xdc:
                E.append(f"fcompare(c, ST(0), {si});" + (" fpop(c);" if reg == 3 else ""))
            else:
                bad()
        else:
            E.append(f"{si} = farith(c, " + OPS_STI[reg].format(a=si, b='ST(0)') + f", {si}, ST(0));")
            if op == 0xde:
                E.append("fpop(c);")
    elif op == 0xd9:
        if reg == 0:
            E.append(f"double v = {si}; fpush(c, v);")
        elif reg == 1:
            E.append(f"double t = ST(0); ST(0) = {si}; {si} = t;"
                     f" c->tagempty &= ~((1u << c->top) | (1u << ((c->top + {rm}) & 7)));")
        elif modrm == 0xd0:
            pass  # fnop
        elif modrm == 0xe0: E.append("ST(0) = -ST(0);")
        elif modrm == 0xe1: E.append("ST(0) = fabs(ST(0));")
        elif modrm == 0xe4: E.append("fcompare(c, ST(0), 0.0);")
        elif modrm == 0xe5: E.append("fxam(c);")
        elif modrm in CONSTS: E.append(f"fpush(c, {CONSTS[modrm]});")
        elif modrm == 0xf0: E.append("ST(0) = funary(FNEAR(exp2(ST(0)) - 1.0), ST(0));")
        elif modrm == 0xf1: E.append("{ double r = FNEAR(ST(1) * log2(ST(0))); ST(1) = r != r ? x87_nan2(ST(0), ST(1)) : r; } fpop(c);")
        elif modrm == 0xf2: E.append("ST(0) = funary(FNEAR(tan(ST(0))), ST(0)); fpush(c, 1.0); c->cc &= ~FC2;")
        elif modrm == 0xf3: E.append("{ double r = FNEAR(atan2(ST(1), ST(0))); ST(1) = r != r ? x87_nan2(ST(0), ST(1)) : r; } fpop(c);")
        elif modrm == 0xf8: E.append("fprem(c);")
        elif modrm == 0xf5: E.append("fprem1(c);")
        elif modrm == 0xfa: E.append("ST(0) = fpr(c, funary(sqrt(ST(0)), ST(0)));")
        elif modrm == 0xfc: E.append("ST(0) = funary(nearbyint(ST(0)), ST(0));")
        elif modrm == 0xfd: E.append("{ double r = ldexp(ST(0), (int)fmax(fmin(trunc(ST(1)), 100000.0), -100000.0)); ST(0) = (r != r || isnan(ST(1))) ? x87_nan2(ST(0), ST(1)) : r; }")
        elif modrm == 0xfe: E.append("ST(0) = funary(FNEAR(sin(ST(0))), ST(0)); c->cc &= ~FC2;")
        elif modrm == 0xff: E.append("ST(0) = funary(FNEAR(cos(ST(0))), ST(0)); c->cc &= ~FC2;")
        else: bad()
    elif op == 0xdb:
        if modrm == 0xe2: pass                       # fnclex: exception flags are not modelled
        elif modrm == 0xe3: E.append("fninit(c);")
        elif reg in (5, 6): E.append(f"fcomi(c, ST(0), {si});")             # fucomi / fcomi
        else: bad()
    elif op == 0xdd:
        if reg == 0: E.append(f"c->tagempty |= 1u << ((c->top + {rm}) & 7);")    # ffree
        elif reg == 2: E.append(f"{si} = ST(0);")
        elif reg == 3: E.append(f"{si} = ST(0); fpop(c);")
        else: bad()
    elif op == 0xdf:
        if modrm == 0xe0: E.append("set16(c, EAX, fstsw(c));")
        elif reg in (5, 6): E.append(f"fcomi(c, ST(0), {si}); fpop(c);")    # fucomip / fcomip
        else: bad()
    else:
        bad()
    return "{ " + " ".join(E) + " }"
