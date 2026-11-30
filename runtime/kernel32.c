/* KERNEL32 replacement. */
#include "rt.h"
#include <pthread.h>
#include <sched.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <fnmatch.h>
#include <errno.h>
#include <strings.h>
#include <time.h>
#include <sys/stat.h>
#include <stdatomic.h>
#include <ctype.h>

#define K(name) static uint32_t name(CPU *c, const uint32_t *a)
#define INVALID 0xffffffffu
enum { E_FILE_NOT_FOUND = 2, E_PATH_NOT_FOUND = 3, E_ACCESS = 5, E_INVALID_HANDLE = 6, E_NO_MORE_FILES = 18,
       E_FILE_EXISTS = 80, E_INVALID_PARAMETER = 87, E_ALREADY_EXISTS = 183 };

static uint64_t t0_ns;
static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

/* ---------------- waitable objects ---------------- */
typedef struct W {
    int kind, signaled, manual, count, max, recursion, suspended;
    uint32_t owner, gen, exit_code, tid;
    char name[64];
    pthread_t th;
    uint32_t start, param;
    CPU cpu;
} W;
static pthread_mutex_t wl = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wc = PTHREAD_COND_INITIALIZER;
#define NNAMED 256
static W *named[NNAMED];

static W *wobj(uint32_t h) {
    Handle *x = handle_get(h);
    return x && (x->kind == H_EVENT || x->kind == H_MUTEX || x->kind == H_SEMA || x->kind == H_THREAD) ? x->p : NULL;
}
static W *find_named(const char *n, int kind) {
    if (!n) return NULL;
    for (int i = 0; i < NNAMED; i++)
        if (named[i] && named[i]->kind == kind && !strcasecmp(named[i]->name, n)) return named[i];
    return NULL;
}
static uint32_t new_named(W *w, const char *n) {
    if (n) {
        snprintf(w->name, sizeof w->name, "%s", n);
        for (int i = 0; i < NNAMED; i++) if (!named[i]) { named[i] = w; break; }
    }
    return handle_new(w->kind, w);
}
static bool ready(W *w, uint32_t tid, uint32_t gen0) {
    switch (w->kind) {
    case H_EVENT: return w->signaled || w->gen != gen0;
    case H_SEMA: return w->count > 0;
    case H_MUTEX: return w->owner == 0 || w->owner == tid;
    default: return w->signaled;
    }
}
static void take(W *w, uint32_t tid) {
    if (w->kind == H_EVENT && !w->manual) w->signaled = 0;
    else if (w->kind == H_SEMA) w->count--;
    else if (w->kind == H_MUTEX) { w->owner = tid; w->recursion++; }
}
static uint32_t wait_many(CPU *c, uint32_t n, const uint32_t *hs, bool all, uint32_t ms) {
    W *ws[64]; uint32_t gens[64];
    if (n == 0 || n > 64) { set_last_error(E_INVALID_PARAMETER); return INVALID; }
    uint32_t tid = cur_tid(c);
    pthread_mutex_lock(&wl);
    for (uint32_t i = 0; i < n; i++) {
        ws[i] = wobj(hs[i]);
        if (!ws[i]) { pthread_mutex_unlock(&wl); set_last_error(E_INVALID_HANDLE); return INVALID; }
        gens[i] = ws[i]->gen;
    }
    struct timespec dl;
    if (ms != INVALID) {
        clock_gettime(CLOCK_REALTIME, &dl);
        uint64_t ns = dl.tv_nsec + (uint64_t)ms * 1000000;
        dl.tv_sec += ns / 1000000000; dl.tv_nsec = ns % 1000000000;
    }
    uint32_t r;
    for (;;) {
        if (all) {
            uint32_t i;
            for (i = 0; i < n && ready(ws[i], tid, gens[i]); i++) {}
            if (i == n) { for (i = 0; i < n; i++) take(ws[i], tid); r = 0; break; }
        } else {
            uint32_t i;
            for (i = 0; i < n && !ready(ws[i], tid, gens[i]); i++) {}
            if (i < n) { take(ws[i], tid); r = i; break; }
        }
        if (ms == 0) { r = 0x102; break; }
        int e = ms == INVALID ? pthread_cond_wait(&wc, &wl) : pthread_cond_timedwait(&wc, &wl, &dl);
        if (e == ETIMEDOUT) { r = 0x102; break; }
    }
    pthread_mutex_unlock(&wl);
    return r;
}
static void timelog(const char *api, uint32_t caller);
K(WaitForSingleObject) { timelog(a[1] ? "WaitForSingleObject(timeout)" : "WaitForSingleObject(0)", rd32(c->r[ESP])); return wait_many(c, 1, &a[0], false, a[1]); }
K(WaitForMultipleObjectsEx) { return wait_many(c, a[0], (const uint32_t *)(MEM + a[1]), a[2], a[3]); }

K(CreateEventA) {
    W *w = find_named(gstr(a[3]), H_EVENT);
    if (w) { set_last_error(E_ALREADY_EXISTS); return handle_new(H_EVENT, w); }
    w = calloc(1, sizeof *w); w->kind = H_EVENT; w->manual = a[1]; w->signaled = a[2];
    set_last_error(0);
    return new_named(w, gstr(a[3]));
}
static uint32_t ev_op(uint32_t h, int op) {
    pthread_mutex_lock(&wl);
    W *w = wobj(h);
    if (w) {
        if (op == 0) w->signaled = 1;
        else if (op == 1) w->signaled = 0;
        else { w->gen++; w->signaled = 0; }   /* pulse: wakes current waiters only */
        pthread_cond_broadcast(&wc);
    }
    pthread_mutex_unlock(&wl);
    return w != NULL;
}
K(SetEvent) { return ev_op(a[0], 0); }
K(ResetEvent) { return ev_op(a[0], 1); }
K(PulseEvent) { return ev_op(a[0], 2); }

K(CreateMutexA) {
    W *w = find_named(gstr(a[2]), H_MUTEX);
    if (w) { set_last_error(E_ALREADY_EXISTS); return handle_new(H_MUTEX, w); }
    w = calloc(1, sizeof *w); w->kind = H_MUTEX;
    if (a[1]) { w->owner = cur_tid(c); w->recursion = 1; }
    set_last_error(0);
    return new_named(w, gstr(a[2]));
}
K(OpenMutexA) {
    W *w = find_named(gstr(a[2]), H_MUTEX);
    if (!w) { set_last_error(E_FILE_NOT_FOUND); return 0; }
    return handle_new(H_MUTEX, w);
}
K(ReleaseMutex) {
    pthread_mutex_lock(&wl);
    W *w = wobj(a[0]);
    uint32_t ok = w && w->owner == cur_tid(c);
    if (ok && --w->recursion == 0) { w->owner = 0; pthread_cond_broadcast(&wc); }
    pthread_mutex_unlock(&wl);
    return ok;
}
K(CreateSemaphoreA) {
    W *w = find_named(gstr(a[3]), H_SEMA);
    if (w) { set_last_error(E_ALREADY_EXISTS); return handle_new(H_SEMA, w); }
    w = calloc(1, sizeof *w); w->kind = H_SEMA; w->count = a[1]; w->max = a[2];
    set_last_error(0);
    return new_named(w, gstr(a[3]));
}
K(OpenSemaphoreA) {
    W *w = find_named(gstr(a[2]), H_SEMA);
    if (!w) { set_last_error(E_FILE_NOT_FOUND); return 0; }
    return handle_new(H_SEMA, w);
}
K(ReleaseSemaphore) {
    pthread_mutex_lock(&wl);
    W *w = wobj(a[0]);
    uint32_t ok = w && w->count + (int)a[1] <= w->max;
    if (ok) {
        if (a[2]) wr32(a[2], w->count);
        w->count += a[1];
        pthread_cond_broadcast(&wc);
    }
    pthread_mutex_unlock(&wl);
    return ok;
}

