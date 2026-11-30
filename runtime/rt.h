/* Host runtime for the recompiled game: replaces the Windows APIs it imports. */
#pragma once
#include "cpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>

/* ---- guest address space layout ---- */
#define IMAGE_BASE   0x00400000u
#define HEAP_LO      0x20000000u   /* HeapAlloc / malloc arena (DLLs load at 0x10000000) */
#define HEAP_HI      0x60000000u
#define VALLOC_LO    0x61000000u   /* VirtualAlloc, thread stacks, file mappings (the Glide driver loads at 0x60000000) */
#define VALLOC_HI    0x7f000000u
#define TEB_BASE     0x7ff00000u   /* one 4 KB TEB per thread, growing up */
#define HOSTDATA     0x7fe00000u   /* strings/structs the runtime hands to the guest */
#define THUNK_BASE   0xfe000000u   /* fake addresses of host functions, 16 bytes apart */
#define THUNK_MAX    65536u
#define CALLBACK_RA  0xfdfffff0u   /* return address used when the host calls guest code */

/* A host implementation of an imported function. a[] are the stack arguments.
   Return value goes to EAX. The thunk pops the return address and, for stdcall, the args. */
typedef uint32_t (*HostFn)(CPU *c, const uint32_t *a);

typedef struct Import {
    const char *dll, *name;
    HostFn fn;          /* NULL: not implemented, aborts with the name when called */
    int nargs;          /* number of 4-byte stack args */
    bool cdecl_;        /* caller cleans the stack (varargs) */
} Import;

/* register a host function and get its guest address */
uint32_t thunk_new(const char *dll, const char *name, HostFn fn, int nargs, bool cdecl_);
/* look up an implementation in the import tables (all DLLs), returns a thunk or 0 */
uint32_t thunk_for(const char *dll, const char *name);
void register_imports(const Import *t, int n);

/* call guest code at addr with args (stdcall or cdecl both work: esp is restored) */
uint32_t call_guest(CPU *c, uint32_t addr, int nargs, const uint32_t *args);

/* thread-local current CPU */
CPU *cur_cpu(void);

/* strings */
static inline char *gstr(uint32_t a) { return a ? (char *)(MEM + a) : NULL; }
/* guest-visible allocations made by the runtime (never freed) */
uint32_t host_alloc(uint32_t size);
uint32_t host_strdup(const char *s);

/* guest heap (shared by HeapAlloc, GlobalAlloc, LocalAlloc) */
uint32_t gheap_alloc(uint32_t size, bool zero);
void gheap_free(uint32_t p);
uint32_t gheap_size(uint32_t p);
uint32_t gheap_realloc(uint32_t p, uint32_t size, bool zero);
uint32_t gvalloc(uint32_t addr, uint32_t size);
void gvfree(uint32_t addr);

/* handles */
enum { H_FREE, H_FILE, H_FIND, H_EVENT, H_MUTEX, H_SEMA, H_THREAD, H_MAPPING, H_MODULE, H_KEY, H_WINDOW, H_SOCKET };
typedef struct Handle { int kind; void *p; } Handle;
uint32_t handle_new(int kind, void *p);
Handle *handle_get(uint32_t h);
void handle_free(uint32_t h);

/* paths: guest path ("C:\\...\\GameData\\X.viv", ".\\fe.txt") -> host path in the game dir */
const char *host_path(const char *guest, char *out, size_t outsz);
extern char GAME_DIR[1024];
extern char SAVE_DIR[1024];

/* last error per thread */
void set_last_error(uint32_t e);
uint32_t get_last_error(void);

/* logging */
extern int rt_trace;
#define LOG(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#define TRACE(...) do { if (rt_trace) LOG(__VA_ARGS__); } while (0)
__attribute__((noreturn)) void fatal(const char *fmt, ...);

/* PE images (the game and recompiled DLLs) */
uint32_t load_pe(const char *host_file);            /* maps at its preferred base, resolves imports */
uint32_t pe_export(uint32_t base, const char *name); /* name or "#ordinal"; 0 if missing */
void pe_attach(CPU *c, uint32_t base);               /* DllMain(DLL_PROCESS_ATTACH) */

/* threads */
extern __thread CPU *tls_cpu;
uint32_t new_teb(uint32_t stack_lo, uint32_t stack_hi, uint32_t *tid);
void run_main_thread(uint32_t entry);
void host_event_loop(void) __attribute__((noreturn));   /* user32.c, runs on the host main thread */
void host_video_init(void);
CPU *guest_cpu_new(uint32_t stack);
static inline uint32_t cur_tid(CPU *c) { return rd32(c->fs_base + 0x24); }

/* the guest sees the game directory as this path */
#define GUEST_ROOT "C:\\NFS5"

/* per-DLL import tables */
void kernel32_init(void);
void user32_init(void);
void misc_init(void);
void registry_init(void);

/* ---- COM objects: guest struct {vtbl, host id}; methods are stdcall thunks with `this` first ---- */
typedef struct ComM { const char *name; HostFn fn; int nargs; } ComM;   /* nargs includes `this`; fn NULL = abort */
uint32_t com_vtbl(const char *iface, const ComM *m, int n);
uint32_t com_new(uint32_t vtbl, void *host);
void *com_host(uint32_t obj);
#define COM_OK 0u
#define E_NOINTERFACE 0x80004002u
#define E_FAIL_ 0x80004005u
static inline bool guid_eq(uint32_t g, uint32_t d1, uint16_t d2, uint16_t d3, uint64_t d4be) {
    if (rd32(g) != d1 || rd16(g + 4) != d2 || rd16(g + 6) != d3) return false;
    for (int i = 0; i < 8; i++) if (MEM[g + 8 + i] != (uint8_t)(d4be >> (56 - 8 * i))) return false;
    return true;
}
void dinput_init(void);
void ddraw_init(void);
void dsound_init(void);
void glide_init(void);
