/* Minimal runtime for function-level differential tests: no Windows APIs.
   Any import call, cpuid/rdtsc, timeout or crash ends the trial with a code. */
#include "cpu.h"
#include "functable.h"
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>
_Thread_local int64_t x87_box[64];
_Thread_local uint32_t x87_box_n;
_Thread_local uint32_t eflags_id;   /* EFLAGS.ID (cpu.h) */

const GuestFunc *GUEST_FUNCS;
unsigned GUEST_FUNCS_COUNT;
static sigjmp_buf jb;
static volatile sig_atomic_t in_call;   /* jb is valid only while a guest call runs */
static char msg[256];
static uint32_t msg_eip;

enum { TR_OK, TR_ABORT, TR_RETMISMATCH, TR_CPUID, TR_UNKNOWN_TARGET, TR_TIMEOUT, TR_NOFUNC, TR_CRASH };

void guest_abort(CPU *c, uint32_t eip, const char *why) {
    msg_eip = eip; snprintf(msg, sizeof msg, "%s", why); siglongjmp(jb, TR_ABORT);
}
void ret_mismatch(CPU *c, uint32_t expected) {
    msg_eip = expected; snprintf(msg, sizeof msg, "ret to %#x, expected %#x", c->ret_to, expected); siglongjmp(jb, TR_RETMISMATCH);
}
void rt_cpuid(CPU *c) { siglongjmp(jb, TR_CPUID); }
void rt_rdtsc(CPU *c) { siglongjmp(jb, TR_CPUID); }
void dispatch(CPU *c, uint32_t t) {
    void (*f)(CPU *) = guest_func_lookup(t);
    if (!f) { msg_eip = t; snprintf(msg, sizeof msg, "unknown target %#x", t); siglongjmp(jb, TR_UNKNOWN_TARGET); }
    f(c);
}
static void on_signal(int s, siginfo_t *si, void *ctx) {
    if (!in_call) {
        if (s == SIGALRM) return;            /* late timer tick after the call ended: ignore */
        /* a host crash outside guest code: exit quietly (no system crash dialog);
           the supervisor records it as a failure of the current function */
        char m[96]; int n = snprintf(m, sizeof m, "FATAL host signal %d outside guest call, addr %p\n", s, si->si_addr);
        write(2, m, n);
        _exit(70);
    }
    if (s != SIGALRM) {
        long off = (long)((uint8_t *)si->si_addr - MEM);
        snprintf(msg, sizeof msg, "host fault at MEM%+ld (%p)", off, si->si_addr);
    }
    siglongjmp(jb, s == SIGALRM ? TR_TIMEOUT : TR_CRASH);
}

unsigned t_sizeof_cpu(void) { return sizeof(CPU); }
const char *t_msg(void) { return msg; }
uint32_t t_msg_eip(void) { return msg_eip; }

uint8_t *t_init(void) {
    GUEST_FUNCS = GUEST_FUNCS_main; GUEST_FUNCS_COUNT = GUEST_FUNCS_main_COUNT;
    {   /* the guest address space at its fixed place (see cpu.h); never over an existing mapping */
        void *m = mmap((void *)MEM_FIXED, (1ull << 32) + 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (m != (void *)MEM_FIXED) { fprintf(stderr, "guest memory could not be mapped at %#llx (got %p)\n", MEM_FIXED, m); _exit(71); }
    }
    static uint8_t altstack[1 << 16];
    stack_t ss = {.ss_sp = altstack, .ss_size = sizeof altstack, .ss_flags = 0};
    sigaltstack(&ss, 0);
    struct sigaction sa = {0};
    sa.sa_sigaction = on_signal; sa.sa_flags = SA_ONSTACK | SA_NODEFER | SA_SIGINFO;
    sigaction(SIGALRM, &sa, 0); sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0);
    sigaction(SIGABRT, &sa, 0); sigaction(SIGILL, &sa, 0); sigaction(SIGFPE, &sa, 0);
    return MEM;
}

int t_call(uint32_t entry, CPU *c, int timeout_ms) {
    void (*f)(CPU *) = guest_func_lookup(entry);
    if (!f) return TR_NOFUNC;
    msg[0] = 0;
    struct itimerval on = {{0, 0}, {timeout_ms / 1000, (timeout_ms % 1000) * 1000}}, off = {{0, 0}, {0, 0}};
    int r = sigsetjmp(jb, 1);
    if (r) { in_call = 0; setitimer(ITIMER_REAL, &off, 0); fesetround(FE_TONEAREST); return r; }
    in_call = 1;
    setitimer(ITIMER_REAL, &on, 0);
    fsync_round(c);
    f(c);
    in_call = 0;
    setitimer(ITIMER_REAL, &off, 0);
    fesetround(FE_TONEAREST);
    return TR_OK;
}

/* Fresh zeroed 4 GB guest space (lazy); the caller restores image/regions. */
void t_reset(void) {
    mmap(MEM, (1ull << 32) + 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1, 0);
}
