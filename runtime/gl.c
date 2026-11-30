/* OPENGL32 for the recompiled OpenGL THRASH driver: wgl* on SDL, gl* forwarded to the
   macOS OpenGL 2.1 compatibility context (fixed function, what the driver was written for). */
#include "rt.h"
#include <SDL3/SDL.h>
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <strings.h>
#include <pthread.h>

#define K(name) static uint32_t name(CPU *c, const uint32_t *a)
static inline float F(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static inline double D(const uint32_t *a) { uint64_t v = a[0] | (uint64_t)a[1] << 32; double d; memcpy(&d, &v, 8); return d; }
static inline void *P(uint32_t v) { return v ? MEM + v : NULL; }

SDL_Window *main_sdl_window(void);
static SDL_GLContext ctx_of[16];
static int nctx;

/* ---- wgl ---- */
typedef struct CtxReq { SDL_GLContext ctx; } CtxReq;
static void main_create_ctx(void *p) {
    CtxReq *r = p;
    SDL_Window *w = main_sdl_window();
    if (!w) fatal("wglCreateContext before a window exists");
    r->ctx = SDL_GL_CreateContext(w);
    if (!r->ctx) fatal("SDL_GL_CreateContext: %s", SDL_GetError());
    SDL_GL_MakeCurrent(w, NULL);   /* the guest thread makes it current */
}
K(wglCreateContext) {
    CtxReq r = {0};
    if (!SDL_RunOnMainThread(main_create_ctx, &r, true)) fatal("SDL_RunOnMainThread");
    if (nctx == 16) return 0;
    ctx_of[nctx] = r.ctx;
    LOG("OpenGL context created");
    return 0x60000 + nctx++;
}
static SDL_GLContext ctx_get(uint32_t h) { return h >= 0x60000 && h < 0x60000u + nctx ? ctx_of[h - 0x60000] : NULL; }
/* The game renders at its own resolution into an offscreen framebuffer; presenting scales it
   to the (Retina, resizable) window with the aspect ratio kept. */
void main_window_size(int *w, int *h);
static GLuint fbo, fbo_color, fbo_depth;
static int fbo_w, fbo_h;
/* Internal resolution: the game believes it renders at its display mode (e.g. 640x480), but the
   target is as large as the window's pixels allow (like nGlide's internal resolution on Windows).
   Viewport, scissor, line width and pixel reads are scaled. NFS_RENDER_SCALE=<k> forces a factor. */
static int game_w, game_h;
static uint32_t g_vp[4], g_sc[4];
static float g_lw = 1;
static bool have_vp, have_sc;
static inline double kx(void) { return game_w ? (double)fbo_w / game_w : 1; }
static inline double ky(void) { return game_h ? (double)fbo_h / game_h : 1; }
static void apply_vp(void) {
    if (have_vp) glViewport(lround(g_vp[0] * kx()), lround(g_vp[1] * ky()), lround((int)g_vp[2] * kx()), lround((int)g_vp[3] * ky()));
}
static void apply_sc(void) {
    if (have_sc) glScissor(lround(g_sc[0] * kx()), lround(g_sc[1] * ky()), lround((int)g_sc[2] * kx()), lround((int)g_sc[3] * ky()));
}
static void ensure_fbo(void) {
    int w, h; main_window_size(&w, &h);
    int ww = 0, wh = 0;
    SDL_GetWindowSizeInPixels(main_sdl_window(), &ww, &wh);
    double k = fmin((double)ww / w, (double)wh / h);
    static double scale = -1;
    if (scale < 0) { const char *e = getenv("NFS_RENDER_SCALE"); scale = e && atof(e) > 0 ? atof(e) : 0; }
    if (scale > 0) k = scale;
    if (k < 1) k = 1;
    int tw = (int)lround(w * k), th = (int)lround(h * k);
    if (tw > 8192 || th > 8192) { double f = fmin(8192.0 / tw, 8192.0 / th); tw = (int)(tw * f); th = (int)(th * f); }
    if (fbo && w == game_w && h == game_h && tw == fbo_w && th == fbo_h) return;
    if (!fbo) { glGenFramebuffersEXT(1, &fbo); glGenRenderbuffersEXT(1, &fbo_color); glGenRenderbuffersEXT(1, &fbo_depth); }
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, fbo_color);
    glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_RGBA8, tw, th);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, fbo_depth);
    glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_DEPTH24_STENCIL8_EXT, tw, th);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_RENDERBUFFER_EXT, fbo_color);
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_DEPTH_ATTACHMENT_EXT, GL_RENDERBUFFER_EXT, fbo_depth);
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_STENCIL_ATTACHMENT_EXT, GL_RENDERBUFFER_EXT, fbo_depth);
    GLenum st = glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT);
    if (st != GL_FRAMEBUFFER_COMPLETE_EXT) fatal("framebuffer incomplete: %#x", st);
    glDrawBuffer(GL_COLOR_ATTACHMENT0_EXT);
    glReadBuffer(GL_COLOR_ATTACHMENT0_EXT);
    fbo_w = tw; fbo_h = th; game_w = w; game_h = h;
    apply_vp(); apply_sc();
    glLineWidth(g_lw * (float)kx());
    LOG("render target %dx%d for game resolution %dx%d", tw, th, w, h);
}
static void save_frame(void);
static int vsync_interval(void);

