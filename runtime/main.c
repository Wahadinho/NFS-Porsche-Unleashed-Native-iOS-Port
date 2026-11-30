static char ios_last_path[1024];
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#include <SDL3/SDL_main.h>
#include <dirent.h>
#endif
/* Loader, thunks, dispatch, threads/TEB, guest heap, handles. */
#include "rt.h"
#include "functable.h"
#include <pthread.h>
#include <stdarg.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <libgen.h>
#include <mach-o/dyld.h>

uint8_t *MEM;
const GuestFunc *GUEST_FUNCS;
unsigned GUEST_FUNCS_COUNT;
/* the OpenGL THRASH driver shares 0x10000000 with nfs5.dll: only linked with -DNFS_WITH_GL_DRIVER */
#ifdef NFS_WITH_GL_DRIVER
extern const GuestFunc GUEST_FUNCS_gl[];
extern const unsigned GUEST_FUNCS_gl_COUNT;
#else
static const GuestFunc GUEST_FUNCS_gl[1];
static const unsigned GUEST_FUNCS_gl_COUNT = 0;
#endif
extern const GuestFunc GUEST_FUNCS_glide[];
extern const unsigned GUEST_FUNCS_glide_COUNT;
extern const GuestFunc GUEST_FUNCS_nfs5dll[];
extern const unsigned GUEST_FUNCS_nfs5dll_COUNT;
int rt_trace;
char GAME_DIR[1024], SAVE_DIR[1024];
char USER_DIR[1024];   /* writable data (saves) outside an app bundle; empty = in the game folder */

#include <SDL3/SDL.h>
_Thread_local int64_t x87_box[64];      /* exact fild/fistp m64 values (cpu.h) */
_Thread_local uint32_t x87_box_n;
_Thread_local uint32_t eflags_id;   /* EFLAGS.ID (cpu.h) */
void fatal(const char *fmt, ...) {
    char msg[1024];
    va_list ap; va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    fprintf(stderr, "FATAL: %s\n", msg);
    fflush(stderr);
    /* visible to the player too, with where the log is */
    char box[1400];
    snprintf(box, sizeof box, "%s\n\nLog: ~/Library/Logs/nfspu.log", msg);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Need for Speed: Porsche (native) stopped", box, NULL);
    _exit(1);
}

/* ---------------- thunks ---------------- */
static Import thunks[THUNK_MAX];
static unsigned nthunks;
static pthread_mutex_t thunk_lock = PTHREAD_MUTEX_INITIALIZER;
#define MAX_TABLE 1024
static Import impls[MAX_TABLE];
static int nimpls;

void register_imports(const Import *t, int n) {
    for (int i = 0; i < n; i++) {
        if (nimpls == MAX_TABLE) fatal("too many imports");
        impls[nimpls++] = t[i];
    }
}

uint32_t thunk_new(const char *dll, const char *name, HostFn fn, int nargs, bool cdecl_) {
    pthread_mutex_lock(&thunk_lock);
    if (nthunks == THUNK_MAX) fatal("out of thunks");
    unsigned i = nthunks++;
    thunks[i] = (Import){dll, name, fn, nargs, cdecl_};
    pthread_mutex_unlock(&thunk_lock);
    return THUNK_BASE + 16 * i;
}

/* "KERNEL32.dll" and "kernel32" name the same DLL */
static bool same_dll(const char *a, const char *b) {
    size_t la = strcspn(a, "."), lb = strcspn(b, ".");
    return la == lb && !strncasecmp(a, b, la);
}
static const Import *find_impl(const char *dll, const char *name) {
    for (int i = 0; i < nimpls; i++)
        if (!strcmp(impls[i].name, name) && (!dll || same_dll(impls[i].dll, dll)))
            return &impls[i];
    return NULL;
}

uint32_t thunk_for(const char *dll, const char *name) {
    const Import *im = find_impl(dll, name);
    return im ? thunk_new(im->dll, im->name, im->fn, im->nargs, im->cdecl_) : 0;
}

static void call_thunk(CPU *c, uint32_t target) {
    uint32_t i = (target - THUNK_BASE) / 16;
    if ((target & 15) || i >= nthunks) fatal("bad thunk address %#x", target);
    const Import *im = &thunks[i];
    uint32_t esp = c->r[ESP];
    uint32_t ret = rd32(esp);
    if (!im->fn) fatal("unimplemented import %s!%s (called from %#x)", im->dll, im->name, ret);
    TRACE("[%x] -> %s(%x %x %x %x) from %#x", c->fs_base ? rd32(c->fs_base + 0x24) : 0, im->name, rd32(esp + 4), rd32(esp + 8), rd32(esp + 12), rd32(esp + 16), ret);
    uint32_t v = im->fn(c, (const uint32_t *)(MEM + esp + 4));
    c->r[EAX] = v;
    c->ret_to = ret;
    c->r[ESP] = esp + 4 + (im->cdecl_ ? 0 : 4 * im->nargs);
}