/* ---------------- threads ---------------- */
static void *thread_main(void *arg) {
    W *w = arg;
    tls_cpu = &w->cpu;
    pthread_mutex_lock(&wl);
    while (w->suspended) pthread_cond_wait(&wc, &wl);
    pthread_mutex_unlock(&wl);
    uint32_t code = call_guest(&w->cpu, w->start, 1, &w->param);
    pthread_mutex_lock(&wl);
    w->exit_code = code; w->signaled = 1;
    pthread_cond_broadcast(&wc);
    pthread_mutex_unlock(&wl);
    return NULL;
}
static W *thread_new(uint32_t start, uint32_t param, uint32_t stack, bool suspended) {
    W *w = calloc(1, sizeof *w);
    w->kind = H_THREAD; w->start = start; w->param = param; w->suspended = suspended; w->exit_code = 259;
    if (stack < 0x100000) stack = 0x100000;
    uint32_t lo = gvalloc(0, stack);
    w->cpu.fs_base = new_teb(lo, lo + stack, &w->tid);
    w->cpu.r[ESP] = lo + stack - 16;
    w->cpu.cw = 0x27f; w->cpu.tagempty = 0xff;
    pthread_attr_t at; pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 256u << 20);   /* guest calls nest as host calls */
    if (pthread_create(&w->th, &at, thread_main, w)) fatal("pthread_create failed");
    return w;
}
/* guest context for a host-created thread (timers, audio callbacks) */
CPU *guest_cpu_new(uint32_t stack) {
    CPU *c = calloc(1, sizeof *c);
    uint32_t lo = gvalloc(0, stack), tid;
    c->fs_base = new_teb(lo, lo + stack, &tid);
    c->r[ESP] = lo + stack - 16;
    c->cw = 0x27f; c->tagempty = 0xff;
    return c;
}
static void *main_waiter(void *arg) {
    W *w = arg;
    pthread_join(w->th, NULL);
    LOG("main thread returned %u", w->exit_code);
    exit(w->exit_code);
}
/* start the game's main thread; the host main thread stays free for the window/event loop */
void run_main_thread(uint32_t entry) {
    W *w = thread_new(entry, 0, 0x100000, false);
    pthread_t t;
    pthread_create(&t, NULL, main_waiter, w);
}
K(CreateThread) {
    W *w = thread_new(a[2], a[3], a[1], a[4] & 4);
    if (a[5]) wr32(a[5], w->tid);
    TRACE("CreateThread start=%#x tid=%#x", a[2], w->tid);
    return handle_new(H_THREAD, w);
}
K(ResumeThread) {
    pthread_mutex_lock(&wl);
    W *w = wobj(a[0]);
    uint32_t prev = w ? w->suspended : INVALID;
    if (w && w->suspended) { w->suspended = 0; pthread_cond_broadcast(&wc); }
    pthread_mutex_unlock(&wl);
    return prev;
}
K(ExitThread) {
    /* the host frames of the guest call chain are simply abandoned */
    fatal("ExitThread(%u) not supported yet", a[0]);
}
K(TerminateThread) { LOG("TerminateThread ignored"); return 1; }
K(GetThreadPriority) { return 0; }
K(SetThreadPriority) { return 1; }
K(GetCurrentThread) { return 0xfffffffeu; }
K(GetCurrentThreadId) { return cur_tid(c); }
K(GetCurrentProcess) { return 0xffffffffu; }
K(GetCurrentProcessId) { return 0x42; }
K(DuplicateHandle) { if (a[3]) wr32(a[3], a[1]); return 1; }
K(Sleep) { timelog(a[0] ? "Sleep(n)" : "Sleep(0)", rd32(c->r[ESP])); if (a[0]) usleep(a[0] * 1000u); else sched_yield(); return 0; }
K(SleepEx) { if (a[0]) usleep(a[0] * 1000u); else sched_yield(); return 0; }
K(ExitProcess) { LOG("ExitProcess(%u)", a[0]); fflush(stdout); exit(a[0]); }
K(TerminateProcess) { LOG("TerminateProcess(%u)", a[1]); exit(a[1]); }

/* ---------------- TLS, critical sections, interlocked ---------------- */
static int tls_next;
K(TlsAlloc) { return tls_next < 64 ? (uint32_t)tls_next++ : INVALID; }
K(TlsFree) { return 1; }
K(TlsGetValue) { set_last_error(0); return a[0] < 64 ? rd32(c->fs_base + 0xe10 + 4 * a[0]) : 0; }
K(TlsSetValue) { if (a[0] >= 64) return 0; wr32(c->fs_base + 0xe10 + 4 * a[0], a[1]); return 1; }

/* Critical sections: recursive and FIFO-fair (ticket lock). A plain pthread mutex lets a thread that
   releases and immediately re-enters (the game's menu loop does) starve the others (its sound thread). */
typedef struct CS { uint32_t addr, owner, rec, next, serving; pthread_mutex_t m; pthread_cond_t cv; } CS;
#define NCS 4096
static CS cs[NCS];
static pthread_mutex_t cs_lock = PTHREAD_MUTEX_INITIALIZER;
static CS *cs_get(uint32_t addr) {
    unsigned i = (addr * 2654435761u) % NCS;
    pthread_mutex_lock(&cs_lock);
    for (unsigned k = 0; k < NCS; k++, i = (i + 1) % NCS) {
        if (cs[i].addr == addr) break;
        if (!cs[i].addr) {
            pthread_mutex_init(&cs[i].m, NULL);
            pthread_cond_init(&cs[i].cv, NULL);
            cs[i].addr = addr;
            break;
        }
        if (k == NCS - 1) fatal("too many critical sections");
    }
    pthread_mutex_unlock(&cs_lock);
    return &cs[i];
}
static void cs_enter(CS *x, uint32_t tid) {
    pthread_mutex_lock(&x->m);
    if (x->owner == tid) { x->rec++; pthread_mutex_unlock(&x->m); return; }
    uint32_t t = x->next++;
    while (x->serving != t) pthread_cond_wait(&x->cv, &x->m);
    x->owner = tid; x->rec = 1;
    pthread_mutex_unlock(&x->m);
}
static void cs_leave(CS *x, uint32_t tid) {
    pthread_mutex_lock(&x->m);
    if (x->owner == tid && --x->rec == 0) {
        x->owner = 0; x->serving++;
        pthread_cond_broadcast(&x->cv);
    }
    pthread_mutex_unlock(&x->m);
}
K(InitializeCriticalSection) { memset(MEM + a[0], 0, 24); cs_get(a[0]); return 0; }
K(DeleteCriticalSection) { return 0; }
K(EnterCriticalSection) { cs_enter(cs_get(a[0]), cur_tid(c)); return 0; }
K(LeaveCriticalSection) { cs_leave(cs_get(a[0]), cur_tid(c)); return 0; }
K(InterlockedIncrement) { return atomic_fetch_add((_Atomic uint32_t *)(MEM + a[0]), 1) + 1; }
K(InterlockedDecrement) { return atomic_fetch_sub((_Atomic uint32_t *)(MEM + a[0]), 1) - 1; }