/* ---- performance HUD (default off; Cmd+J toggles, NFS_HUD=1 starts with it on): FPS and a frame-time graph ---- */
volatile int hud_on = -1;
static bool glide_drv_active;   /* the Glide renderer runs (its race detection gates the 60 FPS lock) */
volatile int lock60 = -1;   /* even 60 Hz (present every Nth refresh): on by default, Cmd+L toggles,
                               NFS_LOCK60=0 or NFS_VSYNC=0 start unlocked */
static float ft_hist[240]; static int ft_pos;
static const char *GLYPH[128];
static void glyphs_init(void) {   /* 3x5 bitmaps, rows top to bottom */
    GLYPH['0'] = "111101101101111"; GLYPH['1'] = "010110010010111"; GLYPH['2'] = "111001111100111";
    GLYPH['3'] = "111001111001111"; GLYPH['4'] = "101101111001001"; GLYPH['5'] = "111100111001111";
    GLYPH['6'] = "111100111101111"; GLYPH['7'] = "111001010010010"; GLYPH['8'] = "111101111101111";
    GLYPH['9'] = "111101111001111"; GLYPH['.'] = "000000000000010"; GLYPH['F'] = "111100110100100";
    GLYPH['P'] = "111101111100100"; GLYPH['S'] = "111100111001111"; GLYPH['m'] = "000000111111101";
    GLYPH['s'] = "000011010001110"; GLYPH[' '] = "000000000000000";
    GLYPH['C'] = "111100100100111"; GLYPH['U'] = "101101101101111"; GLYPH['G'] = "111100101101111";
    GLYPH['R'] = "110101110101101"; GLYPH['A'] = "010101111101101"; GLYPH['M'] = "101111111101101";
    GLYPH['B'] = "110101110101110"; GLYPH['%'] = "101001010100101"; GLYPH['x'] = "000101010101000";
    GLYPH['>'] = "100010001010100"; GLYPH['-'] = "000000111000000"; GLYPH[':'] = "000010000010000";
}
static void hud_text(float x, float y, float px, const char *t) {
    glBegin(GL_QUADS);
    for (; *t; t++, x += 4 * px) {
        const char *g = GLYPH[(unsigned char)*t & 127];
        if (!g) continue;
        for (int r = 0; r < 5; r++) for (int c = 0; c < 3; c++) if (g[r * 3 + c] == '1') {
            float x0 = x + c * px, y0 = y + r * px;
            glVertex2f(x0, y0); glVertex2f(x0 + px, y0); glVertex2f(x0 + px, y0 + px); glVertex2f(x0, y0 + px);
        }
    }
    glEnd();
}
/* shared with the Metal backend: frame-time history, debug logs, and the HUD panel bitmap */
void hud_update(float frame_ms) {
    static bool inited;
    if (!inited) {   /* once, whatever Cmd+J did before the first frame */
        inited = true;
        if (hud_on < 0) { const char *e = getenv("NFS_HUD"); hud_on = e && *e && *e != '0'; }
        glyphs_init(); void stats_start(void); stats_start();
    }
    ft_hist[ft_pos++ % 240] = frame_ms;
    static int fps_dbg = -1; if (fps_dbg < 0) fps_dbg = getenv("NFS_FPS") != NULL;
    if (fps_dbg) {   /* debug: every 240 frames, average / worst frame and hitch count */
        static float mx; static int hitches;
        if (frame_ms > mx) mx = frame_ms;
        if (frame_ms > 25) hitches++;
        if (ft_pos % 240 == 0) {
            float av = 0; for (int i = 0; i < 240; i++) av += ft_hist[i];
            LOG("frames: avg %.1f ms, worst %.1f ms, >25ms: %d", av / 240, mx, hitches);
            mx = 0; hitches = 0;
        }
    }
}
const uint8_t *hud_panel(int ww, int wh, int gw, int gh, int fw, int fh, const char *pipeline, int *x, int *y, int *w, int *h) {
    if (hud_on <= 0) return NULL;
    int n = ft_pos < 240 ? ft_pos : 240;
    float avg = 0;
    for (int i = 0; i < n; i++) avg += ft_hist[(ft_pos - 1 - i + 240) % 240];
    avg = n ? avg / n : 0;
    const uint8_t *hud_bitmap(int, int, const float *, int, int, int, float, int, int, int, int, const char *, int *, int *, int *, int *);
    return hud_bitmap(ww, wh, ft_hist, n, ft_pos % 240, 240, avg, gw, gh, fw, fh, pipeline, x, y, w, h);
}
static void hud_draw(int ww, int wh, float frame_ms) {
    hud_update(frame_ms);
    static const char *drv = (const char *)1; if (drv == (const char *)1) drv = getenv("NFS_DRIVER");
    int x, y, w, h;
    const uint8_t *px = hud_panel(ww, wh, game_w, game_h, fbo_w, fbo_h,
                                  drv && !strcasecmp(drv, "opengl") ? "THRASH OpenGL" : "Glide 3 → OpenGL", &x, &y, &w, &h);
    if (!px) return;
    /* the panel bitmap (premultiplied, top row first) over the window image */
    static GLuint tex;
    glPushAttrib(GL_ALL_ATTRIB_BITS);
    glMatrixMode(GL_PROJECTION); glPushMatrix(); glLoadIdentity(); glOrtho(0, ww, wh, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW); glPushMatrix(); glLoadIdentity();
    glMatrixMode(GL_TEXTURE); glPushMatrix(); glLoadIdentity();
    glUseProgram(0);
    for (int u = 3; u >= 1; u--) { glActiveTexture(GL_TEXTURE0 + u); glDisable(GL_TEXTURE_2D); }
    glActiveTexture(GL_TEXTURE0);
    glDisable(GL_DEPTH_TEST); glDisable(GL_ALPHA_TEST); glDisable(GL_FOG); glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_LIGHTING);
    glColorMask(1, 1, 1, 1);
    glEnable(GL_BLEND); glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glViewport(0, 0, ww, wh);
    if (!tex) glGenTextures(1, &tex);
    glEnable(GL_TEXTURE_2D); glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glBegin(GL_QUADS);
    glTexCoord2f(0, 0); glVertex2f(x, y); glTexCoord2f(1, 0); glVertex2f(x + w, y);
    glTexCoord2f(1, 1); glVertex2f(x + w, y + h); glTexCoord2f(0, 1); glVertex2f(x, y + h);
    glEnd();
    glDisable(GL_TEXTURE_2D);
    glMatrixMode(GL_TEXTURE); glPopMatrix();
    glMatrixMode(GL_PROJECTION); glPopMatrix();
    glMatrixMode(GL_MODELVIEW); glPopMatrix();
    glPopAttrib();
}
extern volatile float stat_cpu, stat_gpu, stat_game_w, stat_sys_w;
static void LOG_FPS(double f);
void present_count_fps(void) {
    static __thread uint64_t t0; static __thread int n;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!t0) t0 = now;
    if (++n, now - t0 > 5000000000ull) { TRACE("fps %.1f", n * 1e9 / (now - t0)); LOG_FPS(n * 1e9 / (now - t0)); t0 = now; n = 0; }
}
static void LOG_FPS(double f) { static int on = -1; if (on < 0) on = getenv("NFS_FPS") != NULL; if (on) LOG("fps %.1f cpu %.0f%% gpu %.0f%% game %.1f W mac %.1f W", f, stat_cpu, stat_gpu, stat_game_w, stat_sys_w); }
static void texstat_dump(void);
/* the even 60 FPS lock applies now (on by default, only in races with the Glide renderer) */
bool present_lock60_now(void) {
    if (lock60 < 0) { const char *e = getenv("NFS_LOCK60"); lock60 = !(e && *e == '0') && vsync_interval(); }
    bool glide_in_race(void);
    bool renderer_metal(void);
    return lock60 && (!(glide_drv_active || renderer_metal()) || glide_in_race());
}
int present_vsync(void) { return vsync_interval(); }
static void present(void) {
    save_frame();
    texstat_dump();
    int ww, wh;
    SDL_GetWindowSizeInPixels(main_sdl_window(), &ww, &wh);
    GLboolean sc = glIsEnabled(GL_SCISSOR_TEST);
    GLfloat cc[4]; glGetFloatv(GL_COLOR_CLEAR_VALUE, cc);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, fbo);
    glBindFramebufferEXT(GL_DRAW_FRAMEBUFFER_EXT, 0);
    glDrawBuffer(GL_BACK);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    /* fit, keep aspect */
    int dw = ww, dh = (int)((long)ww * fbo_h / fbo_w);
    if (dh > wh) { dh = wh; dw = (int)((long)wh * fbo_w / fbo_h); }
    int dx = (ww - dw) / 2, dy = (wh - dh) / 2;
    glBlitFramebufferEXT(0, 0, fbo_w, fbo_h, dx, dy, dx + dw, dy + dh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    {
        static __thread uint64_t last_present;
        uint64_t tnow = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        hud_draw(ww, wh, last_present ? (tnow - last_present) / 1e6f : 0);
        last_present = tnow;
        /* debug: NFS_SHOT_WINDOW=<file.ppm> saves the final window image (with the HUD) every 120 frames */
        static int wn;
        static const char *wf = (const char *)1; if (wf == (const char *)1) wf = getenv("NFS_SHOT_WINDOW");
        if (wf && ++wn % 120 == 0) {
            uint8_t *px = malloc((size_t)ww * wh * 3);
            glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, 0); glReadBuffer(GL_BACK);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(0, 0, ww, wh, GL_RGB, GL_UNSIGNED_BYTE, px);
            FILE *f = fopen(wf, "wb");
            if (f) { fprintf(f, "P6 %d %d 255\n", ww, wh); for (int y = wh - 1; y >= 0; y--) fwrite(px + (size_t)y * ww * 3, 1, (size_t)ww * 3, f); fclose(f); }
            free(px);
        }
    }
    static int checks;
    static int shot_on = -1; if (shot_on < 0) shot_on = getenv("NFS_SHOT") != NULL;
    if (shot_on && checks++ % 300 == 299) {   /* debug: where on the window did the image land */
        glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, 0);
        glReadBuffer(GL_BACK);
        int minx = ww, miny = wh, maxx = -1, maxy = -1;
        uint8_t px[4];
        for (int y = 0; y < wh; y += 16) for (int x = 0; x < ww; x += 16) {
            glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            if (px[0] | px[1] | px[2]) { if (x < minx) minx = x; if (x > maxx) maxx = x; if (y < miny) miny = y; if (y > maxy) maxy = y; }
        }
        LOG("window %dx%d px, image drawn at %d..%d x %d..%d", ww, wh, minx, maxx, miny, maxy);
        glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, fbo);
    }
    {   /* even pacing: with the 60 Hz lock, wait refresh/60 vblanks per frame (2 on a 120 Hz display) */
        static int applied = -1;
        int want = present_lock60_now() ? 100 : vsync_interval();
        if (want != applied) {
            int iv = want;
            if (want == 100) {
                const SDL_DisplayMode *dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(main_sdl_window()));
                iv = dm && dm->refresh_rate > 61 ? (int)(dm->refresh_rate / 60.0f + 0.5f) : 1;
            }
            SDL_GL_SetSwapInterval(iv);
            applied = want;
        }
    }
    SDL_GL_SwapWindow(main_sdl_window());
    present_count_fps();
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
    ensure_fbo();   /* follows window resizes and game mode changes */
    glDrawBuffer(GL_COLOR_ATTACHMENT0_EXT);
    apply_vp();     /* the window-sized blit changed the viewport */
    glClearColor(cc[0], cc[1], cc[2], cc[3]);
    if (sc) glEnable(GL_SCISSOR_TEST);
}
K(wglMakeCurrent) {
    SDL_GLContext x = a[1] ? ctx_get(a[1]) : NULL;
    if (a[1] && !x) return 0;
    if (!SDL_GL_MakeCurrent(main_sdl_window(), x)) { LOG("SDL_GL_MakeCurrent: %s", SDL_GetError()); return 0; }
    if (x) {
        const char *v = (const char *)glGetString(GL_VERSION);
        TRACE("wglMakeCurrent: GL %s on %s", v ? v : "?", (const char *)glGetString(GL_RENDERER));
        ensure_fbo();
        SDL_GL_SetSwapInterval(vsync_interval());
    }
    return 1;
}
K(wglDeleteContext) { SDL_GLContext x = ctx_get(a[0]); if (x) SDL_GL_DestroyContext(x); return 1; }
/* debug: NFS_SHOT=<dir> saves every 60th frame as a PPM (back buffer before the swap) */
static int shot_frame, shot_step = 1;
static const char *shot_dir = (const char *)1;
/* this frame is to be saved (NFS_SHOT); counts frames */
bool shot_due(void) {
    static int every = -1, from;   /* NFS_SHOT_EVERY (60), NFS_SHOT_FROM (0), NFS_SHOT_STEP pixel subsampling (1) */
    if (shot_dir == (const char *)1) shot_dir = getenv("NFS_SHOT");
    if (every < 0) { const char *e = getenv("NFS_SHOT_EVERY"); every = e ? atoi(e) : 60; if (every < 1) every = 60;
                     e = getenv("NFS_SHOT_FROM"); from = e ? atoi(e) : 0; e = getenv("NFS_SHOT_STEP"); shot_step = e ? atoi(e) : 1; if (shot_step < 1) shot_step = 1; }
    int f = shot_frame++;
    return shot_dir && f >= from && (f - from) % every == 0;
}
/* writes the frame being saved: RGB or RGBA (bpp 3/4), bottom row first */
void shot_write(const uint8_t *px, int w, int h, int bpp) {
    int step = shot_step;
    char path[1100]; snprintf(path, sizeof path, "%s/frame_%05d.ppm", shot_dir, shot_frame - 1);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6 %d %d 255\n", w / step, h / step);
    for (int y = h - 1, n = 0; y >= 0 && n < h / step; y -= step, n++)
        for (int x = 0; x < (w / step) * step; x += step) fwrite(px + ((size_t)y * w + x) * bpp, 1, 3, f);
    fclose(f);
}
static void save_frame(void) {
    if (!shot_due()) return;
    GLint vp[4]; glGetIntegerv(GL_VIEWPORT, vp);
    int w = vp[2], h = vp[3];
    if (w <= 0 || h <= 0) return;
    uint8_t *px = malloc((size_t)w * h * 3);
    GLint rb; glGetIntegerv(GL_READ_BUFFER, &rb);
    glReadBuffer(GL_COLOR_ATTACHMENT0_EXT);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, px);
    glReadBuffer(rb);
    shot_write(px, w, h, 3);
    free(px);
}
K(wglSwapBuffers) { present(); return 1; }
/* vsync on by default (even frame pacing on 60/120 Hz displays); NFS_VSYNC=0 turns it off */
static int vsync_interval(void) { static int v = -1; if (v < 0) { const char *e = getenv("NFS_VSYNC"); v = e && *e == '0' ? 0 : 1; } return v; }
K(wglSwapIntervalEXT) { return SDL_GL_SetSwapInterval(vsync_interval()); }
static uint32_t ext_str;
K(wglGetExtensionsStringEXT) { if (!ext_str) ext_str = host_strdup("WGL_EXT_swap_control"); return ext_str; }
K(wglGetExtensionsStringARB) { if (!ext_str) ext_str = host_strdup("WGL_EXT_swap_control"); return ext_str; }
K(wglGetProcAddress) {
    const char *n = gstr(a[0]);
    if (!strcmp(n, "wglCreateContextAttribsARB")) return 0;   /* legacy context only */
    uint32_t t = thunk_for("opengl32", n);
    if (!t) TRACE("wglGetProcAddress(%s): not available", n);
    return t;
}