/* ---------------- COM ---------------- */
static void *com_ptrs[65536];
static uint32_t ncom = 1;
uint32_t com_vtbl(const char *iface, const ComM *m, int n) {
    uint32_t v = host_alloc(4 * n);
    for (int i = 0; i < n; i++) {
        char *nm = malloc(strlen(iface) + strlen(m[i].name) + 3);
        sprintf(nm, "%s::%s", iface, m[i].name);
        wr32(v + 4 * i, thunk_new(iface, nm, m[i].fn, m[i].nargs, false));
    }
    return v;
}
uint32_t com_new(uint32_t vtbl, void *host) {
    pthread_mutex_lock(&thunk_lock);
    if (ncom == 65536) fatal("too many COM objects");
    uint32_t id = ncom++;
    com_ptrs[id] = host;
    pthread_mutex_unlock(&thunk_lock);
    uint32_t o = gheap_alloc(16, true);
    wr32(o, vtbl); wr32(o + 4, id);
    return o;
}
void *com_host(uint32_t obj) {
    uint32_t id = rd32(obj + 4);
    if (!id || id >= ncom) fatal("bad COM object %#x", obj);
    return com_ptrs[id];
}

/* ---------------- guest calls ---------------- */
/* debug: NFS_TRACE_EXPORT=<addr> logs calls (args, result) of one guest function reached indirectly */
static uint32_t trace_export;
/* indirect calls repeat the same few targets: a small per-thread cache in front of the binary search */
typedef struct DispCache { uint32_t addr; void (*fn)(CPU *); } DispCache;
static _Thread_local DispCache disp_cache[1024];
void dispatch(CPU *c, uint32_t t) {
    if (t >= THUNK_BASE && t < THUNK_BASE + 16 * THUNK_MAX) { call_thunk(c, t); return; }
    DispCache *dc = &disp_cache[(t ^ (t >> 10)) & 1023];
    void (*f)(CPU *);
    if (dc->addr == t && dc->fn) f = dc->fn;
    else { f = guest_func_lookup(t); if (f) { dc->addr = t; dc->fn = f; } }
    if (!f) fatal("call/jump to unknown guest address %#x (return address %#x)", t, rd32(c->r[ESP]));
    if (trace_export && t == trace_export) {
        uint32_t e = c->r[ESP];
        uint32_t a0 = rd32(e + 4), a1 = rd32(e + 8), a2 = rd32(e + 12);
        /* debug: NFS_ARG0_REWRITE="from=to" changes the first argument before the call */
        const char *rw = getenv("NFS_ARG0_REWRITE");
        if (rw && strtoul(rw, NULL, 0) == a0) { a0 = strtoul(strchr(rw, '=') + 1, NULL, 0); wr32(e + 4, a0); }
        f(c);
        /* debug: NFS_RET_OVERRIDE=<arg0>=<value> replaces the result for that first argument */
        for (const char *ov = getenv("NFS_RET_OVERRIDE"); ov && *ov; ov = strchr(ov, ',') ? strchr(ov, ',') + 1 : "") {
            if (strtoul(ov, NULL, 0) == a0) c->r[EAX] = strtoul(strchr(ov, '=') + 1, NULL, 0);
        }
        /* debug: NFS_PATCH_RET="off=val,..." writes dwords into the returned struct */
        for (const char *pp = getenv("NFS_PATCH_RET"); pp && *pp && c->r[EAX] > 0x10000; pp = strchr(pp, ',') ? strchr(pp, ',') + 1 : "")
            wr32(c->r[EAX] + strtoul(pp, NULL, 0), strtoul(strchr(pp, '=') + 1, NULL, 0));
        LOG("call %#x(%#x, %#x, %#x) -> %#x", t, a0, a1, a2, c->r[EAX]);
        if (getenv("NFS_DUMP_RET") && c->r[EAX] > 0x10000) {   /* debug: dump the returned struct */
            char line[200]; uint32_t p = c->r[EAX];
            for (int o = 0; o < 0xd0; o += 16) {
                int n = snprintf(line, sizeof line, "  +%02x:", o);
                for (int k = 0; k < 16; k += 4) n += snprintf(line + n, sizeof line - n, " %08x", rd32(p + o + k));
                LOG("%s", line);
            }
        }
        return;
    }
    f(c);
}

uint32_t call_guest(CPU *c, uint32_t addr, int nargs, const uint32_t *args) {
    uint32_t esp = c->r[ESP];
    for (int i = nargs - 1; i >= 0; i--) push32(c, args[i]);
    push32(c, CALLBACK_RA);
    dispatch(c, addr);
    if (c->ret_to != CALLBACK_RA) fatal("callback %#x returned to %#x", addr, c->ret_to);
    c->r[ESP] = esp;
    return c->r[EAX];
}

void guest_abort(CPU *c, uint32_t eip, const char *why) {
    fatal("guest abort at %#x: %s", eip, why);
}
void ret_mismatch(CPU *c, uint32_t expected) {
    fatal("ret to %#x, expected %#x (non-standard control flow: SEH/longjmp?)", c->ret_to, expected);
}

