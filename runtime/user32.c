#include <TargetConditionals.h>
#include "touch_ios.h"
/* USER32 replacement: one SDL window per guest window, a message queue, keyboard/mouse state.
   SDL video and events live on the host main thread; guest threads post requests to it. */
#include "rt.h"
#include "input.h"
#include <pthread.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>
#include <math.h>

#define K(name) static uint32_t name(CPU *c, const uint32_t *a)

volatile uint8_t vk_down[256], dik_down[256];
volatile int mouse_x, mouse_y, mouse_dx, mouse_dy, mouse_dz;
volatile uint8_t mouse_btn[3];
SDL_Gamepad *volatile pads[MAX_PADS];
KeyEv keyev[KEYEV_N];
volatile uint32_t keyev_count;
void keyev_push(uint8_t dik, bool down) {
    uint32_t n = keyev_count;
    keyev[n % KEYEV_N] = (KeyEv){dik, down, (uint32_t)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000), n + 1};
    __atomic_store_n(&keyev_count, n + 1, __ATOMIC_RELEASE);
}

enum { WM_CREATE = 1, WM_DESTROY = 2, WM_SIZE = 5, WM_ACTIVATE = 6, WM_SETFOCUS = 7, WM_KILLFOCUS = 8, WM_PAINT = 0xf,
       WM_CLOSE = 0x10, WM_QUIT = 0x12, WM_SHOWWINDOW = 0x18, WM_ACTIVATEAPP = 0x1c, WM_SETCURSOR = 0x20,
       WM_NCCREATE = 0x81, WM_KEYDOWN = 0x100, WM_KEYUP = 0x101, WM_CHAR = 0x102, WM_SYSKEYDOWN = 0x104,
       WM_SYSKEYUP = 0x105, WM_MOUSEMOVE = 0x200, WM_LBUTTONDOWN = 0x201, WM_LBUTTONUP = 0x202,
       WM_RBUTTONDOWN = 0x204, WM_RBUTTONUP = 0x205 };

/* ---------------- windows ---------------- */
typedef struct Win { uint32_t hwnd, wndproc, style, exstyle, x, y, w, h, tid; SDL_Window *sdl; char title[128]; } Win;
static Win wins[16];
static int nwins;
#define HWND_DESKTOP 0x10010u
static Win *win_get(uint32_t h) {
    for (int i = 0; i < nwins; i++) if (wins[i].hwnd == h) return &wins[i];
    return NULL;
}
SDL_Window *main_sdl_window(void) { return nwins ? wins[0].sdl : NULL; }
static int disp_w = 640, disp_h = 480;
/* the game's render size is its display mode (the window may carry frame adjustments) */
void main_window_size(int *w, int *h) { *w = disp_w; *h = disp_h; }
void game_set_mode(int w, int h) { disp_w = w; disp_h = h; LOG("display mode %dx%d", w, h); }

typedef struct Cls { char name[64]; uint32_t wndproc; } Cls;
static Cls classes[32];
static int ncls;

/* ---------------- message queue (all guest windows) ---------------- */
typedef struct Msg { uint32_t hwnd, msg, w, l, time, x, y; } Msg;
#define QN 4096
static Msg q[QN];
static unsigned qh, qt;
static pthread_mutex_t ql = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t qc = PTHREAD_COND_INITIALIZER;
static uint64_t t0;
static uint32_t ms_now(void) { return (uint32_t)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000); }

static void post(uint32_t hwnd, uint32_t msg, uint32_t w, uint32_t l) {
    pthread_mutex_lock(&ql);
    if (qt - qh < QN) q[qt++ % QN] = (Msg){hwnd, msg, w, l, ms_now(), mouse_x, mouse_y};
    pthread_cond_broadcast(&qc);
    pthread_mutex_unlock(&ql);
}
static uint32_t call_wndproc(CPU *c, Win *w, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (!w || !w->wndproc) return 0;
    uint32_t args[4] = {w->hwnd, msg, wp, lp};
    return call_guest(c, w->wndproc, 4, args);
}

/* ---------------- host main thread ---------------- */
static void run_on_main(void (*f)(void *), void *p) {
    if (!SDL_RunOnMainThread(f, p, true)) fatal("SDL_RunOnMainThread: %s", SDL_GetError());
}
typedef struct WinReq { Win *w; } WinReq;
bool renderer_metal(void);
static void main_create_window(void *p) {
    Win *w = ((WinReq *)p)->w;
    int sw = w->w * 2, sh = w->h * 2;
    const SDL_DisplayMode *dm = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
    if (dm && (sw > dm->w * 9 / 10 || sh > dm->h * 9 / 10)) {
        double k = fmin(dm->w * 0.9 / sw, dm->h * 0.9 / sh);
        sw = (int)(sw * k); sh = (int)(sh * k);
    }
    w->sdl = SDL_CreateWindow(w->title, sw, sh, SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_RESIZABLE | (renderer_metal() ? SDL_WINDOW_METAL : SDL_WINDOW_OPENGL));
    if (!w->sdl) fatal("SDL_CreateWindow: %s", SDL_GetError());
}
static void main_resize_window(void *p) {
    Win *w = ((WinReq *)p)->w;
    if (w->sdl) SDL_SetWindowSize(w->sdl, w->w * 2, w->h * 2);
}
static void main_show(void *p) {
    Win *w = ((WinReq *)p)->w;
    if (w->sdl) { SDL_ShowWindow(w->sdl); if (!getenv("NFS_INJECT")) SDL_RaiseWindow(w->sdl); }
}
static int cursor_count;   /* the game's ShowCursor counter: hidden while < 0 */
static void main_cursor_show(void *p) { SDL_ShowCursor(); }
static void main_cursor_hide(void *p) { SDL_HideCursor(); }

void host_video_init(void) {
    t0 = ms_now();
    if (getenv("NFS_INJECT")) {
        /* scripted test runs: never take the focus from the app the user is working or playing in */
        SDL_SetHint(SDL_HINT_MAC_BACKGROUND_APP, "1");
    }
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMEPAD | SDL_INIT_AUDIO)) fatal("SDL_Init: %s", SDL_GetError());
    /* legacy (compatibility) OpenGL 2.1: the THRASH driver uses the fixed-function pipeline */
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
}