/* ---- gl ---- */
static uint32_t gl_strings[8][2];
K(xglGetString) {
    for (int i = 0; i < 8; i++) if (gl_strings[i][0] == a[0]) return gl_strings[i][1];
    const char *s = (const char *)glGetString(a[0]);
    uint32_t g = host_strdup(s ? s : "");
    for (int i = 0; i < 8; i++) if (!gl_strings[i][0]) { gl_strings[i][0] = a[0]; gl_strings[i][1] = g; break; }
    return g;
}
#define G(name, n, call) K(x##name) { call; return 0; }
G(glColor4ubv, 1, glColor4ubv(P(a[0])))
G(glSecondaryColor3ubv, 1, glSecondaryColor3ubv(P(a[0])))
G(glTexCoord2f, 2, glTexCoord2f(F(a[0]), F(a[1])))
G(glTexCoord4f, 4, glTexCoord4f(F(a[0]), F(a[1]), F(a[2]), F(a[3])))
G(glVertex2f, 2, glVertex2f(F(a[0]), F(a[1])))
G(glVertex3f, 3, glVertex3f(F(a[0]), F(a[1]), F(a[2])))
G(glBegin, 1, glBegin(a[0]))
G(glEnd, 0, glEnd())
K(xglScissor) { memcpy(g_sc, a, 16); have_sc = true; apply_sc(); return 0; }
K(xglViewport) { memcpy(g_vp, a, 16); have_vp = true; apply_vp(); return 0; }
G(glHint, 2, glHint(a[0], a[1]))
G(glMatrixMode, 1, glMatrixMode(a[0]))
G(glLoadIdentity, 0, glLoadIdentity())
K(xglOrtho) {
    static __thread double last[6];
    double v[6] = {D(a), D(a + 2), D(a + 4), D(a + 6), D(a + 8), D(a + 10)};
    if (memcmp(last, v, sizeof v)) { memcpy(last, v, sizeof v); LOG("glOrtho %g %g %g %g %g %g", v[0], v[1], v[2], v[3], v[4], v[5]); }
    glOrtho(v[0], v[1], v[2], v[3], v[4], v[5]);
    return 0;
}
G(glScalef, 3, glScalef(F(a[0]), F(a[1]), F(a[2])))
G(glClearDepth, 2, glClearDepth(D(a)))
G(glDepthRange, 4, glDepthRange(D(a), D(a + 2)))
G(glClear, 1, glClear(a[0]))
/* Front-buffer rendering (the driver draws movies/2D straight to GL_FRONT) is not shown by the
   macOS GL (it composites the back buffer only): draw to the back buffer and present on flush. */
