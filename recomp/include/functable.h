#pragma once
#include "cpu.h"

typedef struct GuestFunc {
    uint32_t addr;
    void (*fn)(CPU *);
} GuestFunc;

/* sorted by addr; each module's table is generated as GUEST_FUNCS_<tag> (functable.c in each build/gen dir),
   the runtime merges them into GUEST_FUNCS at startup */
extern const GuestFunc *GUEST_FUNCS;
extern unsigned GUEST_FUNCS_COUNT;
extern const GuestFunc GUEST_FUNCS_main[];
extern const unsigned GUEST_FUNCS_main_COUNT;

static inline void (*guest_func_lookup(uint32_t addr))(CPU *) {
    unsigned lo = 0, hi = GUEST_FUNCS_COUNT;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (GUEST_FUNCS[mid].addr < addr) lo = mid + 1; else hi = mid;
    }
    return (lo < GUEST_FUNCS_COUNT && GUEST_FUNCS[lo].addr == addr) ? GUEST_FUNCS[lo].fn : 0;
}