extern volatile int hud_on;
extern volatile int lock60;
static void key_event(SDL_KeyboardEvent *e, bool down) {
    if (down && (e->mod & SDL_KMOD_GUI) && e->scancode == SDL_SCANCODE_J) { hud_on = hud_on <= 0; return; }   /* Cmd+J: HUD */
    if (down && (e->mod & SDL_KMOD_GUI) && e->scancode == SDL_SCANCODE_L) { lock60 = lock60 <= 0; return; }   /* Cmd+L: even 60 FPS */
    if (down && (e->mod & SDL_KMOD_GUI) && e->scancode == SDL_SCANCODE_F && nwins && wins[0].sdl) {     /* Cmd+F: full screen */
        SDL_SetWindowFullscreen(wins[0].sdl, !(SDL_GetWindowFlags(wins[0].sdl) & SDL_WINDOW_FULLSCREEN));
        return;
    }
    KeyMap m = key_map(e->scancode);
    /* Cmd shortcuts are for the Mac, not the game; but a release always goes through (Shift let go
       while Cmd is still held, as in Cmd+Shift+4, would otherwise stay pressed for the game) */
    if (down && (e->mod & SDL_KMOD_GUI)) return;
    if (!down && !(m.vk && vk_down[m.vk]) && !(m.dik && dik_down[m.dik])) return;   /* never pressed for the game */
    if (m.vk) vk_down[m.vk] = down;
    if (m.dik && dik_down[m.dik] != down) keyev_push(m.dik, down);
    if (m.dik) dik_down[m.dik] = down;
    if (!nwins || !m.vk) return;
    uint32_t l = 1 | ((uint32_t)(m.dik & 0x7f) << 16) | ((m.dik & 0x80) ? 1u << 24 : 0) | (down ? (e->repeat ? 1u << 30 : 0) : 3u << 30);
    bool alt = vk_down[0x12];
    post(wins[0].hwnd, down ? (alt ? WM_SYSKEYDOWN : WM_KEYDOWN) : (alt ? WM_SYSKEYUP : WM_KEYUP), m.vk, l);
    /* the character, as Windows' TranslateMessage makes it from a key press (typing a player name, prices):
       the key as the keyboard layout and Shift / Caps Lock give it; Backspace, Tab, Enter and Esc too */
    if (down && !alt && !(e->mod & SDL_KMOD_CTRL)) {
        uint32_t ch = 0;
        switch (e->scancode) {
        case SDL_SCANCODE_BACKSPACE: ch = 8; break;
        case SDL_SCANCODE_TAB: ch = 9; break;
        case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: ch = 13; break;
        case SDL_SCANCODE_ESCAPE: ch = 27; break;
        default: {
            SDL_Keycode k = SDL_GetKeyFromScancode(e->scancode, e->mod & (SDL_KMOD_SHIFT | SDL_KMOD_CAPS), false);
            if (k >= 32 && k < 127) ch = (uint32_t)k;
        }
        }
        if (ch) post(wins[0].hwnd, WM_CHAR, ch, l);
    }
}
static void mouse_pos(float x, float y) {
    if (!nwins || !wins[0].sdl) return;
    /* the image is letterboxed into the window (see gl.c present): map through the same rectangle */
    int ww, wh; SDL_GetWindowSize(wins[0].sdl, &ww, &wh);
    double sc = fmin((double)ww / disp_w, (double)wh / disp_h);
    double ox = (ww - disp_w * sc) / 2, oy = (wh - disp_h * sc) / 2;
    int mx = (int)((x - ox) / sc), my = (int)((y - oy) / sc);
    mouse_x = mx < 0 ? 0 : mx >= disp_w ? disp_w - 1 : mx;
    mouse_y = my < 0 ? 0 : my >= disp_h ? disp_h - 1 : my;
}
/* wParam of mouse messages: MK_LBUTTON 1, MK_RBUTTON 2, MK_SHIFT 4, MK_CONTROL 8, MK_MBUTTON 0x10 */
static uint32_t mk_state(void) {
    return (mouse_btn[0] ? 1 : 0) | (mouse_btn[1] ? 2 : 0) | (vk_down[0x10] ? 4 : 0) | (vk_down[0x11] ? 8 : 0) | (mouse_btn[2] ? 0x10 : 0);
}