static __thread bool front_mode;
K(xglDrawBuffer) {
    front_mode = a[0] == GL_FRONT || a[0] == GL_FRONT_AND_BACK;
    glDrawBuffer(GL_COLOR_ATTACHMENT0_EXT);   /* front/back both mean the offscreen target */
    return 0;
}
K(xglReadBuffer) { glReadBuffer(GL_COLOR_ATTACHMENT0_EXT); return 0; }
/* front-buffer drawing: show it at most once per 8 ms (flushes come many times per frame) */
static void present_front(void) {
    static __thread uint64_t last;
    if (!front_mode) return;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now - last < 8000000) return;
    last = now;
    present();
}
K(xglFlush) { glFlush(); present_front(); return 0; }
K(xglFinish) { glFinish(); present_front(); return 0; }
/* reads come in game pixels: read the scaled region and sample it back down */
static int px_bytes(GLenum fmt, GLenum type) {
    int comps = fmt == GL_RGBA || fmt == GL_BGRA ? 4 : fmt == GL_RGB || fmt == GL_BGR ? 3 : fmt == GL_LUMINANCE_ALPHA ? 2 : 1;
    switch (type) {
    case GL_UNSIGNED_BYTE: case GL_BYTE: return comps;
    case GL_UNSIGNED_SHORT: case GL_SHORT: return 2 * comps;
    case GL_UNSIGNED_INT: case GL_INT: case GL_FLOAT: return 4 * comps;
    case GL_UNSIGNED_INT_8_8_8_8: case GL_UNSIGNED_INT_8_8_8_8_REV: return 4;
    default: return 2;   /* packed 16-bit formats */
    }
}
K(xglReadPixels) {
    int x = a[0], y = a[1], w = a[2], h = a[3];
    if (fbo_w == game_w && fbo_h == game_h) { glReadPixels(x, y, w, h, a[4], a[5], P(a[6])); return 0; }
    int bpp = px_bytes(a[4], a[5]);
    GLint align = 4; glGetIntegerv(GL_PACK_ALIGNMENT, &align);
    int sx0 = (int)lround(x * kx()), sy0 = (int)lround(y * ky()), sw = (int)lround(w * kx()), sh = (int)lround(h * ky());
    if (sw <= 0 || sh <= 0 || w <= 0 || h <= 0) return 0;
    uint8_t *tmp = malloc((size_t)sw * sh * bpp);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(sx0, sy0, sw, sh, a[4], a[5], tmp);
    glPixelStorei(GL_PACK_ALIGNMENT, align);
    int stride = (w * bpp + align - 1) / align * align;
    uint8_t *out = P(a[6]);
    for (int r = 0; r < h; r++) {
        int srow = (int)((r + 0.5) * sh / h); if (srow >= sh) srow = sh - 1;
        for (int col = 0; col < w; col++) {
            int scol = (int)((col + 0.5) * sw / w); if (scol >= sw) scol = sw - 1;
            memcpy(out + (size_t)r * stride + col * bpp, tmp + ((size_t)srow * sw + scol) * bpp, bpp);
        }
    }
    free(tmp);
    return 0;
}
G(glEnable, 1, glEnable(a[0]))
G(glDisable, 1, glDisable(a[0]))
G(glBindTexture, 2, glBindTexture(a[0], a[1]))
G(glDeleteTextures, 2, glDeleteTextures(a[0], P(a[1])))
G(glFrontFace, 1, glFrontFace(a[0]))
G(glClearColor, 4, glClearColor(F(a[0]), F(a[1]), F(a[2]), F(a[3])))
G(glShadeModel, 1, glShadeModel(a[0]))
G(glFogf, 2, glFogf(a[0], F(a[1])))
G(glFogfv, 2, glFogfv(a[0], P(a[1])))
G(glFogi, 2, glFogi(a[0], a[1]))
G(glFogCoordf, 1, glFogCoordf(F(a[0])))
G(glDepthFunc, 1, glDepthFunc(a[0]))
G(glAlphaFunc, 2, glAlphaFunc(a[0], F(a[1])))
G(glBlendFunc, 2, glBlendFunc(a[0], a[1]))
/* Texture filtering fix (like the community patch's nfs5.ini Filtering=1): the game asks for
   GL_NEAREST (point sampling) on many textures; force bilinear. */
