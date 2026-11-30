/* Coverage build (debug): which guest functions run in each window of frames.
   tools/cov/build.sh makes build/nfspu_cov; NFS_COV=<dir> writes <dir>/cov_<frame>.txt every
   NFS_COV_EVERY (60) frames, listing the functions entered since the previous file. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define CAP (1 << 20)
static uint32_t set[CAP], cnt[CAP];   /* function address, calls in this window */
static uint64_t t_last;
static int on = -1;
static const char *dir;
static int every = 60;
void cov_hit(uint32_t a) {
    if (on < 0) { dir = getenv("NFS_COV"); on = dir != NULL; const char *e = getenv("NFS_COV_EVERY"); if (e) every = atoi(e); if (every < 1) every = 60; }
    if (!on) return;
    uint32_t h = (a * 2654435761u) >> 12;
    for (;; h = (h + 1) & (CAP - 1)) {
        uint32_t v = __atomic_load_n(&set[h], __ATOMIC_RELAXED);
        if (v == a) { __atomic_fetch_add(&cnt[h], 1, __ATOMIC_RELAXED); return; }
        if (v == 0) { if (__atomic_compare_exchange_n(&set[h], &v, a, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) || v == a) { __atomic_fetch_add(&cnt[h], 1, __ATOMIC_RELAXED); return; } }
    }
}
void cov_frame(int n) {
    if (on <= 0 || n % every) return;
    char p[1200]; snprintf(p, sizeof p, "%s/cov_%05d.txt", dir, n);
    FILE *f = fopen(p, "w");
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
    if (f) fprintf(f, "# seconds %.3f frames %d\n", t_last ? (now - t_last) / 1e9 : 0.0, every);
    t_last = now;
    for (int i = 0; i < CAP; i++) { uint32_t v = __atomic_exchange_n(&set[i], 0, __ATOMIC_RELAXED), k = __atomic_exchange_n(&cnt[i], 0, __ATOMIC_RELAXED); if (v && f) fprintf(f, "%x %u\n", v, k); }
    if (f) fclose(f);
}