static void vpad_press(int button);
static void vpad_axis(int axis, int value);
#define INJ_ID 0xfeed   /* injected mouse events; with NFS_INJECT the real mouse is ignored */
static bool inj;
/* debug: NFS_INJECT=1 feeds scripted input after the menu is up (mouse moves, clicks, keys) */
static void inject(uint64_t ms) {
    static int step;
    static float last_x, last_y;
    typedef struct { uint64_t at; int kind, a, b; } Step;
    /* NFS_INJECT=2: the options screen (controls), moving the virtual pad's right stick (NFS_VPAD=1) */
    static const Step script2[] = {
        {18000, 0, 561, 702}, {18300, 1, 1, 0}, {18500, 1, 0, 0},      /* continue (profile) */
        {22000, 0, 839, 819}, {22300, 1, 1, 0}, {22500, 1, 0, 0},      /* options... */
        {24500, 0, 403, 21}, {24800, 1, 1, 0}, {25000, 1, 0, 0},       /* controllers tab */
        {26500, 0, 458, 608}, {26800, 1, 1, 0}, {27000, 1, 0, 0},      /* "cameras" binding */
        {28000, 5, SDL_GAMEPAD_AXIS_RIGHTX, 32767}, {29500, 5, SDL_GAMEPAD_AXIS_RIGHTX, 0},   /* right stick right */
        {40000, 0, 0, 0},
    };
    static const Step script[] = {
        {18000, 0, 561, 702}, {18300, 1, 1, 0}, {18500, 1, 0, 0},      /* continue (profile) */
        {22000, 0, 403, 96}, {22300, 1, 1, 0}, {22500, 1, 0, 0},       /* singleplayer */
        {25000, 0, 560, 460}, {25300, 1, 1, 0}, {25500, 1, 0, 0},      /* quick race */
        {27000, 0, 1057, 225}, {27300, 1, 1, 0}, {27500, 1, 0, 0},     /* opponents dropdown */
        {28500, 0, 922, 425}, {28800, 1, 1, 0}, {29000, 1, 0, 0},      /* 7 opponents */
        {31000, 0, 623, 819}, {31300, 1, 1, 0}, {31500, 1, 0, 0},      /* RACE */
        {33000, 4, SDL_SCANCODE_UP, 1},   /* throttle held */
        {45000, 4, SDL_SCANCODE_C, 1}, {45200, 4, SDL_SCANCODE_C, 0}, {48000, 4, SDL_SCANCODE_C, 1}, {48200, 4, SDL_SCANCODE_C, 0}, {51000, 4, SDL_SCANCODE_C, 1}, {51200, 4, SDL_SCANCODE_C, 0}, {54000, 4, SDL_SCANCODE_C, 1}, {54200, 4, SDL_SCANCODE_C, 0}, {57000, 4, SDL_SCANCODE_C, 1}, {57200, 4, SDL_SCANCODE_C, 0}, {60000, 4, SDL_SCANCODE_C, 1}, {60200, 4, SDL_SCANCODE_C, 0},   /* camera every 3 s */
        /* steering left/right continuously */
        {45500, 4, SDL_SCANCODE_LEFT, 1}, {46100, 4, SDL_SCANCODE_LEFT, 0}, {46200, 4, SDL_SCANCODE_RIGHT, 1}, {46800, 4, SDL_SCANCODE_RIGHT, 0},
        {47000, 4, SDL_SCANCODE_LEFT, 1}, {47600, 4, SDL_SCANCODE_LEFT, 0}, {47700, 4, SDL_SCANCODE_RIGHT, 1}, {48300, 4, SDL_SCANCODE_RIGHT, 0},
        {48500, 4, SDL_SCANCODE_LEFT, 1}, {49100, 4, SDL_SCANCODE_LEFT, 0}, {49200, 4, SDL_SCANCODE_RIGHT, 1}, {49800, 4, SDL_SCANCODE_RIGHT, 0},
        {50000, 4, SDL_SCANCODE_LEFT, 1}, {50600, 4, SDL_SCANCODE_LEFT, 0}, {50700, 4, SDL_SCANCODE_RIGHT, 1}, {51300, 4, SDL_SCANCODE_RIGHT, 0},
        {51500, 4, SDL_SCANCODE_LEFT, 1}, {52100, 4, SDL_SCANCODE_LEFT, 0}, {52200, 4, SDL_SCANCODE_RIGHT, 1}, {52800, 4, SDL_SCANCODE_RIGHT, 0},
        {53000, 4, SDL_SCANCODE_LEFT, 1}, {53600, 4, SDL_SCANCODE_LEFT, 0}, {53700, 4, SDL_SCANCODE_RIGHT, 1}, {54300, 4, SDL_SCANCODE_RIGHT, 0},
        {54500, 4, SDL_SCANCODE_LEFT, 1}, {55100, 4, SDL_SCANCODE_LEFT, 0}, {55200, 4, SDL_SCANCODE_RIGHT, 1}, {55800, 4, SDL_SCANCODE_RIGHT, 0},
        {56000, 4, SDL_SCANCODE_LEFT, 1}, {56600, 4, SDL_SCANCODE_LEFT, 0}, {56700, 4, SDL_SCANCODE_RIGHT, 1}, {57300, 4, SDL_SCANCODE_RIGHT, 0},
        {57500, 4, SDL_SCANCODE_LEFT, 1}, {58100, 4, SDL_SCANCODE_LEFT, 0}, {58200, 4, SDL_SCANCODE_RIGHT, 1}, {58800, 4, SDL_SCANCODE_RIGHT, 0},
        {59000, 4, SDL_SCANCODE_LEFT, 1}, {59600, 4, SDL_SCANCODE_LEFT, 0}, {59700, 4, SDL_SCANCODE_RIGHT, 1}, {60300, 4, SDL_SCANCODE_RIGHT, 0},
        {60500, 4, SDL_SCANCODE_LEFT, 1}, {61100, 4, SDL_SCANCODE_LEFT, 0}, {61200, 4, SDL_SCANCODE_RIGHT, 1}, {61800, 4, SDL_SCANCODE_RIGHT, 0},
        {62000, 4, SDL_SCANCODE_LEFT, 1}, {62600, 4, SDL_SCANCODE_LEFT, 0}, {62700, 4, SDL_SCANCODE_RIGHT, 1}, {63300, 4, SDL_SCANCODE_RIGHT, 0},
        {63500, 4, SDL_SCANCODE_LEFT, 1}, {64100, 4, SDL_SCANCODE_LEFT, 0}, {64200, 4, SDL_SCANCODE_RIGHT, 1}, {64800, 4, SDL_SCANCODE_RIGHT, 0},
        {65000, 4, SDL_SCANCODE_LEFT, 1}, {65600, 4, SDL_SCANCODE_LEFT, 0}, {65700, 4, SDL_SCANCODE_RIGHT, 1}, {66300, 4, SDL_SCANCODE_RIGHT, 0},
        {66500, 4, SDL_SCANCODE_LEFT, 1}, {67100, 4, SDL_SCANCODE_LEFT, 0}, {67200, 4, SDL_SCANCODE_RIGHT, 1}, {67800, 4, SDL_SCANCODE_RIGHT, 0},
        {68000, 4, SDL_SCANCODE_LEFT, 1}, {68600, 4, SDL_SCANCODE_LEFT, 0}, {68700, 4, SDL_SCANCODE_RIGHT, 1}, {69300, 4, SDL_SCANCODE_RIGHT, 0},
        {69500, 4, SDL_SCANCODE_LEFT, 1}, {70100, 4, SDL_SCANCODE_LEFT, 0}, {70200, 4, SDL_SCANCODE_RIGHT, 1}, {70800, 4, SDL_SCANCODE_RIGHT, 0},
        {71000, 4, SDL_SCANCODE_LEFT, 1}, {71600, 4, SDL_SCANCODE_LEFT, 0}, {71700, 4, SDL_SCANCODE_RIGHT, 1}, {72300, 4, SDL_SCANCODE_RIGHT, 0},
        {72500, 4, SDL_SCANCODE_LEFT, 1}, {73100, 4, SDL_SCANCODE_LEFT, 0}, {73200, 4, SDL_SCANCODE_RIGHT, 1}, {73800, 4, SDL_SCANCODE_RIGHT, 0},
        {74000, 4, SDL_SCANCODE_LEFT, 1}, {74600, 4, SDL_SCANCODE_LEFT, 0}, {74700, 4, SDL_SCANCODE_RIGHT, 1}, {75300, 4, SDL_SCANCODE_RIGHT, 0},
        {75500, 4, SDL_SCANCODE_LEFT, 1}, {76100, 4, SDL_SCANCODE_LEFT, 0}, {76200, 4, SDL_SCANCODE_RIGHT, 1}, {76800, 4, SDL_SCANCODE_RIGHT, 0},
        {77000, 4, SDL_SCANCODE_LEFT, 1}, {77600, 4, SDL_SCANCODE_LEFT, 0}, {77700, 4, SDL_SCANCODE_RIGHT, 1}, {78300, 4, SDL_SCANCODE_RIGHT, 0},
        {78500, 4, SDL_SCANCODE_LEFT, 1}, {79100, 4, SDL_SCANCODE_LEFT, 0}, {79200, 4, SDL_SCANCODE_RIGHT, 1}, {79800, 4, SDL_SCANCODE_RIGHT, 0},
    };
    /* NFS_INJECT=3: calibration, relative mouse moves only (xrel/yrel taken from a, b) */
    static const Step script3[] = {
        {17000, 6, 0, 0}, {18000, 6, 100, 0}, {19000, 6, 0, 100}, {20000, 6, -50, -50}, {30000, 6, 0, 0},
    };
    /* NFS_INJECT=4: full screen on at 8 s, off at 20 s (window/drawable resize checks) */
    static const Step script4[] = { {8000, 7, 0, 0}, {20000, 7, 0, 0}, {40000, 6, 0, 0} };
    /* NFS_INJECT=6: typing check, "create player" on the profile screen and a typed name */
    static const Step script6[] = {
        {18000, 0, 560, 619}, {18300, 1, 1, 0}, {18500, 1, 0, 0},      /* create player */
        {21000, 2, SDL_SCANCODE_W, 0}, {21200, 2, SDL_SCANCODE_A, 0}, {21400, 2, SDL_SCANCODE_S, 0}, {21600, 2, SDL_SCANCODE_D, 0},
        {21800, 2, SDL_SCANCODE_1, 0}, {22000, 2, SDL_SCANCODE_BACKSPACE, 0}, {22200, 2, SDL_SCANCODE_X, 0},
        {40000, 6, 0, 0},
    };
    /* NFS_INJECT=7: remapping check, controls screen, "cameras" binding, then the W key */
    static const Step script7[] = {
        {18000, 0, 561, 702}, {18300, 1, 1, 0}, {18500, 1, 0, 0},      /* continue (profile) */
        {22000, 0, 839, 819}, {22300, 1, 1, 0}, {22500, 1, 0, 0},      /* options... */
        {24500, 0, 403, 21}, {24800, 1, 1, 0}, {25000, 1, 0, 0},       /* controllers tab */
        {26500, 0, 458, 608}, {26800, 1, 1, 0}, {27000, 1, 0, 0},      /* "cameras" binding */
        {27800, 1, 1, 0}, {27900, 1, 0, 0},                                /* second click on it */
        {29000, 4, SDL_SCANCODE_W, 1}, {29200, 4, SDL_SCANCODE_W, 0},    /* press W */
        {31000, 0, 458, 584}, {31300, 1, 1, 0}, {31500, 1, 0, 0},      /* "reset car" binding */
        {32500, 2, SDL_SCANCODE_RETURN, 0},                              /* Enter */
        {34000, 4, SDL_SCANCODE_Q, 1}, {34200, 4, SDL_SCANCODE_Q, 0},    /* press Q */
        {45000, 6, 0, 0},
    };
    static const Step *sc; static int nsc;
    if (!sc) { const char *e = getenv("NFS_INJECT"); if (e && *e == '2') { sc = script2; nsc = sizeof script2 / sizeof *script2; } else if (e && *e == '3') { sc = script3; nsc = sizeof script3 / sizeof *script3; } else if (e && *e == '4') { sc = script4; nsc = sizeof script4 / sizeof *script4; } else if (e && *e == '6') { sc = script6; nsc = sizeof script6 / sizeof *script6; } else if (e && *e == '7') { sc = script7; nsc = sizeof script7 / sizeof *script7; } else { sc = script; nsc = sizeof script / sizeof *script; } }
#define script sc
    if (step >= nsc || ms < script[step].at) return;
    SDL_Event e = {0};
    SDL_Window *w = nwins ? wins[0].sdl : NULL;
    SDL_WindowID id = w ? SDL_GetWindowID(w) : 0;
    switch (script[step].kind) {
    case 0: {
            /* script positions were taken in a 1125x844-point window (640x480 game image, scale 1.758):
               map them through the game image's current place in the window (any size, letterboxed) */
            const double s0 = 1.758;
            int ww = 1125, wh = 844; if (w) SDL_GetWindowSize(w, &ww, &wh);
            double k = fmin((double)ww / disp_w, (double)wh / disp_h);
            double ox = (ww - disp_w * k) / 2, oy = (wh - disp_h * k) / 2;
            last_x = (float)(ox + script[step].a / s0 * k); last_y = (float)(oy + script[step].b / s0 * k);
            LOG("inject click target %.0f,%.0f in %dx%d window (game %dx%d)", last_x, last_y, ww, wh, disp_w, disp_h);
            e.type = SDL_EVENT_MOUSE_MOTION; e.motion.windowID = id; e.motion.which = INJ_ID; e.motion.x = last_x; e.motion.y = last_y;
            e.motion.xrel = 20; e.motion.yrel = 20; SDL_PushEvent(&e); break; }
    case 1: e.type = script[step].a ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP; e.button.windowID = id; e.button.which = INJ_ID;
            e.button.button = SDL_BUTTON_LEFT; e.button.down = script[step].a; e.button.x = last_x; e.button.y = last_y; SDL_PushEvent(&e); break;
    case 2: e.type = SDL_EVENT_KEY_DOWN; e.key.windowID = id; e.key.scancode = script[step].a; e.key.down = true; SDL_PushEvent(&e);
            e.type = SDL_EVENT_KEY_UP; e.key.down = false; SDL_PushEvent(&e); break;
    case 3: vpad_press(script[step].a); break;
    case 7: if (w) SDL_SetWindowFullscreen(w, !(SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN)); LOG("inject: full screen toggled"); break;
    case 6: e.type = SDL_EVENT_MOUSE_MOTION; e.motion.windowID = id; e.motion.which = INJ_ID; e.motion.x = last_x; e.motion.y = last_y;
            e.motion.xrel = (float)script[step].a; e.motion.yrel = (float)script[step].b; SDL_PushEvent(&e);
            LOG("inject rel %d,%d", script[step].a, script[step].b); break;
    case 5: vpad_axis(script[step].a, script[step].b); break;
    case 4: e.type = script[step].b ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP; e.key.windowID = id; e.key.scancode = script[step].a; e.key.down = script[step].b; SDL_PushEvent(&e); break;   /* key down (b=1) / up */
    }
    LOG("inject step %d", step);
    step++;
#undef script
}

