/* Guest x86-32 CPU state and helpers used by recompiled code. */
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <fenv.h>

enum { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };

/* Lazy flag operations: flags are computed on demand from the last op. */
enum {
    FOP_EXPLICIT, /* eflags bits stored directly in fexp */
    FOP_ADD, FOP_ADC, FOP_SUB, FOP_SBB, FOP_LOGIC, FOP_INC, FOP_DEC,
};

#define F_CF 0x001u
#define F_PF 0x004u
#define F_AF 0x010u
#define F_ZF 0x040u
#define F_SF 0x080u
#define F_DF 0x400u
#define F_OF 0x800u
#define F_ARITH (F_CF | F_PF | F_AF | F_ZF | F_SF | F_OF)

typedef struct CPU {
    uint32_t r[8];
    uint32_t fop, fres, fa, fb, fsz, fcf; /* lazy flags; fcf = carry in / preserved CF */
    uint32_t fexp;                        /* explicit arithmetic flags */
    uint32_t df;                          /* direction flag: 0 or 1 */
    uint32_t fs_base;                     /* TEB address */
    uint32_t eip_fault;                   /* guest address of the instruction that aborted */
    /* x87: values kept as double (see recomp/DESIGN.md) */
    double st[8];                         /* physical registers; ST(i) = st[(top+i)&7] */
    uint32_t top;                         /* TOP field */
    uint32_t tagempty;                    /* bit p set = physical register p is empty */
    uint32_t cw;                          /* control word */
    uint32_t cc;                          /* status word condition bits C0..C3 (mask 0x4700) */
    uint32_t ret_to;                      /* return address popped by the last `ret` */
    uint32_t xmm[8][4];                   /* SSE registers (only scalar float moves/compares are lifted) */
} CPU;

/* base of the 4 GB guest address space: mapped at this fixed host address at start, so every
   guest memory access uses a constant base (no reload of a global pointer after each store) */
extern uint8_t *MEM;

void guest_abort(CPU *c, uint32_t eip, const char *why) __attribute__((noreturn));
void rt_cpuid(CPU *c);
/* call or jump to an arbitrary guest address (indirect call, callback, import thunk) */
void dispatch(CPU *c, uint32_t target);
/* a `ret` returned somewhere other than the instruction after the call */
void ret_mismatch(CPU *c, uint32_t expected) __attribute__((noreturn));
void rt_rdtsc(CPU *c);

/* ---- memory ---- */
static inline uint8_t  rd8 (uint32_t a) { return MEM[a]; }
static inline uint16_t rd16(uint32_t a) { uint16_t v; memcpy(&v, MEM + a, 2); return v; }
static inline uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, MEM + a, 4); return v; }
static inline uint64_t rd64(uint32_t a) { uint64_t v; memcpy(&v, MEM + a, 8); return v; }
static inline void wr8 (uint32_t a, uint8_t v)  { MEM[a] = v; }
static inline void wr16(uint32_t a, uint16_t v) { memcpy(MEM + a, &v, 2); }
static inline void wr32(uint32_t a, uint32_t v) { memcpy(MEM + a, &v, 4); }
static inline void wr64(uint32_t a, uint64_t v) { memcpy(MEM + a, &v, 8); }

/* ---- sub-registers ---- */
static inline uint8_t  get8 (CPU *c, int i) { return i < 4 ? (uint8_t)c->r[i] : (uint8_t)(c->r[i - 4] >> 8); }
static inline void     set8 (CPU *c, int i, uint8_t v) {
    if (i < 4) c->r[i] = (c->r[i] & 0xffffff00u) | v;
    else       c->r[i - 4] = (c->r[i - 4] & 0xffff00ffu) | ((uint32_t)v << 8);
}
static inline uint16_t get16(CPU *c, int i) { return (uint16_t)c->r[i]; }
static inline void     set16(CPU *c, int i, uint16_t v) { c->r[i] = (c->r[i] & 0xffff0000u) | v; }

/* ---- stack ---- */
static inline void push32(CPU *c, uint32_t v) { c->r[ESP] -= 4; wr32(c->r[ESP], v); }
static inline uint32_t pop32(CPU *c) { uint32_t v = rd32(c->r[ESP]); c->r[ESP] += 4; return v; }
static inline void push16(CPU *c, uint16_t v) { c->r[ESP] -= 2; wr16(c->r[ESP], v); }
static inline uint16_t pop16(CPU *c) { uint16_t v = rd16(c->r[ESP]); c->r[ESP] += 2; return v; }