/* ---------------- memory ---------------- */
K(HeapCreate) { return 0x00150000; }
K(HeapDestroy) { return 1; }
K(HeapAlloc) { return gheap_alloc(a[2], a[1] & 8); }
K(HeapFree) { gheap_free(a[2]); return 1; }
K(HeapReAlloc) {
    if (a[1] & 0x10) {  /* HEAP_REALLOC_IN_PLACE_ONLY */
        return a[3] <= rd32(a[2] - 16) ? gheap_realloc(a[2], a[3], a[1] & 8) : 0;
    }
    return gheap_realloc(a[2], a[3], a[1] & 8);
}
K(HeapSize) { return gheap_size(a[2]); }
K(VirtualAlloc) { uint32_t r = gvalloc(a[0], a[1]); if (!r) set_last_error(E_INVALID_PARAMETER); return r; }
K(VirtualFree) { if (a[2] & 0x8000) gvfree(a[0]); return 1; }
K(VirtualProtect) { if (a[3]) wr32(a[3], 4); return 1; }
K(IsBadCodePtr) { return 0; }
K(LocalFree) { if (a[0]) gheap_free(a[0]); return 0; }
K(GlobalMemoryStatus) {
    uint32_t p = a[0];
    wr32(p, 32); wr32(p + 4, 20);
    wr32(p + 8, 0x40000000); wr32(p + 12, 0x30000000);     /* 1 GB physical, 768 MB free */
    wr32(p + 16, 0x80000000); wr32(p + 20, 0x70000000);    /* page file */
    wr32(p + 24, 0x7ffe0000); wr32(p + 28, 0x60000000);    /* virtual */
    return 0;
}
K(GetSystemInfo) {
    uint32_t p = a[0];
    memset(MEM + p, 0, 36);
    wr32(p + 4, 4096); wr32(p + 8, 0x10000); wr32(p + 12, 0x7ffeffff);
    wr32(p + 16, 1); wr32(p + 20, 1); wr32(p + 24, 586); wr32(p + 28, 0x10000);
    wr16(p + 32, 6); wr16(p + 34, 0x0303);
    return 0;
}

/* ---------------- process / environment ---------------- */
static uint32_t cmdline, env_a, env_w;
K(GetVersion) { return 0x0a280105; }   /* Windows XP 5.1.2600 */
K(GetVersionExA) {
    uint32_t p = a[0];
    wr32(p + 4, 5); wr32(p + 8, 1); wr32(p + 12, 2600); wr32(p + 16, 2);
    memset(MEM + p + 20, 0, 128);
    strcpy((char *)MEM + p + 20, "Service Pack 3");
    return 1;
}
K(GetCommandLineA) { return cmdline; }
K(GetStartupInfoA) { memset(MEM + a[0], 0, 68); wr32(a[0], 68); return 0; }
K(GetEnvironmentStrings) { return env_a; }
K(GetEnvironmentStringsW) { return env_w; }
K(FreeEnvironmentStringsA) { return 1; }
K(FreeEnvironmentStringsW) { return 1; }
static struct { char name[64], *val; } envs[64];
static pthread_mutex_t env_lock = PTHREAD_MUTEX_INITIALIZER;
K(SetEnvironmentVariableA) {
    const char *n = gstr(a[0]), *v = gstr(a[1]);
    pthread_mutex_lock(&env_lock);
    int i, f = -1;
    for (i = 0; i < 64; i++) { if (envs[i].val && !strcasecmp(envs[i].name, n)) break; if (!envs[i].val && f < 0) f = i; }
    if (i == 64) i = f;
    if (i >= 0) {
        free(envs[i].val); envs[i].val = NULL;
        if (v) { snprintf(envs[i].name, 64, "%s", n); envs[i].val = strdup(v); }
    }
    pthread_mutex_unlock(&env_lock);
    return 1;
}
K(GetEnvironmentVariableA) {
    const char *n = gstr(a[0]);
    uint32_t r = 0;
    pthread_mutex_lock(&env_lock);
    for (int i = 0; i < 64; i++)
        if (envs[i].val && !strcasecmp(envs[i].name, n)) {
            uint32_t l = strlen(envs[i].val);
            if (l + 1 > a[2]) r = l + 1;
            else { memcpy(MEM + a[1], envs[i].val, l + 1); r = l; }
            break;
        }
    pthread_mutex_unlock(&env_lock);
    if (!r && !a[2]) set_last_error(203);
    if (!r) set_last_error(203);
    return r;
}
/* GetPrivateProfileStringA(section, key, default, out, size, file) */
K(GetPrivateProfileStringA) {
    const char *sec = gstr(a[0]), *key = gstr(a[1]), *def = gstr(a[2]) ?: "";
    char *out = gstr(a[3]); uint32_t size = a[4];
    char p[2048]; host_path(gstr(a[5]), p, sizeof p);
    FILE *f = fopen(p, "r");
    char line[1024], cur[256] = "";
    uint32_t n = 0;
    bool found = false;
    if (f && sec && key) {
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            char *s = line; while (*s == ' ' || *s == '\t') s++;
            if (*s == '[') { char *e = strchr(s, ']'); if (e) *e = 0; snprintf(cur, sizeof cur, "%s", s + 1); continue; }
            if (strcasecmp(cur, sec)) continue;
            char *eq = strchr(s, '=');
            if (!eq) continue;
            *eq = 0;
            char *k = s, *ke = eq; while (ke > k && (ke[-1] == ' ' || ke[-1] == '\t')) *--ke = 0;
            if (strcasecmp(k, key)) continue;
            char *v = eq + 1; while (*v == ' ' || *v == '\t') v++;
            n = snprintf(out, size, "%s", v); if (n >= size) n = size - 1;
            found = true;
            break;
        }
    } else if (f && sec && !key) {   /* all keys of the section, NUL separated */
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            if (line[0] == '[') { char *e = strchr(line, ']'); if (e) *e = 0; snprintf(cur, sizeof cur, "%s", line + 1); continue; }
            char *eq = strchr(line, '=');
            if (strcasecmp(cur, sec) || !eq) continue;
            *eq = 0;
            uint32_t l = strlen(line);
            if (n + l + 2 > size) break;
            memcpy(out + n, line, l + 1); n += l + 1;
        }
        out[n] = 0; found = true;
    }
    if (f) fclose(f);
    if (!found) { n = snprintf(out, size, "%s", def); if (n >= size) n = size - 1; }
    return n;
}
K(GetPrivateProfileIntA) {   /* (section, key, default, file) */
    uint32_t buf = host_alloc(64);
    uint32_t args[6] = {a[0], a[1], 0, buf, 64, a[3]};
    MEM[buf] = 0;
    GetPrivateProfileStringA(c, args);
    return MEM[buf] ? (uint32_t)strtol(gstr(buf), NULL, 10) : a[2];
}
K(SetErrorMode) { return 0; }
K(EnumResourceNamesA) { set_last_error(1813); return 0; }
K(SetEnvironmentVariableW) { return 1; }
K(SetHandleCount) { return a[0]; }
K(SetStdHandle) { return 1; }
K(GetStdHandle) { return a[0] == (uint32_t)-10 ? 0x10 : a[0] == (uint32_t)-11 ? 0x14 : a[0] == (uint32_t)-12 ? 0x18 : INVALID; }
K(GetLastError) { return get_last_error(); }
K(SetLastError) { set_last_error(a[0]); return 0; }
K(SetUnhandledExceptionFilter) { return 0; }
K(UnhandledExceptionFilter) { return 0; }
K(DisableThreadLibraryCalls) { return 1; }
K(DebugBreak) { fatal("DebugBreak called from %#x", rd32(c->r[ESP])); }
K(OutputDebugStringA) { LOG("[guest] %s", gstr(a[0])); return 0; }
K(RaiseException) { fatal("RaiseException(%#x) from %#x", a[0], rd32(c->r[ESP])); }
K(RtlUnwind) { fatal("RtlUnwind from %#x (SEH not supported yet)", rd32(c->r[ESP])); }
K(FormatMessageA) { return 0; }
K(CreateProcessA) { LOG("CreateProcessA(%s, %s) refused", gstr(a[0]) ?: "", gstr(a[1]) ?: ""); set_last_error(E_FILE_NOT_FOUND); return 0; }