/* debug: NFS_VPAD=1 attaches a virtual gamepad; NFS_INJECT then also presses its buttons */
static SDL_Joystick *vpad;
static void vpad_init(void) {
    if (!getenv("NFS_VPAD")) return;
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD; d.naxes = SDL_GAMEPAD_AXIS_COUNT; d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    d.name = "Virtual Test Pad";
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
    vpad = SDL_OpenJoystick(id);
    LOG("virtual gamepad %s", vpad ? "attached" : SDL_GetError());
}
static void vpad_axis(int axis, int value) {
    if (!vpad) return;
    SDL_SetJoystickVirtualAxis(vpad, axis, (Sint16)value); SDL_UpdateJoysticks();
}
static void vpad_press(int button) {
    if (!vpad) return;
    SDL_SetJoystickVirtualButton(vpad, button, true); SDL_UpdateJoysticks();
    SDL_Delay(150);
    SDL_SetJoystickVirtualButton(vpad, button, false); SDL_UpdateJoysticks();
}

#if TARGET_OS_IPHONE
void ios_send_scancode(SDL_Scancode sc, bool down) {
    SDL_KeyboardEvent ev = {0};
    ev.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    ev.scancode = sc;
    ev.down = down;
    key_event(&ev, down);
}
static void ios_mouse_btn(bool down, float x, float y) {
    mouse_btn[0] = down; vk_down[1] = down; mouse_pos(x, y);
    if (nwins) post(wins[0].hwnd, down ? WM_LBUTTONDOWN : WM_LBUTTONUP, mk_state(), (mouse_y << 16) | (mouse_x & 0xffff));
}
#endif
void host_event_loop(void) {
#if TARGET_OS_IPHONE
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
#endif
    inj = getenv("NFS_INJECT") != NULL;
    vpad_init();
    for (;;) {
        if (inj) inject(ms_now() - t0);
        SDL_Event e;
        if (!SDL_WaitEventTimeout(&e, 5)) continue;
        do {
#if TARGET_OS_IPHONE
            if (e.type == SDL_EVENT_FINGER_DOWN || e.type == SDL_EVENT_FINGER_MOTION || e.type == SDL_EVENT_FINGER_UP || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP || e.type == SDL_EVENT_MOUSE_MOTION) {
                int ww = 1024, wh = 768; if (nwins && wins[0].sdl) SDL_GetWindowSize(wins[0].sdl, &ww, &wh);
                if (touch_ios_handle_event(&e, ww, wh, mouse_pos, ios_mouse_btn)) continue;
            }
#endif
            switch (e.type) {
            case SDL_EVENT_QUIT:
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                if (nwins) post(wins[0].hwnd, WM_CLOSE, 0, 0); else exit(0);
                break;
            case SDL_EVENT_TEXT_INPUT: break;
            case SDL_EVENT_KEY_DOWN: if (!e.key.repeat) key_event(&e.key, true); break;
            case SDL_EVENT_KEY_UP: key_event(&e.key, false); break;
            /* WM_CHAR comes from key presses (key_event), as on Windows; SDL text input stays off
               (it would turn on the macOS accent menu for held keys) */
            case SDL_EVENT_MOUSE_MOTION:
                if (inj && e.motion.which != INJ_ID) break;
                mouse_pos(e.motion.x, e.motion.y);
                mouse_dx += (int)e.motion.xrel; mouse_dy += (int)e.motion.yrel;
                if (nwins) post(wins[0].hwnd, WM_MOUSEMOVE, mk_state(), (mouse_y << 16) | (mouse_x & 0xffff));
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP: {
                if (inj && e.button.which != INJ_ID) break;
                bool d = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
                int b = e.button.button == SDL_BUTTON_LEFT ? 0 : e.button.button == SDL_BUTTON_RIGHT ? 1 : 2;
                mouse_btn[b] = d;
                vk_down[b == 0 ? 1 : b == 1 ? 2 : 4] = d;
                mouse_pos(e.button.x, e.button.y);
                static const uint32_t msg[3][2] = {{WM_LBUTTONUP, WM_LBUTTONDOWN}, {WM_RBUTTONUP, WM_RBUTTONDOWN}, {0x208, 0x207}};
                if (nwins) post(wins[0].hwnd, msg[b][d], mk_state(), (mouse_y << 16) | (mouse_x & 0xffff));
                break;
            }
            case SDL_EVENT_MOUSE_WHEEL: {   /* mouse wheel and trackpad two-finger scroll */
                int delta = (int)(e.wheel.y * 120);
                mouse_dz += delta;
                if (nwins && delta) post(wins[0].hwnd, 0x20a, ((uint32_t)(delta & 0xffff) << 16) | mk_state(), (mouse_y << 16) | (mouse_x & 0xffff));
                break;
            }
            case SDL_EVENT_WINDOW_FOCUS_GAINED:
                if (nwins) { post(wins[0].hwnd, WM_ACTIVATEAPP, 1, 0); post(wins[0].hwnd, WM_ACTIVATE, 1, 0); }
                if (cursor_count < 0) SDL_HideCursor();   /* macOS shows the cursor again after a Space switch */
                LOG("window focus gained");
                break;
            case SDL_EVENT_GAMEPAD_ADDED: {
                int i;
                for (i = 0; i < MAX_PADS && pads[i]; i++) {}
                /* scripted test runs take only the virtual pad, not the user's real controller */
                if (inj && !SDL_IsJoystickVirtual(e.gdevice.which)) { LOG("gamepad ignored in a scripted run"); break; }
                if (i < MAX_PADS && (pads[i] = SDL_OpenGamepad(e.gdevice.which))) {
                    SDL_Joystick *j = SDL_GetGamepadJoystick(pads[i]);
                    char *map = SDL_GetGamepadMapping(pads[i]);
                    static const char *conn[] = {"unknown", "wired", "wireless"};
                    int cs = SDL_GetGamepadConnectionState(pads[i]);
                    LOG("gamepad %d: %s (%s, type %d, %d raw axes, path %s)", i, SDL_GetGamepadName(pads[i]),
                        cs >= 0 && cs <= 2 ? conn[cs] : "?", SDL_GetGamepadType(pads[i]), j ? SDL_GetNumJoystickAxes(j) : -1,
                        SDL_GetGamepadPath(pads[i]) ? SDL_GetGamepadPath(pads[i]) : "-");
                    LOG("gamepad %d mapping: %s", i, map ? map : "-");
                    SDL_free(map);
                }
                break;
            }
            case SDL_EVENT_GAMEPAD_AXIS_MOTION: {   /* log: big stick/trigger moves (first 80), to check the layout */
                static int n; static int last[16];
                int ax = e.gaxis.axis, v = e.gaxis.value, big = v > 20000 ? 1 : v < -20000 ? -1 : 0;
                if (ax < 16 && big != last[ax]) { last[ax] = big; if (big && n++ < 80) LOG("gamepad axis %s %s", SDL_GetGamepadStringForAxis(ax), big > 0 ? "+" : "-"); }
                break;
            }
            case SDL_EVENT_JOYSTICK_AXIS_MOTION: {
                static int n; static int last[16];
                int ax = e.jaxis.axis, v = e.jaxis.value, big = v > 20000 ? 1 : v < -20000 ? -1 : 0;
                if (ax < 16 && big != last[ax]) { last[ax] = big; if (big && n++ < 80) LOG("raw joystick axis %d %s", ax, big > 0 ? "+" : "-"); }
                break;
            }
            case SDL_EVENT_GAMEPAD_REMOVED:
                for (int i = 0; i < MAX_PADS; i++)
                    if (pads[i] && SDL_GetGamepadID(pads[i]) == e.gdevice.which) { SDL_Gamepad *g = pads[i]; pads[i] = NULL; SDL_CloseGamepad(g); }
                break;
            case SDL_EVENT_WINDOW_FOCUS_LOST:   /* keys held now get no release event: let them go for the game too */
                for (int k = 0; k < 256; k++) {
                    if (dik_down[k]) { keyev_push((uint8_t)k, false); dik_down[k] = 0; }
                    if (vk_down[k]) { vk_down[k] = 0; if (nwins) post(wins[0].hwnd, WM_KEYUP, k, 0xc0000001u); }
                }
                LOG("window focus lost");
                break;
            }
        } while (SDL_PollEvent(&e));
    }
}