/* ---- flags ---- */
static inline uint32_t szmask(uint32_t sz) { return sz == 32 ? 0xffffffffu : (1u << sz) - 1; }
static inline uint32_t szsign(uint32_t sz) { return 1u << (sz - 1); }

static inline void setf(CPU *c, uint32_t op, uint32_t sz, uint32_t res, uint32_t a, uint32_t b) {
    c->fop = op; c->fsz = sz; c->fres = res & szmask(sz); c->fa = a & szmask(sz); c->fb = b & szmask(sz);
}

static inline int flag_cf(CPU *c) {
    switch (c->fop) {
    case FOP_ADD:   return c->fres < c->fa;
    case FOP_ADC:   return c->fcf ? c->fres <= c->fa : c->fres < c->fa;
    case FOP_SUB:   return c->fa < c->fb;
    case FOP_SBB:   return c->fcf ? c->fa <= c->fb : c->fa < c->fb;
    case FOP_LOGIC: return 0;
    case FOP_INC: case FOP_DEC: return c->fcf;
    default:        return (c->fexp & F_CF) != 0;
    }
}
static inline int flag_zf(CPU *c) { return c->fop == FOP_EXPLICIT ? (c->fexp & F_ZF) != 0 : c->fres == 0; }
static inline int flag_sf(CPU *c) { return c->fop == FOP_EXPLICIT ? (c->fexp & F_SF) != 0 : (c->fres & szsign(c->fsz)) != 0; }
static inline int flag_pf(CPU *c) {
    if (c->fop == FOP_EXPLICIT) return (c->fexp & F_PF) != 0;
    return !__builtin_parity(c->fres & 0xff);
}
static inline int flag_of(CPU *c) {
    uint32_t s = c->fop == FOP_EXPLICIT ? 0 : szsign(c->fsz);
    switch (c->fop) {
    case FOP_ADD: case FOP_ADC: return (((c->fa ^ c->fres) & (c->fb ^ c->fres)) & s) != 0;
    case FOP_SUB: case FOP_SBB: return (((c->fa ^ c->fb) & (c->fa ^ c->fres)) & s) != 0;
    case FOP_LOGIC: return 0;
    case FOP_INC: return c->fres == s;
    case FOP_DEC: return c->fres == s - 1;
    default:      return (c->fexp & F_OF) != 0;
    }
}
static inline int flag_af(CPU *c) {
    switch (c->fop) {
    case FOP_ADD: case FOP_ADC: case FOP_SUB: case FOP_SBB: return ((c->fa ^ c->fb ^ c->fres) & 0x10) != 0;
    case FOP_INC: return (c->fres & 0xf) == 0;
    case FOP_DEC: return (c->fres & 0xf) == 0xf;
    case FOP_LOGIC: return 0;
    default: return (c->fexp & F_AF) != 0;
    }
}
static inline uint32_t get_flags(CPU *c) {
    return (flag_cf(c) ? F_CF : 0) | (flag_pf(c) ? F_PF : 0) | (flag_af(c) ? F_AF : 0) |
           (flag_zf(c) ? F_ZF : 0) | (flag_sf(c) ? F_SF : 0) | (flag_of(c) ? F_OF : 0);
}
static inline void set_flags_explicit(CPU *c, uint32_t f) { c->fop = FOP_EXPLICIT; c->fexp = f & F_ARITH; }
/* Build explicit flags from a result plus given CF/OF/AF (shifts, mul, ...). */
static inline void setf_szp(CPU *c, uint32_t sz, uint32_t res, int cf, int of, int af) {
    res &= szmask(sz);
    set_flags_explicit(c, (cf ? F_CF : 0) | (of ? F_OF : 0) | (af ? F_AF : 0) | (res == 0 ? F_ZF : 0) |
                          ((res & szsign(sz)) ? F_SF : 0) | (!__builtin_parity(res & 0xff) ? F_PF : 0));
}
/* eflags image for pushfd: bit 1 always set, IF set */
/* EFLAGS.ID (bit 21) is kept: the CRT's "is CPUID available" test toggles it, and without CPUID
   the game assumes no time stamp counter and its rdtsc-timed animations (gear-shift hand) stall */
extern _Thread_local uint32_t eflags_id;
static inline uint32_t get_eflags(CPU *c) { return get_flags(c) | 0x202u | (c->df ? F_DF : 0) | eflags_id; }
static inline void set_eflags(CPU *c, uint32_t f) { set_flags_explicit(c, f); c->df = (f & F_DF) != 0; eflags_id = f & 0x200000u; }