/* ---------------- time ---------------- */
/* debug: NFS_TIMELOG=1 logs every 5 s which code asks for the time how often */
static void timelog(const char *api, uint32_t caller) {
    static int on = -1; if (on < 0) on = getenv("NFS_TIMELOG") != NULL;
    if (!on) return;
    enum { N = 64 };
    static struct { const char *api; uint32_t caller, n; } tab[N]; static int nt; static uint64_t t0;
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    int i; for (i = 0; i < nt && !(tab[i].caller == caller && tab[i].api == api); i++) {}
    if (i == nt && nt < N) { tab[nt].api = api; tab[nt].caller = caller; tab[nt].n = 0; nt++; }
    if (i < N) tab[i].n++;
    uint64_t now = now_ns(); if (!t0) t0 = now;
    if (now - t0 > 5000000000ull) {
        for (int k = 0; k < nt; k++) if (tab[k].n) LOG("time: %s from %#x: %.1f/s", tab[k].api, tab[k].caller, tab[k].n * 1e9 / (now - t0));
        for (int k = 0; k < nt; k++) tab[k].n = 0;
        t0 = now;
    }
    pthread_mutex_unlock(&m);
}
K(GetTickCount) { timelog("GetTickCount", rd32(c->r[ESP])); return (uint32_t)((now_ns() - t0_ns) / 1000000); }
K(QueryPerformanceFrequency) { wr64(a[0], 10000000); return 1; }
K(QueryPerformanceCounter) { timelog("QueryPerformanceCounter", rd32(c->r[ESP])); wr64(a[0], (now_ns() - t0_ns) / 100); return 1; }
static void systime(uint32_t p, bool local) {
    time_t t = time(NULL); struct tm tm;
    if (local) localtime_r(&t, &tm); else gmtime_r(&t, &tm);
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    wr16(p, tm.tm_year + 1900); wr16(p + 2, tm.tm_mon + 1); wr16(p + 4, tm.tm_wday); wr16(p + 6, tm.tm_mday);
    wr16(p + 8, tm.tm_hour); wr16(p + 10, tm.tm_min); wr16(p + 12, tm.tm_sec); wr16(p + 14, ts.tv_nsec / 1000000);
}
K(GetSystemTime) { systime(a[0], false); return 0; }
K(GetLocalTime) { systime(a[0], true); return 0; }
K(GetTimeZoneInformation) { memset(MEM + a[0], 0, 172); return 0; }