/* ---------------- API ---------------- */
K(RegisterClassA) {
    uint32_t p = a[0];
    if (ncls == 32) return 0;
    snprintf(classes[ncls].name, 64, "%s", rd32(p + 36) < 0x10000 ? "#atom" : gstr(rd32(p + 36)));
    classes[ncls].wndproc = rd32(p + 4);
    LOG("RegisterClassA %s wndproc=%#x", classes[ncls].name, classes[ncls].wndproc);
    return 0xc000 + ncls++;
}
K(UnregisterClassA) { return 1; }
K(CreateWindowExA) {   /* (ex, class, title, style, x, y, w, h, parent, menu, inst, param) */
    const char *cn = a[1] < 0x10000 ? NULL : gstr(a[1]);
    uint32_t proc = 0;
    for (int i = 0; i < ncls; i++)
        if ((cn && !strcasecmp(classes[i].name, cn)) || (!cn && a[1] == 0xc000u + i)) proc = classes[i].wndproc;
    if (nwins == 16) return 0;
    Win *w = &wins[nwins];
    *w = (Win){0x10020u + 4 * nwins, proc, a[3], a[0], a[4], a[5], a[6], a[7], cur_tid(c), NULL, ""};
    if ((int)w->w <= 0 || (int)w->w > 4096) w->w = 640;
    if ((int)w->h <= 0 || (int)w->h > 4096) w->h = 480;
    snprintf(w->title, sizeof w->title, "%s", a[2] ? gstr(a[2]) : "Need for Speed Porsche");
    nwins++;
    WinReq r = {w};
    if (nwins == 1) run_on_main(main_create_window, &r);
    LOG("CreateWindowExA %s '%s' %ux%u style=%#x", cn ?: "?", w->title, w->w, w->h, a[3]);
    uint32_t cs = host_alloc(48);
    wr32(cs, a[11]); wr32(cs + 4, a[10]); wr32(cs + 8, a[9]); wr32(cs + 12, a[8]);
    wr32(cs + 16, w->h); wr32(cs + 20, w->w); wr32(cs + 24, w->y); wr32(cs + 28, w->x);
    wr32(cs + 32, w->style); wr32(cs + 36, a[2]); wr32(cs + 40, a[1]); wr32(cs + 44, w->exstyle);
    call_wndproc(c, w, WM_NCCREATE, 0, cs);
    if (call_wndproc(c, w, WM_CREATE, 0, cs) == 0xffffffffu) return 0;
    if (w->style & 0x10000000) {   /* WS_VISIBLE */
        run_on_main(main_show, &r);
        call_wndproc(c, w, WM_SHOWWINDOW, 1, 0);
        post(w->hwnd, WM_ACTIVATEAPP, 1, 0); post(w->hwnd, WM_ACTIVATE, 1, 0); post(w->hwnd, WM_SETFOCUS, 0, 0);
    }
    return w->hwnd;
}
K(DestroyWindow) {
    Win *w = win_get(a[0]);
    if (!w) return 0;
    call_wndproc(c, w, WM_DESTROY, 0, 0);
    return 1;
}
K(ShowWindow) {
    Win *w = win_get(a[0]);
    if (!w) return 0;
    bool was = w->style & 0x10000000;
    if (a[1]) {
        w->style |= 0x10000000;
        WinReq r = {w}; run_on_main(main_show, &r);
        if (!was) {
            call_wndproc(c, w, WM_SHOWWINDOW, 1, 0);
            post(w->hwnd, WM_ACTIVATEAPP, 1, 0); post(w->hwnd, WM_ACTIVATE, 1, 0); post(w->hwnd, WM_SETFOCUS, 0, 0);
        }
    }
    return was;
}
K(SetWindowPos) {   /* (hwnd, after, x, y, w, h, flags) */
    Win *w = win_get(a[0]);
    if (!w) return 0;
    if (!(a[6] & 1) && (int)a[4] > 0 && (int)a[5] > 0 && (a[4] != w->w || a[5] != w->h)) {   /* !SWP_NOSIZE */
        w->w = a[4]; w->h = a[5];   /* not applied to the Mac window: it is user-sized, the image scales */
        LOG("SetWindowPos %ux%u", w->w, w->h);
    }
    if (a[6] & 0x40) { WinReq r = {w}; run_on_main(main_show, &r); w->style |= 0x10000000; }   /* SWP_SHOWWINDOW */
    return 1;
}
K(GetWindowLongA) {
    Win *w = win_get(a[0]);
    if (!w) return 0;
    switch ((int32_t)a[1]) {
    case -4: return w->wndproc;
    case -16: return w->style;
    case -20: return w->exstyle;
    case -6: return IMAGE_BASE;
    default: return 0;
    }
}
K(GetClientRect) {
    Win *w = win_get(a[0]);
    int ww = w ? w->w : 640, hh = w ? w->h : 480;
    wr32(a[1], 0); wr32(a[1] + 4, 0); wr32(a[1] + 8, ww); wr32(a[1] + 12, hh);
    return 1;
}
K(AdjustWindowRect) { return 1; }
K(AdjustWindowRectEx) { return 1; }
K(GetDesktopWindow) { return HWND_DESKTOP; }
K(GetForegroundWindow) { return nwins ? wins[0].hwnd : 0; }
/* Windows activates the window here (WM_ACTIVATEAPP/WM_ACTIVATE/WM_SETFOCUS); the game acquires
   its DirectInput devices in response */