/* A Pentium Pro class CPU: FPU, TSC, CX8, CMOV; no MMX/SSE/3DNow (not lifted). */
void rt_cpuid(CPU *c) {
    uint32_t leaf = c->r[EAX];
    uint32_t a = 0, b = 0, cc = 0, d = 0;
    if (leaf == 0) { a = 1; b = 0x756e6547; d = 0x49656e69; cc = 0x6c65746e; }   /* GenuineIntel */
    else if (leaf == 1) { a = 0x633; d = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15); }
    c->r[EAX] = a; c->r[EBX] = b; c->r[ECX] = cc; c->r[EDX] = d;
}
/* A 2 GHz time stamp counter: the game derives its detail level from the measured CPU speed, and
   the community patch caps that measurement at 2000 MHz (nfs5.ini CpuLimit=2000) because faster
   values overflow its calculations. */
void rt_rdtsc(CPU *c) {
    uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 2;
    c->r[EAX] = (uint32_t)t; c->r[EDX] = (uint32_t)(t >> 32);
}

/* ---------------- runtime-owned guest memory ---------------- */
static uint32_t hostdata_top = HOSTDATA;
static pthread_mutex_t hd_lock = PTHREAD_MUTEX_INITIALIZER;
uint32_t host_alloc(uint32_t size) {
    pthread_mutex_lock(&hd_lock);
    uint32_t p = hostdata_top;
    hostdata_top = (hostdata_top + size + 15) & ~15u;
    if (hostdata_top > TEB_BASE) fatal("host data area full");
    pthread_mutex_unlock(&hd_lock);
    return p;
}
uint32_t host_strdup(const char *s) {
    uint32_t p = host_alloc(strlen(s) + 1);
    strcpy((char *)MEM + p, s);
    return p;
}

/* ---------------- guest heap: size-class free lists + bump ---------------- */
#define HDR 16u
#define NCLASS 4096u        /* exact classes of 16 bytes up to 64 KB */
static uint32_t heap_top = HEAP_LO;
static uint32_t freelist[NCLASS];
static uint32_t bigfree;     /* singly linked list of freed blocks > 64 KB */
static pthread_mutex_t heap_lock = PTHREAD_MUTEX_INITIALIZER;
#define HMAGIC 0x48ea9001u

uint32_t gheap_alloc(uint32_t size, bool zero) {
    uint32_t need = (size + 15) & ~15u;
    if (need == 0) need = 16;
    uint32_t p = 0;
    pthread_mutex_lock(&heap_lock);
    if (need / 16 < NCLASS) {
        uint32_t k = need / 16;
        if (freelist[k]) { p = freelist[k]; freelist[k] = rd32(p); }
    } else {
        uint32_t *prev = &bigfree;
        for (uint32_t b = bigfree; b; prev = (uint32_t *)(MEM + b), b = rd32(b))
            if (rd32(b - HDR) >= need && rd32(b - HDR) <= need + need / 4) { *prev = rd32(b); p = b; break; }
    }
    if (!p) {
        p = heap_top + HDR;
        heap_top = p + need;
        if (heap_top > HEAP_HI) {
            /* report what is live, by requested size, to find the leak */
            uint32_t sizes[64] = {0}, counts[64] = {0}, freeb = 0;
            for (uint32_t q = HEAP_LO + HDR; q < p; q += rd32(q - HDR) + HDR) {
                if (rd32(q - HDR + 4) != HMAGIC) { freeb += rd32(q - HDR); continue; }
                uint32_t sz = rd32(q - HDR + 8);
                for (int i = 0; i < 64; i++)
                    if (!counts[i] || sizes[i] == sz) { sizes[i] = sz; counts[i]++; break; }
            }
            LOG("heap: free blocks total %u bytes; live allocations (size x count):", freeb);
            for (int i = 0; i < 64 && counts[i]; i++)
                if ((uint64_t)sizes[i] * counts[i] > 1000000) LOG("  %#x x %u", sizes[i], counts[i]);
            fatal("guest heap exhausted");
        }
        wr32(p - HDR, need);
    }
    wr32(p - HDR + 4, HMAGIC);
    wr32(p - HDR + 8, size);
    pthread_mutex_unlock(&heap_lock);
    if (zero) memset(MEM + p, 0, rd32(p - HDR));
    return p;
}
void gheap_free(uint32_t p) {
    if (!p) return;
    pthread_mutex_lock(&heap_lock);
    if (rd32(p - HDR + 4) != HMAGIC) fatal("free of a non-heap pointer %#x", p);
    wr32(p - HDR + 4, 0);
    uint32_t cap = rd32(p - HDR);
    if (cap / 16 < NCLASS) { wr32(p, freelist[cap / 16]); freelist[cap / 16] = p; }
    else { wr32(p, bigfree); bigfree = p; }
    pthread_mutex_unlock(&heap_lock);
}
uint32_t gheap_size(uint32_t p) { return rd32(p - HDR + 8); }
uint32_t gheap_realloc(uint32_t p, uint32_t size, bool zero) {
    if (!p) return gheap_alloc(size, zero);
    if (rd32(p - HDR + 4) != HMAGIC) fatal("realloc of a non-heap pointer %#x", p);
    uint32_t old = gheap_size(p);
    if (size <= rd32(p - HDR)) {
        if (zero && size > old) memset(MEM + p + old, 0, size - old);
        wr32(p - HDR + 8, size);
        return p;
    }
    uint32_t q = gheap_alloc(size, zero);
    memcpy(MEM + q, MEM + p, old < size ? old : size);
    gheap_free(p);
    return q;
}

