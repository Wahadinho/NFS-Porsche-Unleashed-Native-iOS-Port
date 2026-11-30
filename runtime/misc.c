/* WINMM timers/joystick, VERSION, SHELL32, GDI32, the EA updater (mrbupd). */
#include "rt.h"
#include <pthread.h>
#include <unistd.h>
#include <time.h>

#define K(name) static uint32_t name(CPU *c, const uint32_t *a)

/* ---- WINMM ---- */
K(timeGetDevCaps) { wr32(a[0], 1); wr32(a[0] + 4, 1000000); return 0; }
K(timeBeginPeriod) { return 0; }
K(timeEndPeriod) { return 0; }

/* All multimedia timers run on one host thread with its own guest context, like winmm's timer thread. */
typedef struct Timer { uint32_t id, delay, cb, user, flags; uint64_t due; bool used; } Timer;
#define NTIMERS 256
static Timer timers[NTIMERS];
static uint32_t next_id = 1;
static pthread_mutex_t tm_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tm_cond = PTHREAD_COND_INITIALIZER;
static pthread_t tm_thread;
static volatile uint32_t tm_running_id;   /* timer whose callback is executing */
static uint64_t mono(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static void *timer_main(void *arg) {
    CPU *cpu = guest_cpu_new(0x40000);
    tls_cpu = cpu;
    pthread_mutex_lock(&tm_lock);
    for (;;) {
        Timer *next = NULL;
        for (int i = 0; i < NTIMERS; i++)
            if (timers[i].used && (!next || timers[i].due < next->due)) next = &timers[i];
        if (!next) { pthread_cond_wait(&tm_cond, &tm_lock); continue; }
        uint64_t now = mono();
        if (next->due > now) {
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            uint64_t ns = ts.tv_nsec + (next->due - now);
            ts.tv_sec += ns / 1000000000; ts.tv_nsec = ns % 1000000000;
            pthread_cond_timedwait(&tm_cond, &tm_lock, &ts);
            continue;
        }
        Timer t = *next;
        if (t.flags & 1) next->due += (uint64_t)t.delay * 1000000;   /* periodic */
        else next->used = false;                                      /* one-shot: slot is free again */
        tm_running_id = t.id;
        pthread_mutex_unlock(&tm_lock);
        if (t.flags & 0x10) fatal("timeSetEvent with an event handle is not supported");
        uint32_t args[5] = {t.id, 0, t.user, 0, 0};
        call_guest(cpu, t.cb, 5, args);
        pthread_mutex_lock(&tm_lock);
        tm_running_id = 0;
        pthread_cond_broadcast(&tm_cond);
    }
    return NULL;
}
K(timeSetEvent) {   /* (delay, resolution, callback, user, flags) */
    pthread_mutex_lock(&tm_lock);
    if (!tm_thread) {
        pthread_attr_t at; pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 64u << 20);
        pthread_create(&tm_thread, &at, timer_main, NULL);
    }
    int i;
    for (i = 0; i < NTIMERS && timers[i].used; i++) {}
    if (i == NTIMERS) fatal("too many multimedia timers");
    uint32_t id = next_id++;
    { static int lg = -1; if (lg < 0) lg = getenv("NFS_TIMELOG") ? 20 : 0;   /* debug: the first timers */
      if (lg > 0) { lg--; LOG("timeSetEvent(delay %u ms, res %u, callback %#x, user %#x, flags %#x) from %#x -> id %u", a[0], a[1], a[2], a[3], a[4], rd32(c->r[ESP]), id); } }
    timers[i] = (Timer){id, a[0] ? a[0] : 1, a[2], a[3], a[4], mono() + (uint64_t)(a[0] ? a[0] : 1) * 1000000, true};
    pthread_cond_broadcast(&tm_cond);
    pthread_mutex_unlock(&tm_lock);
    return id;
}
K(timeKillEvent) {
    pthread_mutex_lock(&tm_lock);
    uint32_t r = 97;   /* MMSYSERR_INVALPARAM */
    for (int i = 0; i < NTIMERS; i++)
        if (timers[i].used && timers[i].id == a[0]) { timers[i].used = false; r = 0; }
    /* like winmm: wait until a running callback of this timer finishes (unless called from it) */
    while (tm_running_id == a[0] && !pthread_equal(pthread_self(), tm_thread)) pthread_cond_wait(&tm_cond, &tm_lock);
    pthread_mutex_unlock(&tm_lock);
    return r;
}
K(joyGetNumDevs) { return 16; }
K(joyGetDevCapsA) { return 167; }   /* JOYERR_UNPLUGGED */
K(joyGetPosEx) { return 167; }

/* ---- VERSION: no version resource needed ---- */
K(GetFileVersionInfoSizeA) { if (a[1]) wr32(a[1], 0); set_last_error(1813); return 0; }
K(GetFileVersionInfoA) { return 0; }
K(VerQueryValueA) { return 0; }

/* ---- SHELL32 ---- */
K(ShellExecuteA) { LOG("ShellExecuteA(%s %s) ignored", gstr(a[1]) ?: "", gstr(a[2]) ?: ""); return 2; }