K(SetForegroundWindow) {
    Win *w = win_get(a[0]);
    if (w) { post(w->hwnd, WM_ACTIVATEAPP, 1, 0); post(w->hwnd, WM_ACTIVATE, 1, 0); post(w->hwnd, WM_SETFOCUS, 0, 0); }
    return 1;
}
K(SetActiveWindow) { return nwins ? wins[0].hwnd : 0; }
K(FindWindowA) { return 0; }
K(IsIconic) { return 0; }
K(GetWindowDC) { return 0x20000; }
K(ReleaseDC) { return 1; }
K(BeginPaint) { memset(MEM + a[1], 0, 64); wr32(a[1], 0x20000); return 0x20000; }
K(EndPaint) { return 1; }
K(GetSystemMetrics) {
    switch (a[0]) {
    case 0: return 640;   /* SM_CXSCREEN: the game's own mode is what matters */
    case 1: return 480;
    case 19: return 1;    /* SM_MOUSEPRESENT */
    default: return 0;
    }
}
K(SystemParametersInfoA) { if (a[2] && a[0] != 0x61) wr32(a[2], 0); return 1; }
K(LoadIconA) { return 0x30001; }
K(LoadCursorA) { return 0x30002; }
K(SetCursor) { return 0x30002; }
K(ShowCursor) {
    /* the game calls this after every window message: change the system cursor only when its
       visibility flips, and never wait for the main thread (that caused stutter while moving the mouse) */
    static int shown = -1;
    int v = a[0] ? ++cursor_count : --cursor_count;
    int show = v >= 0;
    if (show != shown) { shown = show; SDL_RunOnMainThread(show ? main_cursor_show : main_cursor_hide, NULL, false); }
    return v;
}
K(GetCursorPos) { static int lg = -1; if (lg < 0) lg = getenv("NFS_MOUSELOG") ? 400 : 0; if (lg > 0) { lg--; LOG("GetCursorPos %d,%d", mouse_x, mouse_y); } wr32(a[0], mouse_x); wr32(a[0] + 4, mouse_y); return 1; }
/* SetCursorPos (screen = client coordinates here): the game's cursor and the Mac cursor go to the
   same spot, so the next mouse move continues from there instead of jumping back */
typedef struct Warp { float x, y; } Warp;
static void main_warp(void *p) {
    Warp *w = p;
    if (nwins && wins[0].sdl) SDL_WarpMouseInWindow(wins[0].sdl, w->x, w->y);
    free(w);
}
K(SetCursorPos) {
    int x = (int32_t)a[0], y = (int32_t)a[1];
    { static int lg = -1; if (lg < 0) lg = getenv("NFS_MOUSELOG") ? 100 : 0; if (lg > 0) { lg--; LOG("SetCursorPos %d,%d", x, y); } }
    if (x < 0) x = 0; if (y < 0) y = 0; if (x >= disp_w) x = disp_w - 1; if (y >= disp_h) y = disp_h - 1;
    mouse_x = x; mouse_y = y;
    if (nwins && wins[0].sdl && !inj) {
        int ww, wh; SDL_GetWindowSize(wins[0].sdl, &ww, &wh);
        double sc = fmin((double)ww / disp_w, (double)wh / disp_h);
        double ox = (ww - disp_w * sc) / 2, oy = (wh - disp_h * sc) / 2;
        Warp *w = malloc(sizeof *w);
        w->x = (float)(ox + (x + 0.5) * sc); w->y = (float)(oy + (y + 0.5) * sc);
        SDL_RunOnMainThread(main_warp, w, false);
    }
    return 1;
}
K(ScreenToClient) { return 1; }
K(ClientToScreen) { return 1; }
void inlog(const char *api, int kind, uint32_t caller);
K(GetKeyState) { inlog("GetKeyState", (int)a[0], rd32(c->r[ESP])); return vk_down[a[0] & 255] ? 0xff80 : 0; }
K(GetAsyncKeyState) { inlog("GetAsyncKeyState", (int)a[0], rd32(c->r[ESP])); return vk_down[a[0] & 255] ? 0x8000 : 0; }
K(keybd_event) { return 0; }
K(GetKeyboardType) { return a[0] == 0 ? 4 : a[0] == 2 ? 12 : 0; }
K(CharUpperA) {
    if (a[0] < 0x10000) return toupper(a[0] & 255);
    for (char *s = gstr(a[0]); *s; s++) *s = toupper((unsigned char)*s);
    return a[0];
}
K(MessageBoxA) { LOG("MessageBox [%s]: %s", gstr(a[2]) ?: "", gstr(a[1]) ?: ""); return 1; }
K(SetWindowsHookExA) { LOG("SetWindowsHookExA(type %d, proc %#x, hmod %#x, thread %u) from %#x", (int)a[0], a[1], a[2], a[3], rd32(c->r[ESP])); return 0x40001; }
K(UnhookWindowsHookEx) { LOG("UnhookWindowsHookEx(%#x) from %#x", a[0], rd32(c->r[ESP])); return 1; }
K(CallNextHookEx) { return 0; }

K(GetMessageA) {   /* (msg, hwnd, min, max) */
    pthread_mutex_lock(&ql);
    while (qh == qt) pthread_cond_wait(&qc, &ql);
    Msg m = q[qh++ % QN];
    pthread_mutex_unlock(&ql);
    uint32_t p = a[0];
    wr32(p, m.hwnd); wr32(p + 4, m.msg); wr32(p + 8, m.w); wr32(p + 12, m.l);
    wr32(p + 16, m.time); wr32(p + 20, m.x); wr32(p + 24, m.y);
    return m.msg != WM_QUIT;
}
K(TranslateMessage) { return 0; }   /* WM_CHAR is posted with each key press (key_event) */
K(DispatchMessageA) {
    uint32_t p = a[0];
    Win *w = win_get(rd32(p));
    TRACE("DispatchMessage hwnd=%#x msg=%#x w=%#x l=%#x", rd32(p), rd32(p + 4), rd32(p + 8), rd32(p + 12));
    if (getenv("NFS_DUMP_HANDLERS") && rd32(p + 4) == WM_LBUTTONDOWN) {   /* debug: the game's message handler table */
        uint32_t n = rd32(0x69e570);
        for (uint32_t i = 0; i < n && i < 128; i++) LOG("handler msg=%#x fn=%#x", rd32(0x69e0e0 + 8 * i), rd32(0x69e0e4 + 8 * i));
    }
    return call_wndproc(c, w, rd32(p + 4), rd32(p + 8), rd32(p + 12));
}
K(DefWindowProcA) {
    if (a[1] == WM_CLOSE) { Win *w = win_get(a[0]); if (w) call_wndproc(c, w, WM_DESTROY, 0, 0); }
    if (a[1] == WM_NCCREATE) return 1;
    return 0;
}
K(PostMessageA) { post(a[0], a[1], a[2], a[3]); return 1; }
K(PostThreadMessageA) { post(0, a[1], a[2], a[3]); return 1; }
K(SendNotifyMessageA) { post(a[0], a[1], a[2], a[3]); return 1; }
K(PostQuitMessage) { post(0, WM_QUIT, a[0], 0); return 0; }