/* ---------------- VirtualAlloc: 64 KB granular regions ---------------- */
typedef struct VRegion { uint32_t addr, size; bool used; } VRegion;
static VRegion vregs[8192];
static int nvregs;
static uint32_t vtop = VALLOC_LO;
static pthread_mutex_t v_lock = PTHREAD_MUTEX_INITIALIZER;

uint32_t gvalloc(uint32_t addr, uint32_t size) {
    pthread_mutex_lock(&v_lock);
    uint32_t r = 0;
    if (addr) {    /* commit inside an existing reservation, or a fixed address in free space */
        for (int i = 0; i < nvregs; i++)
            if (vregs[i].used && addr >= vregs[i].addr && addr + size <= vregs[i].addr + vregs[i].size) { r = addr; goto out; }
        if (addr >= vtop || addr < VALLOC_LO) { r = 0; goto out; }
    }
    size = (size + 0xffff) & ~0xffffu;
    for (int i = 0; i < nvregs; i++)
        if (!vregs[i].used && vregs[i].size == size) {
            vregs[i].used = true; r = vregs[i].addr;
            memset(MEM + r, 0, size);
            goto out;
        }
    if (vtop + size > VALLOC_HI || nvregs == 8192) fatal("VirtualAlloc space exhausted");
    r = vtop; vtop += size;
    vregs[nvregs++] = (VRegion){r, size, true};
out:
    pthread_mutex_unlock(&v_lock);
    return r;
}
void gvfree(uint32_t addr) {
    pthread_mutex_lock(&v_lock);
    for (int i = 0; i < nvregs; i++)
        if (vregs[i].used && vregs[i].addr == addr) vregs[i].used = false;
    pthread_mutex_unlock(&v_lock);
}

/* ---------------- handles ---------------- */
#define NHANDLES 4096
static Handle handles[NHANDLES];
static pthread_mutex_t h_lock = PTHREAD_MUTEX_INITIALIZER;
uint32_t handle_new(int kind, void *p) {
    pthread_mutex_lock(&h_lock);
    for (int i = 1; i < NHANDLES; i++)
        if (handles[i].kind == H_FREE) {
            handles[i] = (Handle){kind, p};
            pthread_mutex_unlock(&h_lock);
            return 0x1000 + 4 * i;
        }
    fatal("out of handles");
}
Handle *handle_get(uint32_t h) {
    uint32_t i = (h - 0x1000) / 4;
    if (h < 0x1000 || (h & 3) || i >= NHANDLES || handles[i].kind == H_FREE) return NULL;
    return &handles[i];
}
void handle_free(uint32_t h) {
    Handle *x = handle_get(h);
    if (x) x->kind = H_FREE;
}