/* x86 condition codes 0..15 (o no b ae e ne be a s ns p np l ge le g) */
static inline int cond(CPU *c, int cc) {
    int r;
    switch (cc >> 1) {
    case 0: r = flag_of(c); break;
    case 1: r = flag_cf(c); break;
    case 2: r = flag_zf(c); break;
    case 3: r = flag_cf(c) || flag_zf(c); break;
    case 4: r = flag_sf(c); break;
    case 5: r = flag_pf(c); break;
    case 6: r = flag_sf(c) != flag_of(c); break;
    default: r = flag_zf(c) || (flag_sf(c) != flag_of(c)); break;
    }
    return (cc & 1) ? !r : r;
}

/* ---- x87 ---- */
/* libm assumes round-to-nearest; evaluate transcendental functions in that mode */
#define FNEAR(expr) ({ int _m = fegetround(); fesetround(FE_TONEAREST); double _v = (expr); fesetround(_m); _v; })
#define FC0 0x0100u
#define FC1 0x0200u
#define FC2 0x0400u
#define FC3 0x4000u
#define FCC (FC0 | FC1 | FC2 | FC3)
#define ST(i) c->st[(c->top + (i)) & 7]

/* x87 NaN results (Intel SDM vol.1 4.8.3.5, table 4-7): an invalid operation
   without NaN operands gives the negative "real indefinite"; otherwise the NaN
   operand (quieted) propagates, the larger significand winning between two. */