/* printf-family formatting with varargs read from the guest stack (doubles take two slots) */
int guest_format(char *out, int cap, const char *f, const uint32_t *args) {
    int ai = 0, n = 0;
    while (*f && n < cap - 1) {
        if (*f != '%') { out[n++] = *f++; continue; }
        char spec[32]; int k = 0;
        spec[k++] = *f++;
        while (*f && strchr("-+ #0", *f) && k < 20) spec[k++] = *f++;
        if (*f == '*') { k += snprintf(spec + k, 12, "%d", (int32_t)args[ai++]); f++; }
        while (*f && isdigit((unsigned char)*f) && k < 24) spec[k++] = *f++;
        if (*f == '.') { spec[k++] = *f++; if (*f == '*') { k += snprintf(spec + k, 12, "%d", (int32_t)args[ai++]); f++; }
                         while (*f && isdigit((unsigned char)*f) && k < 28) spec[k++] = *f++; }
        int lng = 0;
        while (*f == 'l' || *f == 'h' || *f == 'L') { lng += *f == 'l'; f++; }
        char conv = *f ? *f++ : 0;
        char tmp[512];
        tmp[0] = 0;
        if (conv == '%') { out[n++] = '%'; continue; }
        if (conv == 's' || conv == 'S') { spec[k++] = 's'; spec[k] = 0; uint32_t p = args[ai++]; snprintf(tmp, sizeof tmp, spec, p ? gstr(p) : "(null)"); }
        else if (conv == 'c') { spec[k++] = 'c'; spec[k] = 0; snprintf(tmp, sizeof tmp, spec, (int)(args[ai++] & 255)); }
        else if (conv == 'd' || conv == 'i') { spec[k++] = 'd'; spec[k] = 0; snprintf(tmp, sizeof tmp, spec, (int32_t)args[ai++]); }
        else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') { spec[k++] = conv; spec[k] = 0; snprintf(tmp, sizeof tmp, spec, args[ai++]); }
        else if (conv == 'p') { snprintf(tmp, sizeof tmp, "%08X", args[ai++]); }
        else if (strchr("fFeEgG", conv) && conv) {
            uint64_t v = args[ai] | (uint64_t)args[ai + 1] << 32; ai += 2;
            double d; memcpy(&d, &v, 8);
            spec[k++] = conv; spec[k] = 0; snprintf(tmp, sizeof tmp, spec, d);
        }
        (void)lng;
        for (char *t = tmp; *t && n < cap - 1; t++) out[n++] = *t;
    }
    out[n] = 0;
    return n;
}
K(wsprintfA) { return guest_format(gstr(a[0]), 1025, gstr(a[1]), a + 2); }

/* ---- window/display functions used by the OpenGL THRASH driver ---- */
K(SetWindowLongA) {
    Win *w = win_get(a[0]);
    if (!w) return 0;
    uint32_t old;
    switch ((int32_t)a[1]) {
    case -4: old = w->wndproc; w->wndproc = a[2]; break;
    case -16: old = w->style; w->style = a[2]; break;
    case -20: old = w->exstyle; w->exstyle = a[2]; break;
    default: old = 0;
    }
    return old;
}
K(CallWindowProcA) {
    uint32_t args[4] = {a[1], a[2], a[3], a[4]};
    return a[0] ? call_guest(c, a[0], 4, args) : 0;
}
K(SendMessageA) {
    Win *w = win_get(a[0]);
    return call_wndproc(c, w, a[1], a[2], a[3]);
}
K(GetClassLongA) { return 0; }
K(SetClassLongA) { return 0; }
K(GetWindowPlacement) {
    Win *w = win_get(a[0]);
    uint32_t p = a[1];
    memset(MEM + p + 4, 0, 40);
    wr32(p + 8, 1);   /* SW_SHOWNORMAL */
    if (w) { wr32(p + 28, 0); wr32(p + 32, 0); wr32(p + 36, w->w); wr32(p + 40, w->h); }
    return 1;
}
K(SetWindowPlacement) { return 1; }
K(MonitorFromWindow) { return 0x50001; }
K(GetMonitorInfoA) {
    uint32_t p = a[1];
    wr32(p + 4, 0); wr32(p + 8, 0); wr32(p + 12, disp_w); wr32(p + 16, disp_h);
    wr32(p + 20, 0); wr32(p + 24, 0); wr32(p + 28, disp_w); wr32(p + 32, disp_h);
    wr32(p + 36, 1);
    if (rd32(p) >= 72) strcpy((char *)MEM + p + 40, "\\\\.\\DISPLAY1");
    return 1;
}
K(EnumDisplayDevicesA) {
    if (a[1] != 0) return 0;
    uint32_t p = a[2];
    memset(MEM + p + 4, 0, rd32(p) > 4 ? rd32(p) - 4 : 0);
    strcpy((char *)MEM + p + 4, "\\\\.\\DISPLAY1");
    strcpy((char *)MEM + p + 36, "Apple OpenGL");
    wr32(p + 164, 1 | 4);   /* ATTACHED_TO_DESKTOP | PRIMARY_DEVICE */
    return 1;
}
static const int modes[][2] = {{640, 480}, {800, 600}, {1024, 768}, {1280, 960}, {1280, 1024}, {1600, 1200}};
static void devmode(uint32_t p, int w, int h) {
    memset(MEM + p, 0, 124);
    strcpy((char *)MEM + p, "DISPLAY");
    wr16(p + 36, 124);
    wr32(p + 40, 0x00040000 | 0x00080000 | 0x00100000 | 0x00400000);
    wr32(p + 104, 32); wr32(p + 108, w); wr32(p + 112, h); wr32(p + 120, 60);
}
K(EnumDisplaySettingsA) {
    if (a[1] == 0xffffffffu || a[1] == 0xfffffffeu) { devmode(a[2], disp_w, disp_h); return 1; }
    if (a[1] >= sizeof modes / sizeof *modes) return 0;
    devmode(a[2], modes[a[1]][0], modes[a[1]][1]);
    return 1;
}
static uint32_t change_mode(uint32_t dm) {
    if (dm && (rd32(dm + 40) & 0x00180000)) {
        disp_w = rd32(dm + 108); disp_h = rd32(dm + 112);
        LOG("display mode %dx%d", disp_w, disp_h);
        /* the Mac window keeps its own size (the image is scaled into it); only the game's idea changes */
        if (nwins) { wins[0].w = disp_w; wins[0].h = disp_h; }
    }
    return 0;   /* DISP_CHANGE_SUCCESSFUL */
}
K(ChangeDisplaySettingsA) { return change_mode(a[0]); }
K(ChangeDisplaySettingsExA) { return change_mode(a[1]); }
K(GetWindowRect) {
    Win *w = win_get(a[0]);
    int ww = w ? (int)w->w : disp_w, hh = w ? (int)w->h : disp_h;
    wr32(a[1], 0); wr32(a[1] + 4, 0); wr32(a[1] + 8, ww); wr32(a[1] + 12, hh);
    return 1;
}
K(GetDC) { return 0x20000 + (a[0] & 0xffff); }
K(GetWindowThreadProcessId) {
    Win *w = win_get(a[0]);
    if (a[1]) wr32(a[1], 0x42);
    return w ? w->tid : 0;
}