/* ---- GDI32 ---- */
K(GetStockObject) { return 0x8000 + a[0]; }
K(GetDeviceCaps) {
    switch (a[1]) {
    case 8: return 640;    /* HORZRES */
    case 10: return 480;   /* VERTRES */
    case 12: return 32;    /* BITSPIXEL */
    case 14: return 1;     /* PLANES */
    case 116: return 60;   /* VREFRESH */
    default: return 0;
    }
}

/* ---- WSOCK32 (imported by ordinal): networking disabled, sockets cannot be created ---- */
K(WSAStartup) {
    uint32_t p = a[1];
    memset(MEM + p, 0, 400);
    wr16(p, 0x0101); wr16(p + 2, 0x0101);
    strcpy((char *)MEM + p + 4, "nfspu sockets (disabled)");
    return 0;
}
static uint32_t wsa_error = 0;
K(WSAGetLastError) { return wsa_error; }
K(sock_fail) { wsa_error = 10050; return 0xffffffffu; }   /* WSAENETDOWN */
K(sock_zero) { return 0; }
K(ws_htons) { return ((a[0] & 0xff) << 8) | ((a[0] >> 8) & 0xff); }
K(ws_htonl) { return __builtin_bswap32(a[0]); }
K(ws_gethostname) { if (a[1] < 10) return 0xffffffffu; strcpy(gstr(a[0]), "localhost"); return 0; }
K(ws_inet_addr) {
    unsigned b[4];
    if (sscanf(gstr(a[0]), "%u.%u.%u.%u", &b[0], &b[1], &b[2], &b[3]) != 4) return 0xffffffffu;
    return b[0] | b[1] << 8 | b[2] << 16 | b[3] << 24;
}
static uint32_t ntoa_buf;
K(ws_inet_ntoa) {
    if (!ntoa_buf) ntoa_buf = host_alloc(16);
    snprintf(gstr(ntoa_buf), 16, "%u.%u.%u.%u", a[0] & 255, a[0] >> 8 & 255, a[0] >> 16 & 255, a[0] >> 24);
    return ntoa_buf;
}

/* ---- GDI32 pixel formats for the GL driver: one 32-bit RGBA, 24-bit depth, 8-bit stencil format ---- */
K(ChoosePixelFormat) { return 1; }
K(SetPixelFormat) { return 1; }
K(GetPixelFormat) { return 1; }
K(DescribePixelFormat) {   /* (hdc, index, size, pfd) */
    if (a[3]) {
        uint32_t p = a[3];
        memset(MEM + p, 0, 40);
        wr16(p, 40); wr16(p + 2, 1);
        wr32(p + 4, 0x4 | 0x20 | 0x1);   /* DRAW_TO_WINDOW | SUPPORT_OPENGL | DOUBLEBUFFER */
        MEM[p + 8] = 0; MEM[p + 9] = 32;  /* RGBA, 32 bits */
        MEM[p + 10] = 8; MEM[p + 11] = 16; MEM[p + 12] = 8; MEM[p + 13] = 8; MEM[p + 14] = 8; MEM[p + 15] = 0;
        MEM[p + 16] = 8; MEM[p + 17] = 24;
        MEM[p + 23] = 24; MEM[p + 24] = 8;
    }
    return 1;
}
static uint16_t gamma_ramp[3 * 256];
K(GetDeviceGammaRamp) {
    if (!gamma_ramp[255]) for (int i = 0; i < 256; i++) gamma_ramp[i] = gamma_ramp[256 + i] = gamma_ramp[512 + i] = i * 257;
    memcpy(MEM + a[1], gamma_ramp, sizeof gamma_ramp);
    return 1;
}
K(SetDeviceGammaRamp) { memcpy(gamma_ramp, MEM + a[1], sizeof gamma_ramp); return 1; }

/* ---- MSVCRT (cdecl) for the GL driver ---- */
int guest_format(char *out, int cap, const char *f, const uint32_t *args);
static inline double arg_d(const uint32_t *a) { uint64_t v = a[0] | (uint64_t)a[1] << 32; double d; memcpy(&d, &v, 8); return d; }
K(crt_malloc) { return gheap_alloc(a[0] ? a[0] : 1, false); }
K(crt_free) { gheap_free(a[0]); return 0; }
K(crt_atoi) { return (uint32_t)atoi(gstr(a[0])); }
K(crt_ceil) { fpush(c, ceil(arg_d(a))); return 0; }      /* result in ST(0) */
K(crt_floor) { fpush(c, floor(arg_d(a))); return 0; }
K(crt_CIpow) { double y = ST(0); fpop(c); double x = ST(0); ST(0) = pow(x, y); return 0; }   /* _CIpow: args on the x87 stack */
K(crt_CItan) { ST(0) = tan(ST(0)); return 0; }                                        /* _CItan: arg in ST(0) */
K(crt_CIatan2) { double x = ST(0); fpop(c); ST(0) = atan2(ST(0), x); return 0; }    /* _CIatan2(y=ST1, x=ST0) */
K(crt_strchr) { char *r = strchr(gstr(a[0]), (int)(a[1] & 255)); return r ? (uint32_t)((uint8_t *)r - MEM) : 0; }
K(crt_stricmp) { return (uint32_t)strcasecmp(gstr(a[0]), gstr(a[1])); }
K(crt_memcpy) { memmove(MEM + a[0], MEM + a[1], a[2]); return a[0]; }
K(crt_memset) { memset(MEM + a[0], a[1], a[2]); return a[0]; }
K(crt_sprintf) { return guest_format(gstr(a[0]), 4096, gstr(a[1]), a + 2); }
K(crt_strrchr) { char *r = strrchr(gstr(a[0]), (int)(a[1] & 255)); return r ? (uint32_t)((uint8_t *)r - MEM) : 0; }
K(crt_strstr) { char *r = strstr(gstr(a[0]), gstr(a[1])); return r ? (uint32_t)((uint8_t *)r - MEM) : 0; }