/* ---------------- code pages / strings (Latin-1 identity) ---------------- */
K(GetACP) { return 1252; }
K(GetOEMCP) { return 437; }
K(GetCPInfo) { memset(MEM + a[1], 0, 20); wr32(a[1], 1); MEM[a[1] + 4] = '?'; return 1; }
K(MultiByteToWideChar) {
    const uint8_t *s = MEM + a[2];
    int n = (int)a[3] == -1 ? (int)strlen((char *)s) + 1 : (int)a[3];
    if (!a[5]) return n;
    if ((int)a[5] < n) { set_last_error(122); return 0; }
    for (int i = 0; i < n; i++) wr16(a[4] + 2 * i, s[i]);
    return n;
}
K(WideCharToMultiByte) {
    int n = a[3];
    if (n == -1) { n = 0; while (rd16(a[2] + 2 * n)) n++; n++; }
    if (!a[5]) return n;
    if ((int)a[5] < n) { set_last_error(122); return 0; }
    for (int i = 0; i < n; i++) { uint16_t ch = rd16(a[2] + 2 * i); MEM[a[4] + i] = ch < 256 ? ch : '?'; }
    if (a[7]) wr32(a[7], 0);
    return n;
}
static uint16_t ctype1(unsigned ch) {
    uint16_t t = 0;
    if (ch < 128) {
        if (isupper(ch)) t |= 1; if (islower(ch)) t |= 2; if (isdigit(ch)) t |= 4; if (isspace(ch)) t |= 8;
        if (ispunct(ch)) t |= 0x10; if (iscntrl(ch)) t |= 0x20; if (ch == ' ' || ch == '\t') t |= 0x40;
        if (isxdigit(ch)) t |= 0x80; if (isalpha(ch)) t |= 0x100;
    } else if (ch >= 0xc0 && ch != 0xd7 && ch != 0xf7) t = 0x100 | (ch < 0xe0 ? 1 : 2);
    return t;
}
K(GetStringTypeA) {   /* (lcid, type, src, n, out) */
    int n = (int)a[3] == -1 ? (int)strlen(gstr(a[2])) + 1 : (int)a[3];
    for (int i = 0; i < n; i++) wr16(a[4] + 2 * i, a[1] == 1 ? ctype1(MEM[a[2] + i]) : 0);
    return 1;
}
K(GetStringTypeW) {   /* (type, src, n, out) */
    int n = a[2];
    if (n == -1) { n = 0; while (rd16(a[1] + 2 * n)) n++; n++; }
    for (int i = 0; i < n; i++) wr16(a[3] + 2 * i, a[0] == 1 ? ctype1(rd16(a[1] + 2 * i)) : 0);
    return 1;
}
static unsigned lc(unsigned ch, uint32_t flags) {
    if (flags & 0x100) return (ch < 128 ? tolower(ch) : (ch >= 0xc0 && ch < 0xdf && ch != 0xd7) ? ch + 32 : ch);
    if (flags & 0x200) return (ch < 128 ? toupper(ch) : (ch >= 0xe0 && ch < 0xff && ch != 0xf7) ? ch - 32 : ch);
    return ch;
}
K(LCMapStringA) {   /* (lcid, flags, src, n, dst, dn) */
    int n = (int)a[3] == -1 ? (int)strlen(gstr(a[2])) + 1 : (int)a[3];
    if (!a[5]) return n;
    if ((int)a[5] < n) return 0;
    for (int i = 0; i < n; i++) MEM[a[4] + i] = lc(MEM[a[2] + i], a[1]);
    return n;
}
K(LCMapStringW) {
    int n = a[3];
    if (n == -1) { n = 0; while (rd16(a[2] + 2 * n)) n++; n++; }
    if (!a[5]) return n;
    if ((int)a[5] < n) return 0;
    for (int i = 0; i < n; i++) wr16(a[4] + 2 * i, lc(rd16(a[2] + 2 * i), a[1]));
    return n;
}
static uint32_t cmp_res(int d) { return d < 0 ? 1 : d > 0 ? 3 : 2; }
K(CompareStringA) {   /* (lcid, flags, s1, n1, s2, n2) */
    int n1 = (int)a[3] == -1 ? (int)strlen(gstr(a[2])) : (int)a[3];
    int n2 = (int)a[5] == -1 ? (int)strlen(gstr(a[4])) : (int)a[5];
    for (int i = 0; i < n1 && i < n2; i++) {
        int x = lc(MEM[a[2] + i], a[1] & 1 ? 0x100 : 0), y = lc(MEM[a[4] + i], a[1] & 1 ? 0x100 : 0);
        if (x != y) return cmp_res(x - y);
    }
    return cmp_res(n1 - n2);
}
K(CompareStringW) {
    int n1 = a[3], n2 = a[5];
    if (n1 == -1) { n1 = 0; while (rd16(a[2] + 2 * n1)) n1++; }
    if (n2 == -1) { n2 = 0; while (rd16(a[4] + 2 * n2)) n2++; }
    for (int i = 0; i < n1 && i < n2; i++) {
        int x = lc(rd16(a[2] + 2 * i), a[1] & 1 ? 0x100 : 0), y = lc(rd16(a[4] + 2 * i), a[1] & 1 ? 0x100 : 0);
        if (x != y) return cmp_res(x - y);
    }
    return cmp_res(n1 - n2);
}

/* ---------------- modules ----------------
   Recompiled PE modules (the game, the OpenGL THRASH driver) are real images in guest memory;
   system DLLs are virtual: their functions are host thunks. */
typedef struct Mod { char *name; uint32_t base; bool pe; char *guest_path; } Mod;
static Mod mods[32] = {{"porsche.exe", IMAGE_BASE, true, GUEST_ROOT "\\Porsche.exe"}};
static int nmods = 1;
static pthread_mutex_t mod_lock = PTHREAD_MUTEX_INITIALIZER;
static const char *base_name(const char *p) {
    const char *b = p;
    for (const char *q = p; *q; q++) if (*q == '\\' || *q == '/') b = q + 1;
    return b;
}
/* THRASH renderer: the recompiled Glide driver (default, like the Windows setup with nGlide) or the
   recompiled OpenGL driver (NFS_DRIVER=opengl) */
#define GL_DRIVER "opengl1z.dll"
#define GLIDE_DRIVER "voodoo2z.dll"
static const char *thrash_dll(void) { const char *e = getenv("NFS_DRIVER"); return e && !strcasecmp(e, "opengl") ? GL_DRIVER : GLIDE_DRIVER; }
static const char *thrash_dir(void) { return !strcmp(thrash_dll(), GL_DRIVER) ? "Drivers\\opengl1_back" : "Drivers\\glide3x"; }
static uint32_t module_for(CPU *c, const char *path, bool load) {
    if (!path) return IMAGE_BASE;
    char nm[128]; snprintf(nm, sizeof nm, "%s", base_name(path));
    for (char *q = nm; *q; q++) *q = tolower(*q);
    if (!strchr(nm, '.')) strcat(nm, ".dll");
    size_t l = strlen(nm);
    /* every THRASH driver the game asks for (Drivers/<x>/<y>z.dll) is the recompiled OpenGL driver */
    /* any library the game loads from its drivers folder is its THRASH renderer */
    if (strcmp(nm, "glide3x.dll") &&   /* Glide itself, loaded by the Glide driver from its folder */
        ((l > 5 && !strcmp(nm + l - 5, "z.dll")) || strcasestr(path, "drivers\\") || strcasestr(path, "drivers/")))
        strcpy(nm, thrash_dll());
    pthread_mutex_lock(&mod_lock);
    for (int i = 0; i < nmods; i++) if (!strcmp(mods[i].name, nm)) { pthread_mutex_unlock(&mod_lock); return mods[i].base; }
    if (!load) { pthread_mutex_unlock(&mod_lock); return 0; }
    static const char *known[] = {"kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "winmm.dll", "ddraw.dll",
                                  "dsound.dll", "dinput.dll", "wsock32.dll", "version.dll", "shell32.dll", "mrbupd.dll",
                                  "opengl32.dll", "msvcrt.dll", "glide3x.dll"};
    bool ok = !strcmp(nm, thrash_dll());
    for (unsigned i = 0; i < sizeof known / sizeof *known; i++) ok |= !strcmp(nm, known[i]);
    if (!ok) { pthread_mutex_unlock(&mod_lock); TRACE("LoadLibrary %s: not available", path); set_last_error(126); return 0; }
    if (nmods == 32) fatal("too many modules");
    Mod *m = &mods[nmods];
    m->name = strdup(nm);
    if (!strcmp(nm, thrash_dll())) {
        char gp[512], hp[2048];
        snprintf(gp, sizeof gp, "%s\\%s", thrash_dir(), nm);
        host_path(gp, hp, sizeof hp);
        m->base = load_pe(hp); m->pe = true;
        /* the driver's wide mode takes the display's shape (NFS_WIDE=0 keeps 856x480) */
        if (!strcmp(nm, GLIDE_DRIVER) && !(getenv("NFS_WIDE") && *getenv("NFS_WIDE") == '0')) { void glide_set_wide_mode(uint32_t); glide_set_wide_mode(m->base); }
        char full[600]; snprintf(full, sizeof full, "%s\\%s", GUEST_ROOT, gp);
        m->guest_path = strdup(full);
        nmods++;
        pthread_mutex_unlock(&mod_lock);
        pe_attach(c, m->base);
        return m->base;
    }
    m->base = 0x70000000u + 0x10000u * nmods; m->pe = false;
    TRACE("LoadLibrary %s -> %#x", path, m->base);
    nmods++;
    pthread_mutex_unlock(&mod_lock);
    return m->base;
}
/* The OpenGL driver's lockwindow mallocs a lock record {pixels, ...} and a frame-sized pixel buffer
   on every call and unlockwindow never frees them (the driver keeps no reference): ~600 KB per movie
   frame. Free both after the real unlockwindow returns. */