#define S(n, k) {"user32", #n, n, k, false}
static const Import T[] = {
    S(RegisterClassA, 1), S(UnregisterClassA, 2), S(CreateWindowExA, 12), S(DestroyWindow, 1), S(ShowWindow, 2),
    S(SetWindowPos, 7), S(GetWindowLongA, 2), S(GetClientRect, 2), S(AdjustWindowRect, 3), S(AdjustWindowRectEx, 4),
    S(GetDesktopWindow, 0), S(GetForegroundWindow, 0), S(SetForegroundWindow, 1), S(SetActiveWindow, 1),
    S(FindWindowA, 2), S(IsIconic, 1), S(GetWindowDC, 1), S(ReleaseDC, 2), S(BeginPaint, 2), S(EndPaint, 2),
    S(GetSystemMetrics, 1), S(SystemParametersInfoA, 4), S(LoadIconA, 2), S(LoadCursorA, 2), S(SetCursor, 1),
    S(ShowCursor, 1), S(GetCursorPos, 1), S(SetCursorPos, 2), S(ScreenToClient, 2), S(ClientToScreen, 2),
    S(GetKeyState, 1), S(GetAsyncKeyState, 1), S(keybd_event, 4), S(GetKeyboardType, 1), S(CharUpperA, 1),
    S(MessageBoxA, 4), S(SetWindowsHookExA, 4), S(UnhookWindowsHookEx, 1), S(CallNextHookEx, 4),
    S(GetMessageA, 4), S(TranslateMessage, 1), S(DispatchMessageA, 1), S(DefWindowProcA, 4), S(PostMessageA, 4),
    S(PostThreadMessageA, 4), S(SendNotifyMessageA, 4), S(PostQuitMessage, 1),
    {"user32", "wsprintfA", wsprintfA, 2, true},
    S(SetWindowLongA, 3), S(CallWindowProcA, 5), S(SendMessageA, 4), S(GetClassLongA, 2), S(SetClassLongA, 3),
    S(GetWindowPlacement, 2), S(SetWindowPlacement, 2), S(MonitorFromWindow, 2), S(GetMonitorInfoA, 2),
    S(EnumDisplayDevicesA, 4), S(EnumDisplaySettingsA, 3), S(ChangeDisplaySettingsA, 2),
    S(ChangeDisplaySettingsExA, 5), S(GetDC, 1), S(GetWindowRect, 2), S(GetWindowThreadProcessId, 2),
};
void user32_init(void) { register_imports(T, sizeof T / sizeof T[0]); }

/* ---------------- SDL scancode -> (VK, DIK) ---------------- */
KeyMap key_map(SDL_Scancode s) {
    if (s >= SDL_SCANCODE_A && s <= SDL_SCANCODE_Z) {
        static const uint8_t dik[26] = {0x1e,0x30,0x2e,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,
                                        0x31,0x18,0x19,0x10,0x13,0x1f,0x14,0x16,0x2f,0x11,0x2d,0x15,0x2c};
        return (KeyMap){'A' + (s - SDL_SCANCODE_A), dik[s - SDL_SCANCODE_A]};
    }
    if (s >= SDL_SCANCODE_1 && s <= SDL_SCANCODE_9) return (KeyMap){'1' + (s - SDL_SCANCODE_1), 2 + (s - SDL_SCANCODE_1)};
    if (s == SDL_SCANCODE_0) return (KeyMap){'0', 0x0b};
    if (s >= SDL_SCANCODE_F1 && s <= SDL_SCANCODE_F10) return (KeyMap){0x70 + (s - SDL_SCANCODE_F1), 0x3b + (s - SDL_SCANCODE_F1)};
    switch (s) {
    case SDL_SCANCODE_F11: return (KeyMap){0x7a, 0x57};
    case SDL_SCANCODE_F12: return (KeyMap){0x7b, 0x58};
    case SDL_SCANCODE_RETURN: return (KeyMap){0x0d, 0x1c};
    case SDL_SCANCODE_ESCAPE: return (KeyMap){0x1b, 0x01};
    case SDL_SCANCODE_BACKSPACE: return (KeyMap){0x08, 0x0e};
    case SDL_SCANCODE_TAB: return (KeyMap){0x09, 0x0f};
    case SDL_SCANCODE_SPACE: return (KeyMap){0x20, 0x39};
    case SDL_SCANCODE_MINUS: return (KeyMap){0xbd, 0x0c};
    case SDL_SCANCODE_EQUALS: return (KeyMap){0xbb, 0x0d};
    case SDL_SCANCODE_LEFTBRACKET: return (KeyMap){0xdb, 0x1a};
    case SDL_SCANCODE_RIGHTBRACKET: return (KeyMap){0xdd, 0x1b};
    case SDL_SCANCODE_BACKSLASH: return (KeyMap){0xdc, 0x2b};
    case SDL_SCANCODE_SEMICOLON: return (KeyMap){0xba, 0x27};
    case SDL_SCANCODE_APOSTROPHE: return (KeyMap){0xde, 0x28};
    case SDL_SCANCODE_GRAVE: return (KeyMap){0xc0, 0x29};
    case SDL_SCANCODE_COMMA: return (KeyMap){0xbc, 0x33};
    case SDL_SCANCODE_PERIOD: return (KeyMap){0xbe, 0x34};
    case SDL_SCANCODE_SLASH: return (KeyMap){0xbf, 0x35};
    case SDL_SCANCODE_CAPSLOCK: return (KeyMap){0x14, 0x3a};
    case SDL_SCANCODE_LSHIFT: return (KeyMap){0x10, 0x2a};
    case SDL_SCANCODE_RSHIFT: return (KeyMap){0x10, 0x36};
    case SDL_SCANCODE_LCTRL: return (KeyMap){0x11, 0x1d};
    case SDL_SCANCODE_RCTRL: return (KeyMap){0x11, 0x9d};
    case SDL_SCANCODE_LALT: return (KeyMap){0x12, 0x38};
    case SDL_SCANCODE_RALT: return (KeyMap){0x12, 0xb8};
    case SDL_SCANCODE_UP: return (KeyMap){0x26, 0xc8};
    case SDL_SCANCODE_DOWN: return (KeyMap){0x28, 0xd0};
    case SDL_SCANCODE_LEFT: return (KeyMap){0x25, 0xcb};
    case SDL_SCANCODE_RIGHT: return (KeyMap){0x27, 0xcd};
    case SDL_SCANCODE_INSERT: return (KeyMap){0x2d, 0xd2};
    case SDL_SCANCODE_DELETE: return (KeyMap){0x2e, 0xd3};
    case SDL_SCANCODE_HOME: return (KeyMap){0x24, 0xc7};
    case SDL_SCANCODE_END: return (KeyMap){0x23, 0xcf};
    case SDL_SCANCODE_PAGEUP: return (KeyMap){0x21, 0xc9};
    case SDL_SCANCODE_PAGEDOWN: return (KeyMap){0x22, 0xd1};
    case SDL_SCANCODE_PAUSE: return (KeyMap){0x13, 0xc5};
    case SDL_SCANCODE_KP_ENTER: return (KeyMap){0x0d, 0x9c};
    case SDL_SCANCODE_KP_PLUS: return (KeyMap){0x6b, 0x4e};
    case SDL_SCANCODE_KP_MINUS: return (KeyMap){0x6d, 0x4a};
    case SDL_SCANCODE_KP_MULTIPLY: return (KeyMap){0x6a, 0x37};
    case SDL_SCANCODE_KP_DIVIDE: return (KeyMap){0x6f, 0xb5};
    case SDL_SCANCODE_KP_0: return (KeyMap){0x60, 0x52};
    case SDL_SCANCODE_KP_1: return (KeyMap){0x61, 0x4f};
    case SDL_SCANCODE_KP_2: return (KeyMap){0x62, 0x50};
    case SDL_SCANCODE_KP_3: return (KeyMap){0x63, 0x51};
    case SDL_SCANCODE_KP_4: return (KeyMap){0x64, 0x4b};
    case SDL_SCANCODE_KP_5: return (KeyMap){0x65, 0x4c};
    case SDL_SCANCODE_KP_6: return (KeyMap){0x66, 0x4d};
    case SDL_SCANCODE_KP_7: return (KeyMap){0x67, 0x47};
    case SDL_SCANCODE_KP_8: return (KeyMap){0x68, 0x48};
    case SDL_SCANCODE_KP_9: return (KeyMap){0x69, 0x49};
    case SDL_SCANCODE_KP_PERIOD: return (KeyMap){0x6e, 0x53};
    default: return (KeyMap){0, 0};
    }
}