/* ---------------- paths ---------------- */
#if TARGET_OS_IPHONE
static void ios_resolve_icase(char *path) {
    struct stat st; if (!stat(path, &st)) return;
    size_t base_len = strlen(GAME_DIR);
    if (strncmp(path, GAME_DIR, base_len) || path[base_len] != '/') return;
    char cur[1024], rest[1024];
    snprintf(cur, sizeof cur, "%s", GAME_DIR);
    snprintf(rest, sizeof rest, "%s", path + base_len + 1);
    char *save = NULL, *tok = strtok_r(rest, "/", &save);
    while (tok) {
        char cand[1024]; snprintf(cand, sizeof cand, "%s/%s", cur, tok);
        if (!stat(cand, &st)) { snprintf(cur, sizeof cur, "%s", cand); }
        else {
            DIR *d = opendir(cur); bool hit = false;
            if (d) {
                struct dirent *e;
                while ((e = readdir(d))) {
                    if (!strcasecmp(e->d_name, tok)) {
                        snprintf(cur, sizeof cur, "%s/%s", cur, e->d_name);
                        hit = true; break;
                    }
                }
                closedir(d);
            }
            if (!hit) snprintf(cur, sizeof cur, "%s/%s", cur, tok);
        }
        tok = strtok_r(NULL, "/", &save);
    }
    snprintf(path, 2048, "%s", cur);
}
#endif
#if TARGET_OS_IPHONE
static void ios_lower_path(char *path) {
    size_t bl = strlen(GAME_DIR);
    if (!strncmp(path, GAME_DIR, bl)) {
        for (char *p = path + bl; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;
        return;
    }
    size_t ul = strlen(USER_DIR);
    if (ul && !strncmp(path, USER_DIR, ul)) {
        for (char *p = path + ul; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;
    }
}
#endif
const char *host_path(const char *g, char *out, size_t n) {
    char tmp[1024];
    size_t j = 0;
    if (((g[0] | 32) >= 'a' && (g[0] | 32) <= 'z') && g[1] == ':') g += 2;
    while (*g == '\\' || *g == '/') g++;
    if (g[0] == '.' && (g[1] == '\\' || g[1] == '/')) g += 2;
    if (!strncasecmp(g, "NFS5", 4) && (g[4] == '\\' || g[4] == '/' || !g[4])) g += 4 + !!g[4];
    for (; *g && j < sizeof tmp - 1; g++) tmp[j++] = *g == '\\' ? '/' : *g;
    tmp[j] = 0;
    if (USER_DIR[0] && !strncasecmp(tmp, "SaveData", 8) && (tmp[8] == '/' || !tmp[8]))
        snprintf(out, n, "%s/SaveData%s", USER_DIR, tmp + 8);
    else {
#if TARGET_OS_IPHONE
        bool to_user = false;
        if (USER_DIR[0] && (!strcasecmp(tmp, "fe_out.txt") || !strcasecmp(tmp, "nfspu_registry.reg") ||
                           !strcasecmp(tmp, "nfs5.ini") || !strcasecmp(tmp, "porsche.ini"))) {
            char up[2048]; snprintf(up, sizeof up, "%s/%s", USER_DIR, tmp);
            ios_lower_path(up);
            struct stat st_u;
            if (!stat(up, &st_u) || !strcasecmp(tmp, "fe_out.txt") || !strcasecmp(tmp, "nfspu_registry.reg"))
                to_user = true;
        }
        if (to_user) snprintf(out, n, "%s/%s", USER_DIR, tmp);
        else snprintf(out, n, "%s/%s", GAME_DIR, tmp);
        ios_lower_path(out);
        snprintf(ios_last_path, sizeof ios_last_path, "%s", out);
        /* trace disabled */
#else
        snprintf(out, n, "%s/%s", GAME_DIR, tmp);
#endif
    }
    return out;
}

/* ---------------- threads ---------------- */
__thread CPU *tls_cpu;
static __thread uint32_t tls_last_error;
CPU *cur_cpu(void) { return tls_cpu; }
void set_last_error(uint32_t e) { tls_last_error = e; }
uint32_t get_last_error(void) { return tls_last_error; }

static uint32_t teb_next = TEB_BASE, peb;
static pthread_mutex_t teb_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t next_tid = 0x100;

uint32_t new_teb(uint32_t stack_lo, uint32_t stack_hi, uint32_t *tid) {
    pthread_mutex_lock(&teb_lock);
    uint32_t t = teb_next; teb_next += 0x1000;
    *tid = next_tid += 4;
    pthread_mutex_unlock(&teb_lock);
    if (teb_next > 0x7fff0000u) fatal("too many threads");
    memset(MEM + t, 0, 0x1000);
    wr32(t + 0x00, 0xffffffff);   /* SEH chain end */
    wr32(t + 0x04, stack_hi);
    wr32(t + 0x08, stack_lo);
    wr32(t + 0x18, t);            /* self */
    wr32(t + 0x20, 0x42);         /* process id */
    wr32(t + 0x24, *tid);
    wr32(t + 0x2c, t + 0xe10);    /* TLS slots */
    wr32(t + 0x30, peb);
    return t;
}

/* ---------------- loader ---------------- */
/* host crashes (a fault in recompiled code or the runtime): log where, tell the player */
#include <signal.h>
static void on_crash(int sig, siginfo_t *si, void *uc) {
    char m[256];
    long off = (long)((uint8_t *)si->si_addr - MEM);
    CPU *c = tls_cpu;
    int n = snprintf(m, sizeof m, "FATAL: signal %d at host address %p (guest %#lx), thread %#x, guest esp %#x\n",
                     sig, si->si_addr, (off >= 0 && off < (1L << 32)) ? off : -1L,
                     c && c->fs_base ? rd32(c->fs_base + 0x24) : 0, c ? c->r[ESP] : 0);
    write(2, m, n);
    signal(sig, SIG_DFL);   /* let macOS write its crash report too */
}
static void install_crash_handler(void) {
    static uint8_t alt[1 << 16];
    stack_t ss = {.ss_sp = alt, .ss_size = sizeof alt};
    sigaltstack(&ss, 0);
    struct sigaction sa = {0};
    sa.sa_sigaction = on_crash; sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
    sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0); sigaction(SIGILL, &sa, 0); sigaction(SIGFPE, &sa, 0); sigaction(SIGABRT, &sa, 0);
}

/* statically imported DLLs that are real (recompiled) PE images: loaded once, DllMain run later */
static struct { char name[32]; uint32_t base; } real_dlls[8];
static int nreal;
uint32_t pe_export(uint32_t base, const char *name);
uint32_t load_pe(const char *path);
static uint32_t real_dll_export(const char *dll, const char *fn) {
    if (strcasecmp(dll, "nfs5.dll")) return 0;
    int i;
    for (i = 0; i < nreal; i++) if (!strcasecmp(real_dlls[i].name, dll)) break;
    if (i == nreal) {
        char p[1100]; snprintf(p, sizeof p, "%s/%s", GAME_DIR, dll);
        snprintf(real_dlls[nreal].name, 32, "%s", dll);
        real_dlls[nreal].base = load_pe(p);
        nreal++;
    }
    uint32_t a = pe_export(real_dlls[i].base, fn);
    if (!a) fatal("%s has no export %s", dll, fn);
    return a;
}
void attach_real_dlls(CPU *c) { for (int i = 0; i < nreal; i++) pe_attach(c, real_dlls[i].base); }
uint32_t real_dll_base(const char *dll) { for (int i = 0; i < nreal; i++) if (!strcasecmp(real_dlls[i].name, dll)) return real_dlls[i].base; return 0; }

uint32_t load_pe(const char *path) {
    char lpath[2048]; snprintf(lpath, sizeof lpath, "%s", path);
#if TARGET_OS_IPHONE
    ios_lower_path(lpath);
#endif
    FILE *f = fopen(lpath, "rb");
    if (!f) fatal("cannot open %s", path);
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(n);
    if (fread(b, 1, n, f) != (size_t)n) fatal("read %s", path);
    fclose(f);
    uint32_t pe = *(uint32_t *)(b + 0x3c);
    if (memcmp(b + pe, "PE\0\0", 4)) fatal("not a PE file: %s", path);
    uint16_t nsec = *(uint16_t *)(b + pe + 6), optsz = *(uint16_t *)(b + pe + 20);
    uint8_t *opt = b + pe + 24;
    uint32_t base = *(uint32_t *)(opt + 28), hdrs = *(uint32_t *)(opt + 60), size = *(uint32_t *)(opt + 56);
    /* the recompiled code has the preferred base baked in: the space must be free */
    for (uint32_t p = base; p < base + size; p += 4096)
        for (int k = 0; k < 4096; k += 64)
            if (*(uint64_t *)(MEM + p + k)) fatal("address range of %s is not free", path);
    memcpy(MEM + base, b, hdrs);
    uint8_t *sec = opt + optsz;
    for (int i = 0; i < nsec; i++, sec += 40) {
        uint32_t va = *(uint32_t *)(sec + 12), raw = *(uint32_t *)(sec + 16), off = *(uint32_t *)(sec + 20);
        memcpy(MEM + base + va, b + off, raw);
    }
    /* imports: every IAT slot gets a thunk (unimplemented ones abort with their name) */
    uint32_t imp = *(uint32_t *)(opt + 104);
    int total = 0, missing = 0;
    for (uint32_t d = base + imp; imp && rd32(d + 12); d += 20) {
        const char *dll = gstr(base + rd32(d + 12));
        uint32_t ilt = rd32(d) ? rd32(d) : rd32(d + 16), iat = rd32(d + 16);
        for (int k = 0; rd32(base + ilt + 4 * k); k++) {
            uint32_t e = rd32(base + ilt + 4 * k);
            char nm[64];
            if (e & 0x80000000u) snprintf(nm, sizeof nm, "#%u", e & 0xffff);
            else snprintf(nm, sizeof nm, "%s", gstr(base + e + 2));
            uint32_t t = real_dll_export(dll, nm);
            if (!t) t = thunk_for(dll, nm);
            if (!t) { t = thunk_new(strdup(dll), strdup(nm), NULL, 0, false); missing++; TRACE("missing import %s!%s", dll, nm); }
            wr32(base + iat + 4 * k, t);
            total++;
        }
    }
    LOG("loaded %s at %#x: %d imports, %d not implemented yet", path, base, total, missing);
    free(b);
    return base;
}

static uint32_t pe_opt(uint32_t base) { return base + rd32(base + 0x3c) + 24; }

uint32_t pe_export(uint32_t base, const char *name) {
    uint32_t ed = rd32(pe_opt(base) + 96);
    if (!ed) return 0;
    ed += base;
    uint32_t obase = rd32(ed + 16), nfun = rd32(ed + 20), nnames = rd32(ed + 24);
    uint32_t funcs = base + rd32(ed + 28), names = base + rd32(ed + 32), ords = base + rd32(ed + 36);
    uint32_t idx = 0xffffffffu;
    if (name[0] == '#') idx = strtoul(name + 1, NULL, 10) - obase;
    else
        for (uint32_t i = 0; i < nnames; i++)
            if (!strcmp(gstr(base + rd32(names + 4 * i)), name)) { idx = rd16(ords + 2 * i); break; }
    return idx < nfun && rd32(funcs + 4 * idx) ? base + rd32(funcs + 4 * idx) : 0;
}

void pe_attach(CPU *c, uint32_t base) {
    uint32_t ep = rd32(pe_opt(base) + 16);
    if (!ep) return;
    uint32_t args[3] = {base, 1, 0};
    if (!call_guest(c, base + ep, 3, args)) fatal("DllMain of the module at %#x failed", base);
}

#if TARGET_OS_IPHONE
static void ios_copy_dir(const char *src, const char *dst) {
    mkdir(dst, 0755); DIR *d = opendir(src); if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char sp[1024], dp[1024]; snprintf(sp, sizeof sp, "%s/%s", src, e->d_name); snprintf(dp, sizeof dp, "%s/%s", dst, e->d_name);
        struct stat st;
        if (!stat(sp, &st) && S_ISDIR(st.st_mode)) ios_copy_dir(sp, dp);
        else { FILE *i = fopen(sp, "rb"), *o = fopen(dp, "wb"); if (i && o) { char b[8192]; size_t n; while ((n = fread(b, 1, sizeof b, i)) > 0) fwrite(b, 1, n, o); } if (i) fclose(i); if (o) fclose(o); }
    }
    closedir(d);
}
#endif
#if TARGET_OS_IPHONE
static char ios_last_path[1024];
static void ios_crash_sig(int sig) {
    const char *h = getenv("HOME");
    if (h) {
        char lp[1024]; snprintf(lp, sizeof lp, "%s/Documents/NFS Porsche/crash.log", h);
        FILE *f = fopen(lp, "a");
        if (f) { fprintf(f, "CRASH sig=%d last_path=%s\n", sig, ios_last_path); fclose(f); }
    }
    _exit(128 + sig);
}
#endif
int main(int argc, char **argv) {
    rt_trace = getenv("NFS_TRACE") != NULL;
    install_crash_handler();
    if (getenv("NFS_TRACE_EXPORT")) trace_export = strtoul(getenv("NFS_TRACE_EXPORT"), NULL, 16);
    /* everything the runtime and game print also goes to ~/Library/Logs/nfspu.log */
    if (!isatty(2) || getenv("NFS_LOGFILE")) {   /* appended; each run starts with a header */
        char lp[1024]; snprintf(lp, sizeof lp, "%s/Library/Logs/nfspu.log", getenv("HOME") ?: ".");
        FILE *lf = fopen(lp, "a");
        if (lf) {
            dup2(fileno(lf), 2); dup2(fileno(lf), 1); setvbuf(stderr, NULL, _IONBF, 0);
            time_t now = time(NULL);
            fprintf(stderr, "\n===== nfspu run %s", ctime(&now));
        }
    }
    /* game directory: argument, $NFSPU_DIR, or ../Resources/game next to the binary */
    /* argv[1] (ignoring Finder's -psn_ argument), $NFSPU_DIR, or the app bundle's Resources/game link */
    const char *dir = argc > 1 && strncmp(argv[1], "-psn", 4) ? argv[1] : getenv("NFSPU_DIR");
    char exe[1024]; uint32_t sz = sizeof exe;
    if (!dir) {
        static char d[1024];
        _NSGetExecutablePath(exe, &sz);
        #if TARGET_OS_IPHONE
        signal(SIGSEGV, ios_crash_sig); signal(SIGABRT, ios_crash_sig); signal(SIGBUS, ios_crash_sig);
        const char *hm = getenv("HOME");
        if (hm) {
            char udir[1024], ext_game[1024];
            snprintf(udir, sizeof udir, "%s/Documents/NFS Porsche", hm);
            mkdir(udir, 0755);
            char tlog[1024]; snprintf(tlog, sizeof tlog, "%s/trace.log", udir);
            freopen(tlog, "w", stderr); setvbuf(stderr, NULL, _IONBF, 0);
            snprintf(ext_game, sizeof ext_game, "%s/game", udir);
            struct stat st_ext;
            if (!stat(ext_game, &st_ext) && S_ISDIR(st_ext.st_mode)) snprintf(d, sizeof d, "%s", ext_game);
            else snprintf(d, sizeof d, "%s/game", dirname(exe));
        } else snprintf(d, sizeof d, "%s/game", dirname(exe));
#else
        snprintf(d, sizeof d, "%s/../Resources/game", dirname(exe));
#endif
        dir = d;
    }
    if (!realpath(dir, GAME_DIR)) fatal("Game folder not found (%s). Rebuild the app next to the game files.", dir);
    snprintf(SAVE_DIR, sizeof SAVE_DIR, "%s/SaveData", GAME_DIR);
    /* game inside an app bundle (or NFS_USERDIR set): saves live in ~/Library/Application Support/NFS Porsche,
       seeded once from the bundled SaveData */
    {
        const char *ud = getenv("NFS_USERDIR");
        if (ud) snprintf(USER_DIR, sizeof USER_DIR, "%s", ud);
        #if TARGET_OS_IPHONE
        else if (getenv("HOME"))
            snprintf(USER_DIR, sizeof USER_DIR, "%s/Documents/NFS Porsche", getenv("HOME"));
#else
        else if (strstr(GAME_DIR, ".app/Contents/Resources/") && getenv("HOME"))
            snprintf(USER_DIR, sizeof USER_DIR, "%s/Library/Application Support/NFS Porsche", getenv("HOME"));
#endif
        if (USER_DIR[0]) {
            char sd[1100]; snprintf(sd, sizeof sd, "%s/SaveData", USER_DIR);
            struct stat st;
            if (stat(sd, &st)) {
                char cmd[3300];
                snprintf(cmd, sizeof cmd, "mkdir -p '%s' && cp -R '%s/SaveData' '%s/'", USER_DIR, GAME_DIR, USER_DIR);
                #if TARGET_OS_IPHONE
                mkdir(USER_DIR, 0755); char src_sd[1100]; snprintf(src_sd, sizeof src_sd, "%s/SaveData", GAME_DIR); ios_copy_dir(src_sd, sd);
#else
                if (system(cmd)) fatal("Cannot create the save folder %s", sd);
#endif
            }
            snprintf(SAVE_DIR, sizeof SAVE_DIR, "%s", sd);
        }
    }

    {
        void *m = mmap(NULL, (1ull << 32) + 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (m == MAP_FAILED) { SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "NFSPorsche", "mmap 4GB failed", NULL); _exit(71); }
        MEM = (uint8_t *)m;
    }
    peb = host_alloc(0x1000);

    kernel32_init(); user32_init(); misc_init(); registry_init(); dinput_init(); ddraw_init(); dsound_init(); glide_init();
    /* all recompiled modules' function tables, merged (each is sorted, address ranges do not overlap) */
    static GuestFunc merged[16384];
    unsigned n = 0;
    const struct { const GuestFunc *t; unsigned c; } mods[] = {   /* ascending address ranges */
        {GUEST_FUNCS_main, GUEST_FUNCS_main_COUNT}, {GUEST_FUNCS_nfs5dll, GUEST_FUNCS_nfs5dll_COUNT},
        {GUEST_FUNCS_gl, GUEST_FUNCS_gl_COUNT}, {GUEST_FUNCS_glide, GUEST_FUNCS_glide_COUNT}};
    for (unsigned k = 0; k < 4; k++) {
        if (n + mods[k].c > 16384) fatal("function table too small");
        memcpy(merged + n, mods[k].t, mods[k].c * sizeof *merged);
        n += mods[k].c;
    }
    GUEST_FUNCS = merged; GUEST_FUNCS_COUNT = n;
    for (unsigned i = 1; i < GUEST_FUNCS_COUNT; i++)
        if (merged[i - 1].addr >= merged[i].addr) fatal("function tables overlap");

    char path[1100];
    /* the community-patched build (nfs5.exe + nfs5.dll), as the player runs it on Windows */
    const char *exe_name = getenv("NFS_EXE") ? getenv("NFS_EXE") : "nfs5.exe";
    snprintf(path, sizeof path, "%s/%s", GAME_DIR, exe_name);
    load_pe(path);

    /* NFS_EXTRACT_PATCHES=<file>: run the patch DLL's DllMain on the exe image and write every byte
       range of the exe it changed (address, length, bytes); used to recompile the patched code */
    const char *xp = getenv("NFS_EXTRACT_PATCHES");
    if (xp) {
        FILE *f = fopen(path, "rb"); fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        uint8_t *b = malloc(n); fread(b, 1, n, f); fclose(f);
        uint32_t pe = *(uint32_t *)(b + 0x3c), size = *(uint32_t *)(b + pe + 24 + 56);
        uint8_t *orig = malloc(size);
        memcpy(orig, MEM + IMAGE_BASE, size);
        CPU *c = guest_cpu_new(0x100000); tls_cpu = c;
        attach_real_dlls(c);
        FILE *o = fopen(xp, "wb");
        int ranges = 0; uint32_t bytes = 0;
        for (uint32_t i = 0; i < size; ) {
            if (MEM[IMAGE_BASE + i] == orig[i]) { i++; continue; }
            uint32_t j = i;
            while (j < size && (MEM[IMAGE_BASE + j] != orig[j] || (j + 1 < size && MEM[IMAGE_BASE + j + 1] != orig[j + 1]))) j++;
            uint32_t addr = IMAGE_BASE + i, len = j - i;
            fwrite(&addr, 4, 1, o); fwrite(&len, 4, 1, o); fwrite(MEM + addr, 1, len, o);
            LOG("patch %#x +%u", addr, len);
            ranges++; bytes += len; i = j;
        }
        fclose(o);
        LOG("extracted %d patched ranges, %u bytes -> %s", ranges, bytes, xp);
        /* and the patch DLL's own memory after its DllMain: its trampolines jump back into the exe */
        uint32_t db = real_dll_base("nfs5.dll");
        if (db) {
            uint32_t dsz = rd32(db + rd32(db + 0x3c) + 24 + 56);
            char dp[1100]; snprintf(dp, sizeof dp, "%s.dllmem", xp);
            FILE *m = fopen(dp, "wb"); fwrite(&db, 4, 1, m); fwrite(MEM + db, 1, dsz, m); fclose(m);
        }
        exit(0);
    }

    /* statically imported DLLs initialize before the exe (nfs5.dll patches the game here) */
    { CPU *c = guest_cpu_new(0x100000); tls_cpu = c; attach_real_dlls(c); tls_cpu = NULL; }
    /* the code was generated from the exe as nfs5.dll patched it at build time; nfs5.ini can change that */
    if (!strcasecmp(exe_name, "nfs5.exe")) {
        extern const unsigned char NFS5_PATCH_BLOB[]; extern const unsigned NFS5_PATCH_BLOB_SIZE;
        unsigned bad = 0;
        for (unsigned i = 0; i + 8 <= NFS5_PATCH_BLOB_SIZE; ) {
            uint32_t addr, len; memcpy(&addr, NFS5_PATCH_BLOB + i, 4); memcpy(&len, NFS5_PATCH_BLOB + i + 4, 4);
            if (memcmp(MEM + addr, NFS5_PATCH_BLOB + i + 8, len)) bad++;
            i += 8 + len;
        }
        if (bad) fatal("nfs5.dll patched the game differently than at build time (%u places): nfs5.ini was changed. "
                       "Rebuild with recomp/build_nfs5.sh.", bad);
    }
    uint32_t entry = IMAGE_BASE + rd32(IMAGE_BASE + rd32(IMAGE_BASE + 0x3c) + 24 + 16);
    host_video_init();
    run_main_thread(entry);
    host_event_loop();   /* ExitProcess ends the program */
}