static uint32_t gl_unlock_real;
static uint32_t unlock_fix(CPU *c, const uint32_t *a) {
    uint32_t lock = a[0];
    uint32_t r = call_guest(c, gl_unlock_real, 1, &lock);
    if (lock && rd32(lock - 16 + 4) == 0x48ea9001u) {   /* allocated by our heap (driver malloc) */
        uint32_t px = rd32(lock);
        if (px && rd32(px - 16 + 4) == 0x48ea9001u) gheap_free(px);
        gheap_free(lock);
    }
    return r;
}
static Mod *module_of(uint32_t h) {
    for (int i = 0; i < nmods; i++) if (mods[i].base == h) return &mods[i];
    return NULL;
}
K(GetModuleHandleA) { return module_for(c, gstr(a[0]), true); }
K(LoadLibraryA) { return module_for(c, gstr(a[0]), true); }
K(FreeLibrary) { return 1; }
K(GetProcAddress) {
    Mod *m = module_of(a[0]);
    char nm[32];
    const char *fn = a[1] < 0x10000 ? (snprintf(nm, sizeof nm, "#%u", a[1]), nm) : gstr(a[1]);
    if (!m) { set_last_error(E_INVALID_HANDLE); return 0; }
    uint32_t t = m->pe ? pe_export(m->base, fn) : thunk_for(m->name, fn);
    if (t && m->pe && !strcmp(m->name, GL_DRIVER) && !strcmp(fn, "_THRASH_unlockwindow@4")) {
        gl_unlock_real = t;
        t = thunk_new("thrash", "unlockwindow (leak fix)", unlock_fix, 1, false);
    }
    if (!t) { LOG("GetProcAddress(%s, %s): not implemented", m->name, fn); set_last_error(127); }
    return t;
}
K(GetModuleFileNameA) {
    Mod *m = module_of(a[0] ? a[0] : IMAGE_BASE);
    const char *p = m && m->pe ? m->guest_path : GUEST_ROOT "\\Porsche.exe";
    uint32_t n = strlen(p);
    if (n >= a[2]) n = a[2] - 1;
    memcpy(MEM + a[1], p, n); MEM[a[1] + n] = 0;
    return n;
}

/* ---------------- files ---------------- */
typedef struct F { int fd; } F;
static F *fobj(uint32_t h) { Handle *x = handle_get(h); return x && x->kind == H_FILE ? x->p : NULL; }
static uint32_t errno_to_win(void) {
    return errno == ENOENT ? E_FILE_NOT_FOUND : errno == ENOTDIR ? E_PATH_NOT_FOUND : errno == EEXIST ? E_FILE_EXISTS : E_ACCESS;
}
K(CreateFileA) {
    const char *g = gstr(a[0]);
    if (!strncasecmp(g, "\\\\.\\", 4) || !strncasecmp(g, "COM", 3)) { set_last_error(E_FILE_NOT_FOUND); return INVALID; }
    char p[2048]; host_path(g, p, sizeof p);
    /* NFS_SKIP_MOVIES=1 (and scripted runs, whose timing assumes it): the intro movies are "missing", the game skips them */
    if ((getenv("NFS_SKIP_MOVIES") || (getenv("NFS_INJECT") && !getenv("NFS_MOVIES"))) && (strcasestr(p, "/movies/EArts-av") || strcasestr(p, "/movies/inPC-av"))) { set_last_error(E_FILE_NOT_FOUND); return INVALID; }
    /* debug: NFS_HIDE_SAVES=1 makes existing saves invisible (nothing is deleted; writes are refused) */
    if (getenv("NFS_HIDE_SAVES") && strcasestr(p, "/SaveData/")) { set_last_error(E_FILE_NOT_FOUND); return INVALID; }
    int fl = (a[1] & 0x40000000) ? ((a[1] & 0x80000000) ? O_RDWR : O_WRONLY) : O_RDONLY;
    switch (a[4]) {
    case 1: fl |= O_CREAT | O_EXCL; break;
    case 2: fl |= O_CREAT | O_TRUNC; break;
    case 4: fl |= O_CREAT; break;
    case 5: fl |= O_TRUNC; break;
    }
    struct stat st;
    if (!stat(p, &st) && S_ISDIR(st.st_mode)) { set_last_error(E_ACCESS); return INVALID; }
    int fd = open(p, fl, 0644);
    TRACE("CreateFileA(%s) -> %d", p, fd);
    if (fd < 0) { set_last_error(errno_to_win()); return INVALID; }
    F *f = malloc(sizeof *f); f->fd = fd;
    set_last_error(0);
    return handle_new(H_FILE, f);
}
K(ReadFile) {
    if (a[0] == 0x10) { if (a[3]) wr32(a[3], 0); return 1; }
    F *f = fobj(a[0]);
    if (!f) { set_last_error(E_INVALID_HANDLE); return 0; }
    ssize_t n = read(f->fd, MEM + a[1], a[2]);
    if (a[3]) wr32(a[3], n < 0 ? 0 : n);
    return n >= 0;
}
K(WriteFile) {
    if (a[0] == 0x14 || a[0] == 0x18) {
        fwrite(MEM + a[1], 1, a[2], a[0] == 0x14 ? stdout : stderr);
        if (a[3]) wr32(a[3], a[2]);
        return 1;
    }
    F *f = fobj(a[0]);
    if (!f) { set_last_error(E_INVALID_HANDLE); return 0; }
    ssize_t n = write(f->fd, MEM + a[1], a[2]);
    if (a[3]) wr32(a[3], n < 0 ? 0 : n);
    return n >= 0;
}
K(SetFilePointer) {
    F *f = fobj(a[0]);
    if (!f) { set_last_error(E_INVALID_HANDLE); return INVALID; }
    int64_t off = a[2] ? ((int64_t)(int32_t)rd32(a[2]) << 32) | a[1] : (int32_t)a[1];
    off_t r = lseek(f->fd, off, a[3] == 0 ? SEEK_SET : a[3] == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) { set_last_error(131); return INVALID; }
    if (a[2]) wr32(a[2], (uint32_t)(r >> 32));
    return (uint32_t)r;
}
K(GetFileSize) {
    F *f = fobj(a[0]);
    struct stat st;
    if (!f || fstat(f->fd, &st)) { set_last_error(E_INVALID_HANDLE); return INVALID; }
    if (a[1]) wr32(a[1], (uint32_t)(st.st_size >> 32));
    return (uint32_t)st.st_size;
}
K(SetEndOfFile) { F *f = fobj(a[0]); return f && !ftruncate(f->fd, lseek(f->fd, 0, SEEK_CUR)); }
K(FlushFileBuffers) { return 1; }
K(GetFileType) { return a[0] <= 0x18 ? 2 : 1; }
K(CloseHandle) {
    Handle *x = handle_get(a[0]);
    if (!x) return a[0] >= 0x10 && a[0] <= 0x18;
    if (x->kind == H_FILE) { close(((F *)x->p)->fd); free(x->p); }
    handle_free(a[0]);
    return 1;
}
K(DeleteFileA) { char p[2048]; host_path(gstr(a[0]), p, sizeof p); if (unlink(p)) { set_last_error(errno_to_win()); return 0; } return 1; }
K(CreateDirectoryA) { char p[2048]; host_path(gstr(a[0]), p, sizeof p); if (mkdir(p, 0755)) { set_last_error(errno == EEXIST ? E_ALREADY_EXISTS : errno_to_win()); return 0; } return 1; }
K(SetFileAttributesA) { return 1; }
K(CopyFileA) {
    char s[2048], d[2048];
    host_path(gstr(a[0]), s, sizeof s); host_path(gstr(a[1]), d, sizeof d);
    int in = open(s, O_RDONLY);
    if (in < 0) { set_last_error(errno_to_win()); return 0; }
    int out = open(d, O_WRONLY | O_CREAT | (a[2] ? O_EXCL : O_TRUNC), 0644);
    if (out < 0) { close(in); set_last_error(errno_to_win()); return 0; }
    char buf[65536]; ssize_t n;
    while ((n = read(in, buf, sizeof buf)) > 0) write(out, buf, n);
    close(in); close(out);
    return 1;
}
static uint32_t str_out(uint32_t dst, uint32_t cap, const char *s) {
    uint32_t n = strlen(s);
    if (n + 1 > cap) return n + 1;
    memcpy(MEM + dst, s, n + 1);
    return n;
}
K(GetCurrentDirectoryA) { return str_out(a[1], a[0], GUEST_ROOT); }
K(SetCurrentDirectoryA) { TRACE("SetCurrentDirectoryA(%s)", gstr(a[0])); return 1; }
K(GetFullPathNameA) {
    const char *g = gstr(a[0]);
    char full[1024];
    if (g[0] && g[1] == ':') snprintf(full, sizeof full, "%s", g);
    else if (g[0] == '\\') snprintf(full, sizeof full, "C:%s", g);
    else snprintf(full, sizeof full, "%s\\%s", GUEST_ROOT, g[0] == '.' && g[1] == '\\' ? g + 2 : g);
    uint32_t n = str_out(a[2], a[1], full);
    if (a[3] && n < a[1]) {
        const char *b = strrchr(full, '\\');
        wr32(a[3], a[2] + (b ? b + 1 - full : 0));
    }
    return n;
}
K(GetShortPathNameA) { return str_out(a[1], a[2], gstr(a[0])); }
K(GetDriveTypeA) { return 3; }
K(GetLogicalDrives) { return 1u << 2; }
K(GetLogicalDriveStringsA) { if (a[0] < 5) return 5; memcpy(MEM + a[1], "C:\\\0\0", 5); return 4; }
K(GetVolumeInformationA) {
    if (a[1]) str_out(a[1], a[2], "NFS5");
    if (a[3]) wr32(a[3], 0x1234abcd);
    if (a[4]) wr32(a[4], 255);
    if (a[5]) wr32(a[5], 0x3);
    if (a[6]) str_out(a[6], a[7], "NTFS");
    return 1;
}
K(GetDiskFreeSpaceA) {
    if (a[1]) wr32(a[1], 8);
    if (a[2]) wr32(a[2], 512);
    if (a[3]) wr32(a[3], 0x100000);
    if (a[4]) wr32(a[4], 0x200000);
    return 1;
}