static inline uint64_t dbits(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static inline double bitsd(uint64_t u) { double d; memcpy(&d, &u, 8); return d; }
#define REAL_INDEFINITE 0xfff8000000000000ull
static inline double x87_nan1(double a) {
    return isnan(a) ? bitsd(dbits(a) | (1ull << 51)) : bitsd(REAL_INDEFINITE);
}
static inline double x87_nan2(double a, double b) {
    if (isnan(a) && isnan(b)) {
        uint64_t ma = dbits(a) & 0x000fffffffffffffull, mb = dbits(b) & 0x000fffffffffffffull;
        int qa = (ma >> 51) & 1, qb = (mb >> 51) & 1;
        if (qa != qb) return bitsd(dbits(qa ? a : b) | (1ull << 51));   /* SNaN+QNaN -> the QNaN */
        uint64_t sa = ma & ~(1ull << 51), sb = mb & ~(1ull << 51);
        double w = sa > sb ? a : sb > sa ? b : (signbit(a) ? b : a);   /* tie: the positive one */
        return bitsd(dbits(w) | (1ull << 51));
    }
    if (isnan(a)) return x87_nan1(a);
    if (isnan(b)) return x87_nan1(b);
    return bitsd(REAL_INDEFINITE);
}
static inline double fpr(CPU *c, double v);
/* arithmetic result: x87 NaN rules, then precision control */
static inline double farith(CPU *c, double r, double a, double b) {
    if (__builtin_expect(r != r, 0)) r = x87_nan2(a, b);
    return fpr(c, r);
}
static inline double funary(double r, double a) {
    return __builtin_expect(r != r, 0) ? x87_nan1(a) : r;
}

static inline void fpush(CPU *c, double v) {
    c->top = (c->top - 1) & 7; c->st[c->top] = v; c->tagempty &= ~(1u << c->top);
}
static inline void fpop(CPU *c) { c->tagempty |= 1u << c->top; c->top = (c->top + 1) & 7; }
/* precision control: PC=00 rounds results to single precision */
static inline double fpr(CPU *c, double v) { return ((c->cw & 0x300u) == 0 && v == v) ? (double)(float)v : v; }  /* NaNs pass unrounded */
/* host rounding mode mirrors x87 RC so arithmetic, casts and rint() round like the FPU */
static inline void fsync_round(CPU *c) {
    static const int m[4] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
    fesetround(m[(c->cw >> 10) & 3]);
}
static inline void fldcw(CPU *c, uint16_t v) { c->cw = v; fsync_round(c); }
static inline void fcompare(CPU *c, double a, double b) {
    uint32_t r = a > b ? 0 : a < b ? FC0 : a == b ? FC3 : (FC0 | FC2 | FC3);
    c->cc = (c->cc & ~FCC) | r;
}
/* fcomi/fucomi/comiss: ZF PF CF from an ordered/unordered compare; OF SF AF cleared */
static inline void fcomi(CPU *c, double a, double b) {
    set_flags_explicit(c, a > b ? 0 : a < b ? F_CF : a == b ? F_ZF : (F_ZF | F_PF | F_CF));
}
static inline double xmm_d(CPU *c, int r) { double d; memcpy(&d, &c->xmm[r][0], 8); return d; }
static inline float xmm_f(CPU *c, int r) { float f; memcpy(&f, &c->xmm[r][0], 4); return f; }
static inline uint16_t fstsw(CPU *c) { return (uint16_t)((c->cc & FCC) | ((c->top & 7) << 11)); }

/* float -> integer with x87 "integer indefinite" on overflow/NaN; rounds by RC via host mode */
/* fisttp (SSE3): truncate regardless of RC */
static inline int16_t fistt16(double v) { double r = trunc(v); return (r >= -32768.0 && r <= 32767.0) ? (int16_t)r : (int16_t)0x8000; }
static inline int32_t fistt32(double v) { double r = trunc(v); return (r >= -2147483648.0 && r <= 2147483647.0) ? (int32_t)r : (int32_t)0x80000000; }
static inline int64_t fistt64(double v) { double r = trunc(v); return (r >= -9223372036854775808.0 && r < 9223372036854775808.0) ? (int64_t)r : (int64_t)0x8000000000000000ull; }
static inline int16_t fist16(double v) {
    double r = nearbyint(v);
    return (r >= -32768.0 && r <= 32767.0) ? (int16_t)r : (int16_t)0x8000;
}
static inline int32_t fist32(double v) {
    double r = nearbyint(v);
    return (r >= -2147483648.0 && r <= 2147483647.0) ? (int32_t)r : (int32_t)0x80000000u;
}
static inline int64_t fist64(double v) {
    double r = nearbyint(v);
    return (r >= -9223372036854775808.0 && r < 9223372036854775808.0) ? (int64_t)r : INT64_MIN;
}
/* fild m64 / fistp m64 must copy 64-bit integers exactly (the CRT's memcpy moves 8 bytes at a
   time through the x87, whose 64-bit significand holds any int64). A double holds 53 bits, so a
   value it cannot represent goes into a small per-thread table and the register gets a NaN
   "box" naming the entry; fistp/fisttp m64 write the exact value back, other stores convert. */
#define X87_BOX 0x7ffcafe000000000ull
extern _Thread_local int64_t x87_box[64];
extern _Thread_local uint32_t x87_box_n;
static inline int x87_boxed(double v) { return (dbits(v) & ~63ull) == X87_BOX; }
static inline int64_t x87_unbox(double v) { return x87_box[dbits(v) & 63]; }
static inline double fild64(int64_t v) {
    double d = (double)v;
    if (d < 9223372036854775808.0 && (int64_t)d == v) return d;
    uint32_t i = x87_box_n++ & 63; x87_box[i] = v;
    return bitsd(X87_BOX | i);
}
static inline double unbox(double v) { return __builtin_expect(v != v, 0) && x87_boxed(v) ? (double)x87_unbox(v) : v; }
static inline int64_t fist64x(double v) { return __builtin_expect(v != v, 0) && x87_boxed(v) ? x87_unbox(v) : fist64(v); }
static inline int64_t fistt64x(double v) { return __builtin_expect(v != v, 0) && x87_boxed(v) ? x87_unbox(v) : fistt64(v); }
static inline double rdf32(uint32_t a) { float f; memcpy(&f, MEM + a, 4); return f; }
static inline double rdf64(uint32_t a) { double d; memcpy(&d, MEM + a, 8); return d; }
static inline void wrf32(uint32_t a, double v) { float f = (float)unbox(v); memcpy(MEM + a, &f, 4); }
static inline void wrf64(uint32_t a, double v) { v = unbox(v); memcpy(MEM + a, &v, 8); }

/* 80-bit extended <-> double */
static inline double rdf80(uint32_t a) {
    uint64_t m; uint16_t se;
    memcpy(&m, MEM + a, 8); memcpy(&se, MEM + a + 8, 2);
    int neg = se >> 15, e = se & 0x7fff; double v;
    if (e == 0x7fff) {
        if (m << 1) return bitsd(((uint64_t)neg << 63) | (0x7ffull << 52) | ((m & 0x7fffffffffffffffull) >> 11));
        v = INFINITY;
    }
    else if (e == 0) v = ldexp((double)m, -16382 - 63);
    else v = ldexp((double)m, e - 16383 - 63);
    return neg ? -v : v;
}
static inline void wrf80(uint32_t a, double v) {
    uint64_t m = 0; uint16_t se = signbit(v) ? 0x8000 : 0;
    if (isnan(v)) { m = 0x8000000000000000ull | ((dbits(v) & 0x000fffffffffffffull) << 11); se |= 0x7fff; }
    else if (isinf(v)) { m = 0x8000000000000000ull; se |= 0x7fff; }
    else if (v != 0) { int e; double f = frexp(fabs(v), &e); m = (uint64_t)ldexp(f, 64); se |= (uint16_t)(e - 1 + 16383); }
    memcpy(MEM + a, &m, 8); memcpy(MEM + a + 8, &se, 2);
}
/* full tag word (2 bits per physical register) */
static inline uint16_t ftagword(CPU *c) {
    uint16_t t = 0;
    for (int p = 0; p < 8; p++) {
        uint32_t k;
        if (c->tagempty & (1u << p)) k = 3;
        else if (c->st[p] == 0) k = 1;
        else if (!isfinite(c->st[p]) || fpclassify(c->st[p]) == FP_SUBNORMAL) k = 2;
        else k = 0;
        t |= (uint16_t)(k << (2 * p));
    }
    return t;
}
static inline void fsettag(CPU *c, uint16_t t) {
    c->tagempty = 0;
    for (int p = 0; p < 8; p++) if (((t >> (2 * p)) & 3) == 3) c->tagempty |= 1u << p;
}
static inline void fninit(CPU *c) { fldcw(c, 0x37f); c->cc = 0; c->top = 0; c->tagempty = 0xff; }
static inline void fnstenv(CPU *c, uint32_t a) {
    wr32(a, 0xffff0000u | c->cw); wr32(a + 4, 0xffff0000u | fstsw(c)); wr32(a + 8, 0xffff0000u | ftagword(c));
    wr32(a + 12, 0); wr32(a + 16, 0); wr32(a + 20, 0); wr32(a + 24, 0xffff0000u);
}
static inline void fldenv(CPU *c, uint32_t a) {
    fldcw(c, rd16(a)); uint16_t sw = rd16(a + 4); c->cc = sw & FCC; c->top = (sw >> 11) & 7; fsettag(c, rd16(a + 8));
}
static inline void fnsave(CPU *c, uint32_t a) {
    fnstenv(c, a);
    for (int i = 0; i < 8; i++) wrf80(a + 28 + 10 * i, ST(i));
    fninit(c);
}
static inline void frstor(CPU *c, uint32_t a) {
    fldenv(c, a);
    for (int i = 0; i < 8; i++) ST(i) = rdf80(a + 28 + 10 * i);
}
static inline void fxam(CPU *c) {
    double v = ST(0); uint32_t r;
    if (c->tagempty & (1u << c->top)) r = FC3 | FC0;
    else if (isnan(v)) r = FC0;
    else if (isinf(v)) r = FC2 | FC0;
    else if (v == 0) r = FC3;
    else if (fpclassify(v) == FP_SUBNORMAL) r = FC3 | FC2;
    else r = FC2;
    if (signbit(v)) r |= FC1;
    c->cc = (c->cc & ~FCC) | r;
}
static inline void fprem(CPU *c) {
    if (isnan(ST(0)) || isnan(ST(1)) || isinf(ST(0)) || ST(1) == 0) {
        ST(0) = x87_nan2(ST(0), ST(1)); c->cc &= ~FC2; return;
    }
    /* complete remainder (fmod is exact); the x87 loop `fprem; fnstsw; sahf; jp`
       reaches the same value. C1,C3,C0 = quotient bits 0,1,2, computed exactly
       from fmod(a, 8b) so they stay right even for huge quotients. */
    double a = ST(0), b = ST(1);
    double r = fmod(a, b);
    double r8 = fmod(a, 8.0 * b);
    uint32_t q = (uint32_t)round(fabs((r8 - r) / b)) & 7; /* round(): independent of RC */
    uint32_t cc = 0;
    if (q & 1) cc |= FC1;
    if (q & 2) cc |= FC3;
    if (q & 4) cc |= FC0;
    c->cc = (c->cc & ~FCC) | cc;
    ST(0) = r;
}
static inline void fprem1(CPU *c) {
    if (isnan(ST(0)) || isnan(ST(1)) || isinf(ST(0)) || ST(1) == 0) {
        ST(0) = x87_nan2(ST(0), ST(1)); c->cc &= ~FC2; return;
    }
    /* IEEE remainder (quotient rounded to nearest even); remainder() is exact */
    double a = ST(0), b = ST(1);
    int q; double r = remquo(a, b, &q);
    uint32_t qb = (uint32_t)(q < 0 ? -q : q) & 7, cc = 0;
    if (qb & 1) cc |= FC1;
    if (qb & 2) cc |= FC3;
    if (qb & 4) cc |= FC0;
    c->cc = (c->cc & ~FCC) | cc;
    ST(0) = r;
}