static int force_filter = -1;
static int filtering_enabled(void) {
    if (force_filter >= 0) return force_filter;
    force_filter = 1;
    char p[2048]; host_path("nfs5.ini", p, sizeof p);
    FILE *f = fopen(p, "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) if (!strncasecmp(line, "Filtering=", 10)) force_filter = atoi(line + 10) != 0;
        fclose(f);
    }
    const char *e = getenv("NFS_FILTERING");
    if (e) force_filter = atoi(e) != 0;
    LOG("texture filtering fix: %s", force_filter ? "on" : "off");
    return force_filter;
}
K(xglTexParameteri) {
    uint32_t v = a[2];
    if (filtering_enabled() && (a[1] == GL_TEXTURE_MAG_FILTER || a[1] == GL_TEXTURE_MIN_FILTER)) {
        if (v == GL_NEAREST) v = GL_LINEAR;
        else if (v == GL_NEAREST_MIPMAP_NEAREST) v = GL_LINEAR_MIPMAP_NEAREST;
        else if (v == GL_NEAREST_MIPMAP_LINEAR) v = GL_LINEAR_MIPMAP_LINEAR;
    }
    glTexParameteri(a[0], a[1], v);
    return 0;
}
G(glTexEnvi, 3, glTexEnvi(a[0], a[1], a[2]))
G(glTexEnvf, 3, glTexEnvf(a[0], a[1], F(a[2])))
/* anisotropic filtering (16x) on every texture: sharp textures at grazing angles */
/* debug: NFS_TEXSTATS=1 logs a histogram of uploads (call, level, size, format) every 10 s (from swaps) */
static int texstat_on = -1;
static struct { char what; uint32_t level, w, h, fmt, n; } tst[256];
static int ntst;
static pthread_mutex_t tst_lock = PTHREAD_MUTEX_INITIALIZER;
static void texstat(const char *what, uint32_t level, uint32_t w, uint32_t h, uint32_t fmt) {
    if (texstat_on < 0) texstat_on = getenv("NFS_TEXSTATS") != NULL;
    if (!texstat_on) return;
    pthread_mutex_lock(&tst_lock);
    int i;
    for (i = 0; i < ntst; i++) if (tst[i].what == what[0] && tst[i].level == level && tst[i].w == w && tst[i].h == h && tst[i].fmt == fmt) break;
    if (i == ntst && ntst < 256) { tst[ntst].what = what[0]; tst[ntst].level = level; tst[ntst].w = w; tst[ntst].h = h; tst[ntst].fmt = fmt; tst[ntst].n = 0; ntst++; }
    if (i < 256) tst[i].n++;
    pthread_mutex_unlock(&tst_lock);
}
static void texstat_dump(void) {
    static uint64_t last;
    if (texstat_on != 1) return;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now - last < 10000000000ull) return;
    last = now;
    pthread_mutex_lock(&tst_lock);
    LOG("texture uploads so far:");
    for (int k = 0; k < ntst; k++) LOG("  %s level %u %ux%u fmt %#x: %u", tst[k].what == 'I' ? "TexImage" : "TexSubImage", tst[k].level, tst[k].w, tst[k].h, tst[k].fmt, tst[k].n);
    pthread_mutex_unlock(&tst_lock);
}
/* debug: NFS_TEXDUMP=<dir> writes every uploaded texture (decoded by GL) as PPM */
static void texdump(uint32_t w, uint32_t h, uint32_t ifmt, uint32_t fmt, uint32_t type) {
    static const char *dir; static int n;
    if (!dir && !(dir = getenv("NFS_TEXDUMP"))) return;
    if (w < 32 || h < 32 || n > 3000) return;
    uint8_t *px = malloc((size_t)w * h * 4);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    char path[1200]; snprintf(path, sizeof path, "%s/tex_%04d_%ux%u_if%x_f%x_t%x.ppm", dir, n++, w, h, ifmt, fmt, type);
    FILE *f = fopen(path, "wb");
    if (f) { fprintf(f, "P6 %u %u 255\n", w, h); for (size_t i = 0; i < (size_t)w * h; i++) fwrite(px + 4 * i, 1, 3, f); fclose(f); }
    free(px);
}
K(xglTexImage2D) {
    texstat("I", a[1], a[3], a[4], a[2]);
    glTexImage2D(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], P(a[8]));
    if (a[1] == 0 && a[8]) texdump(a[3], a[4], a[2], a[6], a[7]);
    if (a[1] == 0 && filtering_enabled()) {
        static __thread GLfloat maxa = -1;
        if (maxa < 0) { maxa = 1; glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &maxa); if (maxa > 16) maxa = 16; }
        glTexParameterf(a[0], GL_TEXTURE_MAX_ANISOTROPY_EXT, maxa);
    }
    return 0;
}
K(xglTexSubImage2D) {
    texstat("S", a[1], a[4], a[5], a[6]);
    glTexSubImage2D(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], P(a[8]));
    if (a[1] == 0 && a[2] == 0 && a[3] == 0) {
        GLint tw = 0, th = 0, ifmt = 0;
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &tw);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &th);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &ifmt);
        if (getenv("NFS_TEXDUMP") && tw == (GLint)a[4] && th == (GLint)a[5]) texdump(a[4], a[5], ifmt, a[6], a[7]);
    }
    return 0;
}
G(glDepthMask, 1, glDepthMask(a[0] & 255))
G(glStencilFunc, 3, glStencilFunc(a[0], a[1], a[2]))
G(glStencilOp, 3, glStencilOp(a[0], a[1], a[2]))
K(xglLineWidth) { g_lw = F(a[0]); glLineWidth(g_lw * (float)kx()); return 0; }
G(glGenTextures, 2, glGenTextures(a[0], P(a[1])))
G(glActiveTexture, 1, glActiveTexture(a[0]))
G(glMultiTexCoord2f, 3, glMultiTexCoord2f(a[0], F(a[1]), F(a[2])))
G(glMultiTexCoord4f, 5, glMultiTexCoord4f(a[0], F(a[1]), F(a[2]), F(a[3]), F(a[4])))
K(xglGetError) { return glGetError(); }
K(xglGetIntegerv) { glGetIntegerv(a[0], P(a[1])); return 0; }