typedef struct Find { DIR *d; char dir[2048], pat[260]; } Find;
static bool find_next(Find *f, uint32_t out) {
    struct dirent *e;
    while ((e = readdir(f->d))) {
        if (fnmatch(f->pat, e->d_name, FNM_CASEFOLD)) continue;
        char p[2400]; struct stat st;
        snprintf(p, sizeof p, "%s/%s", f->dir, e->d_name);
        if (stat(p, &st)) continue;
        memset(MEM + out, 0, 320);
        wr32(out, S_ISDIR(st.st_mode) ? 0x10 : 0x80);
        uint64_t ft = ((uint64_t)st.st_mtime + 11644473600ull) * 10000000ull;
        for (int k = 0; k < 3; k++) wr64(out + 4 + 8 * k, ft);
        wr32(out + 28, (uint32_t)(st.st_size >> 32));
        wr32(out + 32, (uint32_t)st.st_size);
        snprintf((char *)MEM + out + 44, 260, "%s", e->d_name);
        return true;
    }
    return false;
}
K(FindFirstFileA) {
    char p[2048]; host_path(gstr(a[0]), p, sizeof p);
    if (getenv("NFS_HIDE_SAVES") && strcasestr(p, "/SaveData/")) { set_last_error(E_FILE_NOT_FOUND); return INVALID; }
    Find *f = calloc(1, sizeof *f);
    char *sl = strrchr(p, '/');
    *sl = 0;
    snprintf(f->dir, sizeof f->dir, "%s", p);
    snprintf(f->pat, sizeof f->pat, "%s", sl + 1);
    if (!strcmp(f->pat, "*.*")) strcpy(f->pat, "*");
    f->d = opendir(f->dir);
    if (!f->d || !find_next(f, a[1])) {
        if (f->d) closedir(f->d);
        free(f);
        set_last_error(E_FILE_NOT_FOUND);
        return INVALID;
    }
    return handle_new(H_FIND, f);
}
K(FindNextFileA) {
    Handle *x = handle_get(a[0]);
    if (!x || x->kind != H_FIND) { set_last_error(E_INVALID_HANDLE); return 0; }
    if (!find_next(x->p, a[1])) { set_last_error(E_NO_MORE_FILES); return 0; }
    return 1;
}
K(FindClose) {
    Handle *x = handle_get(a[0]);
    if (!x || x->kind != H_FIND) return 0;
    closedir(((Find *)x->p)->d); free(x->p); handle_free(a[0]);
    return 1;
}