/* ---- EA online updater: never available ---- */
K(mrb_zero) { return 0; }

#define S(d, n, k) {d, #n, n, k, false}
static const Import T[] = {
    S("winmm", timeGetDevCaps, 2), S("winmm", timeBeginPeriod, 1), S("winmm", timeEndPeriod, 1),
    S("winmm", timeSetEvent, 5), S("winmm", timeKillEvent, 1), S("winmm", joyGetNumDevs, 0),
    S("winmm", joyGetDevCapsA, 3), S("winmm", joyGetPosEx, 2),
    S("version", GetFileVersionInfoSizeA, 2), S("version", GetFileVersionInfoA, 4), S("version", VerQueryValueA, 4),
    S("shell32", ShellExecuteA, 6), S("gdi32", GetStockObject, 1), S("gdi32", GetDeviceCaps, 2),
    {"wsock32", "#115", WSAStartup, 2}, {"wsock32", "#116", sock_zero, 0}, {"wsock32", "#111", WSAGetLastError, 0},
    {"wsock32", "#23", sock_fail, 3}, {"wsock32", "#1", sock_fail, 3}, {"wsock32", "#2", sock_fail, 3},
    {"wsock32", "#3", sock_zero, 1}, {"wsock32", "#4", sock_fail, 3}, {"wsock32", "#6", sock_fail, 3},
    {"wsock32", "#7", sock_fail, 5}, {"wsock32", "#8", ws_htonl, 1}, {"wsock32", "#9", ws_htons, 1},
    {"wsock32", "#10", ws_inet_addr, 1}, {"wsock32", "#11", ws_inet_ntoa, 1}, {"wsock32", "#12", sock_fail, 3},
    {"wsock32", "#13", sock_fail, 2}, {"wsock32", "#14", ws_htonl, 1}, {"wsock32", "#15", ws_htons, 1},
    {"wsock32", "#16", sock_fail, 4}, {"wsock32", "#17", sock_fail, 6}, {"wsock32", "#18", sock_fail, 5},
    {"wsock32", "#19", sock_fail, 4}, {"wsock32", "#20", sock_fail, 6}, {"wsock32", "#21", sock_fail, 5},
    {"wsock32", "#22", sock_fail, 2}, {"wsock32", "#52", sock_zero, 1}, {"wsock32", "#57", ws_gethostname, 2},
    {"wsock32", "#151", sock_zero, 2},
    S("gdi32", ChoosePixelFormat, 2), S("gdi32", SetPixelFormat, 3), S("gdi32", GetPixelFormat, 1),
    S("gdi32", DescribePixelFormat, 4), S("gdi32", GetDeviceGammaRamp, 2), S("gdi32", SetDeviceGammaRamp, 2),
    {"msvcrt", "malloc", crt_malloc, 1, true}, {"msvcrt", "free", crt_free, 1, true}, {"msvcrt", "atoi", crt_atoi, 1, true},
    {"msvcrt", "ceil", crt_ceil, 2, true}, {"msvcrt", "floor", crt_floor, 2, true}, {"msvcrt", "_CIpow", crt_CIpow, 0, true},
    {"msvcrt", "memcpy", crt_memcpy, 3, true}, {"msvcrt", "memset", crt_memset, 3, true},
    {"msvcrt", "sprintf", crt_sprintf, 2, true}, {"msvcrt", "strrchr", crt_strrchr, 2, true},
    {"msvcrt", "strstr", crt_strstr, 2, true}, {"msvcrt", "_CItan", crt_CItan, 0, true},
    {"msvcrt", "_CIatan2", crt_CIatan2, 0, true}, {"msvcrt", "strchr", crt_strchr, 2, true},
    {"msvcrt", "_stricmp", crt_stricmp, 2, true},
    {"mrbupd", "mrbInitUpdate", mrb_zero, 0, true}, {"mrbupd", "mrbIsRepairNeeded", mrb_zero, 0, true},
    {"mrbupd", "mrbIsUpdateAvailable", mrb_zero, 0, true}, {"mrbupd", "mrbIsPrepareNeeded", mrb_zero, 0, true},
    {"mrbupd", "mrbTermUpdate", mrb_zero, 0, true},
};
void gl_init(void);
void misc_init(void) { register_imports(T, sizeof T / sizeof T[0]); gl_init(); }