#define S(n, k) {"opengl32", #n, x##n, k, false}
#define W(n, k) {"opengl32", #n, n, k, false}
static const Import T[] = {
    W(wglCreateContext, 1), W(wglMakeCurrent, 2), W(wglDeleteContext, 1), W(wglSwapBuffers, 1),
    W(wglGetProcAddress, 1), W(wglSwapIntervalEXT, 1), W(wglGetExtensionsStringEXT, 0), W(wglGetExtensionsStringARB, 1),
    S(glGetString, 1), S(glColor4ubv, 1), S(glSecondaryColor3ubv, 1), S(glTexCoord2f, 2), S(glTexCoord4f, 4),
    S(glVertex2f, 2), S(glVertex3f, 3), S(glBegin, 1), S(glEnd, 0), S(glScissor, 4), S(glViewport, 4),
    S(glHint, 2), S(glMatrixMode, 1), S(glLoadIdentity, 0), S(glOrtho, 12), S(glScalef, 3), S(glClearDepth, 2),
    S(glDepthRange, 4), S(glClear, 1), S(glFlush, 0), S(glFinish, 0), S(glReadBuffer, 1), S(glDrawBuffer, 1),
    S(glReadPixels, 7), S(glEnable, 1), S(glDisable, 1), S(glBindTexture, 2), S(glDeleteTextures, 2),
    S(glFrontFace, 1), S(glClearColor, 4), S(glShadeModel, 1), S(glFogf, 2), S(glFogfv, 2), S(glFogi, 2),
    S(glFogCoordf, 1), S(glDepthFunc, 1), S(glAlphaFunc, 2), S(glBlendFunc, 2), S(glTexParameteri, 3),
    S(glTexEnvi, 3), S(glTexEnvf, 3), S(glTexImage2D, 9), S(glTexSubImage2D, 9), S(glDepthMask, 1),
    S(glStencilFunc, 3), S(glStencilOp, 3), S(glLineWidth, 1), S(glGenTextures, 2), S(glActiveTexture, 1),
    S(glMultiTexCoord2f, 3), S(glMultiTexCoord4f, 5), S(glGetError, 0), S(glGetIntegerv, 2),
    /* extension names the driver may ask for with a suffix */
    {"opengl32", "glFogCoordfEXT", xglFogCoordf, 1}, {"opengl32", "glSecondaryColor3ubvEXT", xglSecondaryColor3ubv, 1},
    {"opengl32", "glActiveTextureARB", xglActiveTexture, 1}, {"opengl32", "glMultiTexCoord2fARB", xglMultiTexCoord2f, 3},
    {"opengl32", "glMultiTexCoord4fARB", xglMultiTexCoord4f, 5},
};
void gl_init(void) { register_imports(T, sizeof T / sizeof T[0]); }