/* ---------------- file mappings (shared memory between the game's processes) ---------------- */
typedef struct Map { uint32_t addr, size; char name[64]; } Map;
static Map *maps[64];
K(CreateFileMappingA) {
    const char *n = gstr(a[5]);
    for (int i = 0; i < 64; i++)
        if (maps[i] && n && !strcasecmp(maps[i]->name, n)) { set_last_error(E_ALREADY_EXISTS); return handle_new(H_MAPPING, maps[i]); }
    Map *m = calloc(1, sizeof *m);
    if (a[0] != INVALID) {
        /* file-backed: a private snapshot of the file (writes through the view are not persisted) */
        F *f = fobj(a[0]);
        struct stat st;
        if (!f || fstat(f->fd, &st)) { free(m); set_last_error(E_INVALID_HANDLE); return 0; }
        m->size = a[4] ? a[4] : (uint32_t)st.st_size;
        m->addr = gvalloc(0, m->size ? m->size : 1);
        pread(f->fd, MEM + m->addr, m->size < st.st_size ? m->size : st.st_size, 0);
        if (a[2] & 0x44) TRACE("CreateFileMapping: writable file mapping is not written back");
    } else {
        m->size = a[4]; m->addr = gvalloc(0, a[4]);
    }
    if (n) snprintf(m->name, sizeof m->name, "%s", n);
    for (int i = 0; i < 64; i++) if (!maps[i]) { maps[i] = m; break; }
    set_last_error(0);
    return handle_new(H_MAPPING, m);
}
K(OpenFileMappingA) {
    const char *n = gstr(a[2]);
    for (int i = 0; i < 64; i++)
        if (maps[i] && n && !strcasecmp(maps[i]->name, n)) return handle_new(H_MAPPING, maps[i]);
    set_last_error(E_FILE_NOT_FOUND);
    return 0;
}
K(MapViewOfFile) {
    Handle *x = handle_get(a[0]);
    if (!x || x->kind != H_MAPPING) { set_last_error(E_INVALID_HANDLE); return 0; }
    return ((Map *)x->p)->addr + a[2];
}
K(UnmapViewOfFile) { return 1; }   /* views stay mapped; the memory is reused when the mapping is closed */

/* ---------------- serial ports (wheels on COM ports): none ---------------- */
K(CommFail) { set_last_error(E_INVALID_HANDLE); return 0; }
K(GetOverlappedResult) { set_last_error(E_INVALID_HANDLE); return 0; }

#define S(n, k) {"kernel32", #n, n, k, false}
static const Import T[] = {
    S(WaitForSingleObject, 2), S(WaitForMultipleObjectsEx, 5), S(CreateEventA, 4), S(SetEvent, 1), S(ResetEvent, 1),
    S(PulseEvent, 1), S(CreateMutexA, 3), S(OpenMutexA, 3), S(ReleaseMutex, 1), S(CreateSemaphoreA, 4),
    S(OpenSemaphoreA, 3), S(ReleaseSemaphore, 3), S(CreateThread, 6), S(ResumeThread, 1), S(ExitThread, 1),
    S(TerminateThread, 2), S(GetThreadPriority, 1), S(SetThreadPriority, 2), S(GetCurrentThread, 0),
    S(GetCurrentThreadId, 0), S(GetCurrentProcess, 0), S(GetCurrentProcessId, 0), S(DuplicateHandle, 7),
    S(Sleep, 1), S(SleepEx, 2), S(ExitProcess, 1), S(TerminateProcess, 2), S(TlsAlloc, 0), S(TlsFree, 1), S(TlsGetValue, 1),
    S(TlsSetValue, 2), S(InitializeCriticalSection, 1), S(DeleteCriticalSection, 1), S(EnterCriticalSection, 1),
    S(LeaveCriticalSection, 1), S(InterlockedIncrement, 1), S(InterlockedDecrement, 1), S(HeapCreate, 3),
    S(HeapDestroy, 1), S(HeapAlloc, 3), S(HeapFree, 3), S(HeapReAlloc, 4), S(HeapSize, 3), S(VirtualAlloc, 4),
    S(VirtualFree, 3), S(VirtualProtect, 4), S(IsBadCodePtr, 1), S(LocalFree, 1), S(GlobalMemoryStatus, 1),
    S(GetSystemInfo, 1), S(GetVersion, 0), S(GetVersionExA, 1), S(GetCommandLineA, 0), S(GetStartupInfoA, 1),
    S(GetEnvironmentStrings, 0), S(GetEnvironmentStringsW, 0), S(FreeEnvironmentStringsA, 1),
    S(FreeEnvironmentStringsW, 1), S(SetEnvironmentVariableA, 2), S(GetEnvironmentVariableA, 3), S(GetPrivateProfileStringA, 6), S(GetPrivateProfileIntA, 4), S(SetErrorMode, 1), S(EnumResourceNamesA, 4), S(SetEnvironmentVariableW, 2),
    S(SetHandleCount, 1), S(SetStdHandle, 2), S(GetStdHandle, 1), S(GetLastError, 0), S(SetLastError, 1),
    S(SetUnhandledExceptionFilter, 1), S(UnhandledExceptionFilter, 1), S(DisableThreadLibraryCalls, 1),
    S(DebugBreak, 0), S(OutputDebugStringA, 1), S(RaiseException, 4), S(RtlUnwind, 4), S(FormatMessageA, 7),
    S(CreateProcessA, 10), S(GetTickCount, 0), S(QueryPerformanceFrequency, 1), S(QueryPerformanceCounter, 1),
    S(GetSystemTime, 1), S(GetLocalTime, 1), S(GetTimeZoneInformation, 1), S(GetACP, 0), S(GetOEMCP, 0),
    S(GetCPInfo, 2), S(MultiByteToWideChar, 6), S(WideCharToMultiByte, 8), S(GetStringTypeA, 5),
    S(GetStringTypeW, 4), S(LCMapStringA, 6), S(LCMapStringW, 6), S(CompareStringA, 6), S(CompareStringW, 6),
    S(GetModuleHandleA, 1), S(LoadLibraryA, 1), S(FreeLibrary, 1), S(GetProcAddress, 2), S(GetModuleFileNameA, 3),
    S(CreateFileA, 7), S(ReadFile, 5), S(WriteFile, 5), S(SetFilePointer, 4), S(GetFileSize, 2), S(SetEndOfFile, 1),
    S(FlushFileBuffers, 1), S(GetFileType, 1), S(CloseHandle, 1), S(DeleteFileA, 1), S(CreateDirectoryA, 2),
    S(SetFileAttributesA, 2), S(CopyFileA, 3), S(GetCurrentDirectoryA, 2), S(SetCurrentDirectoryA, 1),
    S(GetFullPathNameA, 4), S(GetShortPathNameA, 3), S(GetDriveTypeA, 1), S(GetLogicalDrives, 0),
    S(GetLogicalDriveStringsA, 2), S(GetVolumeInformationA, 8), S(GetDiskFreeSpaceA, 5), S(FindFirstFileA, 2),
    S(FindNextFileA, 2), S(FindClose, 1), S(CreateFileMappingA, 6), S(OpenFileMappingA, 3), S(MapViewOfFile, 5),
    S(UnmapViewOfFile, 1), S(GetOverlappedResult, 4),
    {"kernel32", "GetCommState", CommFail, 2}, {"kernel32", "SetCommState", CommFail, 2},
    {"kernel32", "SetCommTimeouts", CommFail, 2}, {"kernel32", "PurgeComm", CommFail, 2},
    {"kernel32", "EscapeCommFunction", CommFail, 2}, {"kernel32", "GetCommModemStatus", CommFail, 2},
    {"kernel32", "GetCommProperties", CommFail, 2},
};

void kernel32_init(void) {
    t0_ns = now_ns();
    cmdline = host_strdup("Porsche.exe");
    env_a = host_alloc(4); env_w = host_alloc(4);
    register_imports(T, sizeof T / sizeof T[0]);
}