/* ---- shared with the Glide layer (glide.c): one GL context on the render thread, same offscreen target ---- */
/* Glide has no notion of a current context and the driver calls it from several threads:
   glide.c serializes all calls; here the context follows the calling thread. */
static SDL_GLContext glide_ctx;
static pthread_t glide_owner;
static bool glide_owned;
/* fast path: the context is current here and the frame buffer bound (until the next present or
   glide_gl_invalidate); the full check runs once per frame instead of on every Glide call */
static bool attach_valid;
void glide_gl_invalidate(void) { attach_valid = false; }
void glide_gl_attach(void) {
    if (attach_valid && glide_owned && pthread_equal(glide_owner, pthread_self())) return;
    glide_drv_active = true;
    if (!glide_ctx) {
        CtxReq r = {0};
        if (!SDL_RunOnMainThread(main_create_ctx, &r, true)) fatal("SDL_RunOnMainThread");
        glide_ctx = r.ctx;
        LOG("OpenGL context created (Glide)");
    }
    if (!glide_owned || !pthread_equal(glide_owner, pthread_self())) {
        if (!SDL_GL_MakeCurrent(main_sdl_window(), glide_ctx)) fatal("SDL_GL_MakeCurrent: %s", SDL_GetError());
        SDL_GL_SetSwapInterval(vsync_interval());
        glide_owner = pthread_self(); glide_owned = true;
    }
    ensure_fbo();
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
    glDrawBuffer(GL_COLOR_ATTACHMENT0_EXT);
    glReadBuffer(GL_COLOR_ATTACHMENT0_EXT);
    attach_valid = true;
}
void glide_gl_present(void) { present(); attach_valid = false; }
void glide_gl_target(int *fw, int *fh, int *gw, int *gh) { ensure_fbo(); *fw = fbo_w; *fh = fbo_h; *gw = game_w; *gh = game_h; }
