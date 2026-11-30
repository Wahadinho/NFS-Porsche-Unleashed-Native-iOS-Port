#include <TargetConditionals.h>
/* Glide 3 for the recompiled Glide THRASH driver (voodoo2z.dll); drawing goes through a render backend (rbackend.h).
   Glide hands over screen-space vertices (x, y in pixels, 1/w, s/w, t/w, colors 0..255); the
   combine units, table fog, alpha test, chroma key and the W buffer are done in one GLSL program.
   The game resolution is mapped onto the (possibly larger) offscreen target shared with gl.c. */
#include "rt.h"
#include "rbackend.h"
#include <SDL3/SDL.h>
#include <math.h>
#include <time.h>
#include <strings.h>

/* every entry point runs under one lock with the GL context current on the calling thread */
#include <pthread.h>
static pthread_mutex_t glide_lock;
static pthread_once_t glide_once = PTHREAD_ONCE_INIT;
static void glide_lock_init(void) {
    pthread_mutexattr_t at; pthread_mutexattr_init(&at); pthread_mutexattr_settype(&at, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&glide_lock, &at);
}
static bool gl_ready;
#define K(name) \
    static uint32_t name##_impl(CPU *c, const uint32_t *a); \
    static uint32_t name(CPU *c, const uint32_t *a) { \
        pthread_once(&glide_once, glide_lock_init); pthread_mutex_lock(&glide_lock); \
        if (gl_ready) rb_attach(); \
        uint32_t r = name##_impl(c, a); \
        pthread_mutex_unlock(&glide_lock); return r; } \
    static uint32_t name##_impl(CPU *c, const uint32_t *a)
static inline float F(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static inline float rdf(uint32_t addr) { float f; memcpy(&f, MEM + addr, 4); return f; }

void game_set_mode(int w, int h);

/* ---------------- state ---------------- */
enum { P_XY = 0x01, P_Z = 0x02, P_W = 0x03, P_Q = 0x04, P_FOG = 0x05, P_A = 0x10, P_RGB = 0x20, P_PARGB = 0x30,
       P_ST0 = 0x40, P_ST1 = 0x41, P_Q0 = 0x50, P_Q1 = 0x51 };
static int off_xy = -1, off_z = -1, off_w = -1, off_q = -1, off_fog = -1, off_a = -1, off_rgb = -1, off_pargb = -1,
           off_st[2] = {-1, -1}, off_q_tmu[2] = {-1, -1};
static int win_w = 640, win_h = 480, origin_lower;
static int coord_space;                     /* 0 window, 1 clip (not used by THRASH) */
static int cull_mode;
static int depth_mode, depth_func = 1, depth_mask = 1, depth_bias;
static int alpha_test_func = 7; static float alpha_ref;
static int fog_mode; static uint32_t fog_color; static uint8_t fog_table[64];
static int chroma_on; static uint32_t chroma_value;
static int color_mask_rgb = 1, color_mask_a = 1;
static int clip[4] = {0, 0, 640, 480};
static int render_front;
static bool frame_fog;   /* fog used in this frame (race detection, see glide_in_race) */

/* combine units: [0] color, [1] alpha */
typedef struct Comb { int func, factor, local, other, invert; } Comb;
static Comb cc = {1, 0, 0, 0, 0}, ac = {1, 0, 0, 0, 0};
typedef struct TexComb { int rgb_func, rgb_factor, a_func, a_factor, rgb_inv, a_inv; } TexComb;
static TexComb tc[2] = {{1, 0, 1, 0, 0, 0}, {1, 0, 1, 0, 0, 0}};

/* textures: Glide texture memory addresses -> GL textures */
typedef struct GTex {
    int tmu; uint32_t addr; int id;   /* backend texture */
    int large_log2, small_log2, aspect_log2, fmt;
    int w, h;                               /* largest level */
} GTex;
#define MAX_TEX 4096
static GTex texs[MAX_TEX]; static int ntex;
static GTex *bound[2];
static int filt_min[2] = {1, 1}, filt_mag[2] = {1, 1}, clamp_s[2], clamp_t[2], mip_mode[2];
static uint32_t palette[256];
static int tex_enabled_any;

static bool prog;   /* backend set up */
static void gl_setup(void) {
    if (prog) return;
    rb_attach();
    gl_ready = true;
    prog = true;
    rb_fog_table(fog_table);
}

/* ---------------- render state upload ---------------- */
static uint32_t blend_state[4] = {4, 0, 4, 0};
static void apply_state(void) {
    RbState s;
    memset(&s, 0, sizeof s);
    bool use[2];
    for (int t = 0; t < 2; t++) use[t] = bound[t] && off_st[t] >= 0;
    int *k = s.key;
    k[0] = cc.func; k[1] = cc.factor; k[2] = cc.local; k[3] = cc.other; k[4] = cc.invert;
    k[5] = ac.func; k[6] = ac.factor; k[7] = ac.local; k[8] = ac.other; k[9] = ac.invert;
    if (use[0]) { k[10] = tc[0].rgb_func; k[11] = tc[0].rgb_factor; k[12] = tc[0].a_func; k[13] = tc[0].a_factor; k[14] = tc[0].rgb_inv; k[15] = tc[0].a_inv; }
    if (use[1]) { k[16] = tc[1].rgb_func; k[17] = tc[1].rgb_factor; k[18] = tc[1].a_func; k[19] = tc[1].a_factor; k[20] = tc[1].rgb_inv; k[21] = tc[1].a_inv; }
    k[22] = use[0]; k[23] = use[1]; k[24] = off_q_tmu[0] >= 0; k[25] = fog_mode & 0xff;
    k[26] = alpha_test_func; k[27] = chroma_on != 0; k[28] = depth_mode;
    if (fog_mode & 0xff) frame_fog = true;
    s.res[0] = win_w; s.res[1] = win_h;
    /* clip window: Glide coordinates (origin as set at window open) -> top-left */
    s.clip[0] = clip[0]; s.clip[2] = clip[2];
    s.clip[1] = origin_lower ? win_h - clip[3] : clip[1];
    s.clip[3] = origin_lower ? win_h - clip[1] : clip[3];
    for (int t = 0; t < 2; t++) {
        GTex *x = bound[t];
        if (!use[t]) continue;
        RbTexUnit *u = &s.t[t];
        u->tex = x->id;
        u->mip = mip_mode[t] != 0 && x->small_log2 < x->large_log2;
        u->min_linear = filt_min[t]; u->mag_linear = filt_mag[t];
        u->wrap_s = clamp_s[t]; u->wrap_t = clamp_t[t];
        /* s,t span 0..256 over the larger side; the smaller side spans 256 / aspect */
        u->scale[0] = 256.0f; u->scale[1] = 256.0f;
        if (x->aspect_log2 > 0) u->scale[1] = 256.0f / (1 << x->aspect_log2);
        if (x->aspect_log2 < 0) u->scale[0] = 256.0f / (1 << -x->aspect_log2);
    }
    s.fog_color[0] = ((fog_color >> 16) & 255) / 255.0f; s.fog_color[1] = ((fog_color >> 8) & 255) / 255.0f; s.fog_color[2] = (fog_color & 255) / 255.0f;   /* ARGB */
    s.alpha_ref = alpha_ref;
    s.chroma[0] = ((chroma_value >> 16) & 255) / 255.0f; s.chroma[1] = ((chroma_value >> 8) & 255) / 255.0f; s.chroma[2] = (chroma_value & 255) / 255.0f;
    s.bias = depth_bias / 65535.0f;
    s.depth_mode = depth_mode; s.depth_func = depth_func; s.depth_write = depth_mode && depth_mask;
    s.mask_rgb = color_mask_rgb; s.mask_a = color_mask_a;
    memcpy(s.blend, blend_state, sizeof s.blend);
    rb_set_state(&s);
}

/* ---------------- vertices ---------------- */
/* Triangles are batched: vertices go into one array, drawn with a single glDrawArrays when the
   state changes, before anything else touches GL (texture uploads, clears, LFB, swap) or when full. */
enum { VF = RB_VF, MAXV = 3 * 8192 };      /* pos 4, color 4, t0 3, t1 3, fog 1 */
static float vbuf[MAXV * VF];
static int nverts; static int batch_prim = RB_TRIANGLES;
static void flush_batch(void) {
    if (!nverts) return;
    rb_draw(batch_prim, vbuf, nverts);
    nverts = 0;
}
static void batch_room(int prim, int n) {
    if (batch_prim != prim || nverts + n > MAXV) flush_batch();
    batch_prim = prim;
}
static void emit(uint32_t v) {
    float *o = vbuf + (size_t)nverts++ * VF;
    float x = rdf(v + off_xy), y = rdf(v + off_xy + 4);
    if (origin_lower) y = win_h - y;
    float z = off_z >= 0 ? rdf(v + off_z) : 0;
    float oow = off_w >= 0 ? rdf(v + off_w) : off_q >= 0 ? rdf(v + off_q) : 1;
    float r = 255, g = 255, b = 255, al = 255;
    if (off_pargb >= 0) { uint32_t p = rd32(v + off_pargb); al = p >> 24; r = (p >> 16) & 255; g = (p >> 8) & 255; b = p & 255; }
    if (off_rgb >= 0) { r = rdf(v + off_rgb); g = rdf(v + off_rgb + 4); b = rdf(v + off_rgb + 8); }
    if (off_a >= 0) al = rdf(v + off_a);
    o[0] = x; o[1] = y; o[2] = z; o[3] = oow; o[4] = r; o[5] = g; o[6] = b; o[7] = al;
    for (int t = 0; t < 2; t++) {
        float *q = o + 8 + 3 * t;
        if (off_st[t] >= 0) { q[0] = rdf(v + off_st[t]); q[1] = rdf(v + off_st[t] + 4); q[2] = off_q_tmu[t] >= 0 ? rdf(v + off_q_tmu[t]) : oow; }
        else q[0] = q[1] = 0, q[2] = 1;
    }
    o[14] = off_fog >= 0 ? rdf(v + off_fog) / 255.0f : 0;
}
static bool culled(uint32_t a, uint32_t b, uint32_t c) {
    if (!cull_mode) return false;
    float ax = rdf(a + off_xy), ay = rdf(a + off_xy + 4), bx = rdf(b + off_xy), by = rdf(b + off_xy + 4);
    float cx = rdf(c + off_xy), cy = rdf(c + off_xy + 4);
    float area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    return cull_mode == 1 ? area < 0 : area > 0;
}
static bool dirty = true;
static void begin_draw(void) { gl_setup(); if (dirty) { flush_batch(); apply_state(); dirty = false; } }

/* debug: NFS_DRAWLOG=<frame> writes every triangle of that frame (screen box, textures, combine
   state, first vertex) to NFS_DRAWLOG_FILE (default /tmp/nfs_drawlog.txt) */
static int drawlog_frame = -2, swap_count;
static FILE *drawlog;
static void drawlog_tri(uint32_t v0, uint32_t v1, uint32_t v2) {
    /* NFS_DRAWLOG=<first frame>[,<every>,<count>]: one log file per frame, <file>.<frame> */
    static int every = 1, count = 1, done_frames, open_frame = -1;
    if (drawlog_frame == -2) { const char *e = getenv("NFS_DRAWLOG"); drawlog_frame = e ? atoi(e) : -1;
                               if (e && sscanf(e, "%*d,%d,%d", &every, &count) < 2) { every = 1; count = 1; } if (every < 1) every = 1; }
    if (drawlog_frame < 0) return;
    if (drawlog && open_frame != swap_count) { fclose(drawlog); drawlog = NULL; if (++done_frames >= count) { drawlog_frame = -1; return; } }
    if (swap_count < drawlog_frame || (swap_count - drawlog_frame) % every) return;
    if (!drawlog) { const char *f = getenv("NFS_DRAWLOG_FILE"); char path[1200]; snprintf(path, sizeof path, "%s.%05d", f ? f : "/tmp/nfs_drawlog", swap_count);
                    drawlog = fopen(path, "w"); open_frame = swap_count; if (!drawlog) { drawlog_frame = -1; return; } }
    uint32_t v[3] = {v0, v1, v2}; float x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
    for (int i = 0; i < 3; i++) { float x = rdf(v[i] + off_xy), y = rdf(v[i] + off_xy + 4); x0 = fminf(x0, x); x1 = fmaxf(x1, x); y0 = fminf(y0, y); y1 = fmaxf(y1, y); }
    fprintf(drawlog, "box %.0f,%.0f-%.0f,%.0f", x0, y0, x1, y1);
    for (int t = 0; t < 2; t++) {   /* each texture once, as PPM (alpha as a second image) next to the log */
        GTex *x = bound[t]; static uint32_t done[512]; static int nd;
        if (!x || off_st[t] < 0) continue;
        int k; for (k = 0; k < nd && done[k] != x->id; k++) {}
        if (k < nd || nd == 512) continue;
        done[nd++] = x->id;
        const char *f = getenv("NFS_DRAWLOG_FILE"); char path[1200];
        uint8_t *px = malloc((size_t)x->w * x->h * 4);
        rb_tex_read(x->id, x->w, x->h, px);
        snprintf(path, sizeof path, "%s.tex_%x.ppm", f ? f : "/tmp/nfs_drawlog", x->addr);
        FILE *o = fopen(path, "wb");
        if (o) { fprintf(o, "P6 %d %d 255\n", x->w, x->h * 2);
                 for (int i = 0; i < x->w * x->h; i++) fwrite(px + 4 * i, 1, 3, o);
                 for (int i = 0; i < x->w * x->h; i++) { uint8_t a3[3] = {px[4 * i + 3], px[4 * i + 3], px[4 * i + 3]}; fwrite(a3, 1, 3, o); }
                 fclose(o); }
        free(px);
    }
    for (int t = 0; t < 2; t++) { GTex *x = bound[t]; if (x && off_st[t] >= 0) fprintf(drawlog, " t%d=%x:%dx%d f%x lod%d-%d mip%d", t, x->addr, x->w, x->h, x->fmt, x->large_log2, x->small_log2, mip_mode[t]); }
    fprintf(drawlog, " cc=%d,%d,%d,%d,%d ac=%d,%d,%d,%d,%d tc0=%d,%d,%d,%d tc1=%d,%d,%d,%d chroma=%d at=%d",
            cc.func, cc.factor, cc.local, cc.other, cc.invert, ac.func, ac.factor, ac.local, ac.other, ac.invert,
            tc[0].rgb_func, tc[0].rgb_factor, tc[0].a_func, tc[0].a_factor, tc[1].rgb_func, tc[1].rgb_factor, tc[1].a_func, tc[1].a_factor, chroma_on, alpha_test_func);
    if (off_pargb >= 0) fprintf(drawlog, " argb=%08x", rd32(v0 + off_pargb));
    if (off_rgb >= 0) fprintf(drawlog, " rgb=%.0f,%.0f,%.0f", rdf(v0 + off_rgb), rdf(v0 + off_rgb + 4), rdf(v0 + off_rgb + 8));
    if (off_a >= 0) fprintf(drawlog, " a=%.0f", rdf(v0 + off_a));
    for (int i = 0; i < 3; i++) if (off_st[0] >= 0) fprintf(drawlog, " st=%.3g,%.3g/%.3g", rdf(v[i] + off_st[0]), rdf(v[i] + off_st[0] + 4), off_w >= 0 ? rdf(v[i] + off_w) : 0);
    fputc('\n', drawlog);
}
K(grDrawTriangle) {
    begin_draw();
    if (drawlog_frame != -1) drawlog_tri(a[0], a[1], a[2]);
    if (culled(a[0], a[1], a[2])) return 0;
    batch_room(RB_TRIANGLES, 3); emit(a[0]); emit(a[1]); emit(a[2]);
    return 0;
}
K(grAADrawTriangle) { begin_draw(); if (culled(a[0], a[1], a[2])) return 0; batch_room(RB_TRIANGLES, 3); emit(a[0]); emit(a[1]); emit(a[2]); return 0; }
K(grDrawLine) { begin_draw(); batch_room(RB_LINES, 2); emit(a[0]); emit(a[1]); return 0; }
K(grDrawPoint) { begin_draw(); batch_room(RB_POINTS, 1); emit(a[0]); return 0; }

K(grVertexLayout) {   /* (param, offset, mode) */
    int o = a[2] ? (int)a[1] : -1;
    switch (a[0]) {
    case P_XY: off_xy = o; break; case P_Z: off_z = o; break; case P_W: off_w = o; break; case P_Q: off_q = o; break;
    case P_FOG: off_fog = o; break; case P_A: off_a = o; break; case P_RGB: off_rgb = o; break; case P_PARGB: off_pargb = o; break;
    case P_ST0: off_st[0] = o; break; case P_ST1: off_st[1] = o; break; case P_Q0: off_q_tmu[0] = o; break; case P_Q1: off_q_tmu[1] = o; break;
    default: TRACE("grVertexLayout: param %#x ignored", a[0]);
    }
    dirty = true;   /* rare (setup only) */
    return 0;
}
K(grCoordinateSpace) { coord_space = a[0]; if (a[0]) LOG("Glide: clip coordinate space not supported"); return 0; }

/* ---------------- state functions ---------------- */
#define SET(var, val) do { __typeof__(var) _v = (val); if (memcmp(&(var), &_v, sizeof _v)) { var = _v; dirty = true; } } while (0)
K(grColorCombine) { SET(cc, ((Comb){a[0], a[1], a[2], a[3], a[4]})); return 0; }
K(grAlphaCombine) { SET(ac, ((Comb){a[0], a[1], a[2], a[3], a[4]})); return 0; }
K(grTexCombine) { int t = a[0] & 1; SET(tc[t], ((TexComb){a[1], a[2], a[3], a[4], a[5], a[6]})); return 0; }
K(grAlphaBlendFunction) {   /* (rgb_sf, rgb_df, alpha_sf, alpha_df): kept, applied with the rest of the state */
    if (memcmp(blend_state, a, sizeof blend_state)) { memcpy(blend_state, a, sizeof blend_state); dirty = true; }
    return 0;
}
K(grAlphaTestFunction) { SET(alpha_test_func, a[0] & 7); return 0; }
K(grAlphaTestReferenceValue) { SET(alpha_ref, (a[0] & 255) / 255.0f); return 0; }
K(grDepthBufferMode) { SET(depth_mode, a[0]); return 0; }
K(grDepthBufferFunction) { SET(depth_func, a[0] & 7); return 0; }
K(grDepthMask) { SET(depth_mask, a[0] != 0); return 0; }
K(grDepthBiasLevel) { SET(depth_bias, (int16_t)a[0]); return 0; }
K(grCullMode) { cull_mode = a[0]; return 0; }
K(grColorMask) { SET(color_mask_rgb, a[0] != 0); SET(color_mask_a, a[1] != 0); return 0; }
K(grClipWindow) { SET(clip[0], (int)a[0]); SET(clip[1], (int)a[1]); SET(clip[2], (int)a[2]); SET(clip[3], (int)a[3]); return 0; }
K(grChromakeyMode) { SET(chroma_on, a[0] != 0); return 0; }
K(grChromakeyValue) { SET(chroma_value, a[0]); return 0; }
K(grDitherMode) { return 0; }
K(grEnable) { return 0; }
K(grDisable) { return 0; }
K(grFogMode) { SET(fog_mode, a[0]); return 0; }
K(grFogColorValue) { SET(fog_color, a[0]); return 0; }
K(grFogTable) { flush_batch();
    gl_setup();
    memcpy(fog_table, MEM + a[0], 64);
    rb_fog_table(fog_table);
    return 0;
}
K(grRenderBuffer) { flush_batch(); render_front = a[0] == 0; return 0; }
K(grErrorSetCallback) { return 0; }
K(grSstSelect) { return 0; }
K(grGlideInit) { return 0; }
K(grGlideShutdown) { return 0; }
K(grFinish) { flush_batch(); rb_finish(); return 0; }
static float gamma_rgb[3] = {1, 1, 1};
K(guGammaCorrectionRGB) { gamma_rgb[0] = F(a[0]); gamma_rgb[1] = F(a[1]); gamma_rgb[2] = F(a[2]); return 0; }

/* ---------------- window / buffers ---------------- */
static int RES[][2] = {{320, 200}, {320, 240}, {400, 256}, {512, 384}, {640, 200}, {640, 350}, {640, 400}, {640, 480},
    {800, 600}, {960, 720}, {856, 480}, {512, 256}, {1024, 768}, {1280, 1024}, {1600, 1200}, {400, 300}, {1152, 864},
    {1280, 960}, {1600, 1024}, {1792, 1344}, {1856, 1392}, {1920, 1440}, {2048, 1536}, {2048, 2048}};
#define NRES (int)(sizeof RES / sizeof *RES)
#include <objc/runtime.h>
#include <objc/message.h>
typedef struct { double top, left, bottom, right; } EdgeInsets;
typedef struct { double x, y, w, h; } Rect4;
static double screen_visible_aspect(void) {
    id cls = (id)objc_getClass("NSScreen");
    id scr = cls ? ((id (*)(id, SEL))objc_msgSend)(cls, sel_registerName("mainScreen")) : NULL;
    if (scr) {
        Rect4 f = ((Rect4 (*)(id, SEL))objc_msgSend)(scr, sel_registerName("frame"));
        EdgeInsets in = {0, 0, 0, 0};
        if (class_respondsToSelector(object_getClass(scr), sel_registerName("safeAreaInsets")))
            in = ((EdgeInsets (*)(id, SEL))objc_msgSend)(scr, sel_registerName("safeAreaInsets"));
        double h = f.h - in.top - in.bottom, w = f.w - in.left - in.right;
        if (w > 0 && h > 0) return w / h;
    }
    const SDL_DisplayMode *dm = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
    return dm && dm->h ? (double)dm->w / dm->h : 16.0 / 10.0;
}
/* The Glide driver's only wide mode (856x480, 16:9) is resized to the Mac display's shape at height
   480: the game lists it in its menu and lays out its HUD for it, so a wide screen gets no black
   bars and a large HUD (the image itself is rendered at window resolution anyway). */
void glide_set_wide_mode(uint32_t driver_base) {
    /* the visible full-screen area: on MacBooks with a notch macOS puts full-screen apps below it */
    double aspect = screen_visible_aspect();
    const char *e = getenv("NFS_WIDE_ASPECT"); if (e && atof(e) > 1) aspect = atof(e);
    int h = 480, w = (int)(h * aspect / 4 + 0.5) * 4;
    if (w < 640) return;   /* not a wide display */
    uint32_t rec = driver_base + 0x140e0 + 40 * 10;   /* THRASH mode 11 = Glide resolution 0xa */
    if (rd32(rec + 16) != 856 || rd32(rec + 20) != 480 || rd32(driver_base + 0x14410 + 4 * 11) != 0xa) {
        LOG("Glide driver mode table not as expected: wide mode left alone"); return;
    }
    wr32(rec + 16, w);
    RES[0xa][0] = w; RES[0xa][1] = h;
    LOG("wide mode: %dx%d (display aspect %.3f)", w, h, aspect);
}
K(grSstWinOpen) { flush_batch();   /* (hwnd, resolution, refresh, colorFormat, origin, nColBuffers, nAuxBuffers) */
    int r = (int)a[1];
    if (r < 0 || r >= NRES) { LOG("grSstWinOpen: resolution %d", r); r = 7; }
    win_w = RES[r][0]; win_h = RES[r][1];
    origin_lower = a[4] == 1;
    clip[0] = 0; clip[1] = 0; clip[2] = win_w; clip[3] = win_h;
    game_set_mode(win_w, win_h);
    gl_setup();
    dirty = true;
    LOG("Glide window %dx%d origin %s", win_w, win_h, origin_lower ? "lower-left" : "upper-left");
    return 0x7000;
}
K(grSstWinClose) { flush_batch(); return 1; }
/* the profile stores an index into this list (Graphics.Resolutions); order as nGlide reports it */
static const int QUERY_RES[] = {7, 8, 0xc, 0x10, 0x11, 0xd, 0xe, 0x15, 0x16};
K(grQueryResolutions) {   /* (template*, output*) */
    int n = sizeof QUERY_RES / sizeof *QUERY_RES;
    for (int i = 0; i < n && a[1]; i++) {
        uint32_t o = a[1] + 16 * i;
        wr32(o, QUERY_RES[i]); wr32(o + 4, 0); wr32(o + 8, 2); wr32(o + 12, 1);
    }
    return 16 * n;
}
K(grBufferClear) { flush_batch();   /* (color ARGB, alpha, depth) */
    begin_draw();
    uint32_t col = a[0];
    float rgba[4] = {((col >> 16) & 255) / 255.0f, ((col >> 8) & 255) / 255.0f, (col & 255) / 255.0f, (a[1] & 255) / 255.0f};
    rb_clear(rgba, depth_mode == 2 || depth_mode == 4 ? 1.0 : (a[2] & 0xffff) / 65535.0, depth_mode != 0, depth_mask);
    return 0;
}
/* "in a race" = fogged 3D was drawn within the last second (menus and the garage draw no fog):
   gl.c applies the 60 FPS lock only then */
static int fogless_frames = 1000;
bool glide_in_race(void) { return fogless_frames < 60; }
__attribute__((weak)) void cov_frame(int n) { (void)n; }   /* tools/cov: coverage build overrides it */
K(grBufferSwap) { flush_batch();
    gl_setup();
    swap_count++;
    cov_frame(swap_count);
    { bool was = glide_in_race(); fogless_frames = frame_fog ? 0 : fogless_frames + 1; frame_fog = false;
      if (was != glide_in_race()) LOG("race view %s (frame %d)", glide_in_race() ? "on" : "off", swap_count); }
    {   /* debug: NFS_TICKLOG=1 logs every 600 frames how many 128 Hz game ticks each frame advanced */
        static int on = -1; static uint32_t last; static int hist[8], n;
        if (on < 0) on = getenv("NFS_TICKLOG") != NULL;
        if (on) {
            uint32_t t = rd32(0x6b7c40), d = t - last; last = t;
            hist[d > 7 ? 7 : d]++;
            /* the game's 64 Hz race time [0x6559ec] and its step target [0x606a9c] */
            static uint32_t lt, ls; static int ht[4], hs[4];
            uint32_t gt = rd32(0x6559ec), gs = rd32(0x606a9c);
            ht[gt - lt > 3 ? 3 : gt - lt]++; hs[gs - ls > 3 ? 3 : gs - ls]++; lt = gt; ls = gs;
            if (++n % 600 == 0) {
                LOG("ticks per frame: 0:%d 1:%d 2:%d 3:%d 4:%d 5:%d 6:%d 7+:%d | time64 0:%d 1:%d 2:%d 3+:%d | steps 0:%d 1:%d 2:%d 3+:%d",
                    hist[0], hist[1], hist[2], hist[3], hist[4], hist[5], hist[6], hist[7], ht[0], ht[1], ht[2], ht[3], hs[0], hs[1], hs[2], hs[3]);
                memset(hist, 0, sizeof hist); memset(ht, 0, sizeof ht); memset(hs, 0, sizeof hs);
            }
        }
    }
    {   /* debug: NFS_PEEK=<frame>:<addr>,<addr>... logs guest dwords (hex and float) at that frame */
        static const char *pk = (const char *)1;
        if (pk == (const char *)1) pk = getenv("NFS_PEEK");
        if (pk && atoi(pk) == swap_count)
            for (const char *q = strchr(pk, ':'); q && *++q; q = strchr(q, ',')) {
                uint32_t ad = strtoul(q, NULL, 16), v = rd32(ad);
                LOG("peek %#x = %#x (%d, %g)", ad, v, (int32_t)v, F(v));
            }
    }
    rb_present();
    dirty = true;
    return 0;
}

/* ---------------- grGet / strings ---------------- */
#define TMU_MEM (16u << 20)
K(grGet) {   /* (pname, plength, params*) */
    uint32_t p = a[2], v = 0;
    switch (a[0]) {
    case 0x01: v = 16; break;                    /* GR_BITS_DEPTH */
    case 0x02: if (a[1] >= 16) { wr32(p, 8); wr32(p + 4, 8); wr32(p + 8, 8); wr32(p + 12, 8); return 16; } v = 8; break;
    case 0x04: v = 64; break;                    /* GR_FOG_TABLE_ENTRIES */
    case 0x05: v = 256; break;                   /* GR_GAMMA_TABLE_ENTRIES */
    case 0x06: v = 1024; break;                  /* GR_GLIDE_STATE_SIZE */
    case 0x07: v = 256; break;                   /* GR_GLIDE_VERTEXLAYOUT_SIZE */
    case 0x08: v = 0; break;                     /* GR_IS_BUSY */
    case 0x0a: v = 256; break;                   /* GR_MAX_TEXTURE_SIZE */
    case 0x0b: v = 3; break;                     /* GR_MAX_TEXTURE_ASPECT_RATIO (log2) */
    case 0x0c: v = 16u << 20; break;             /* GR_MEMORY_FB */
    case 0x0d: v = TMU_MEM; break;               /* GR_MEMORY_TMU */
    case 0x0e: v = 0; break;                     /* GR_MEMORY_UMA */
    case 0x0f: v = 1; break;                     /* GR_NUM_BOARDS */
    case 0x10: v = 0; break;                     /* GR_NON_POWER_OF_TWO_TEXTURES */
    case 0x11: v = 2; break;                     /* GR_NUM_FB */
    case 0x13: v = 2; break;                     /* GR_NUM_TMU */
    case 0x14: v = 0; break;                     /* GR_PENDING_BUFFERSWAPS */
    case 0x15: case 0x16: v = 1; break;          /* revisions */
    case 0x1e: v = 8; break;                     /* GR_TEXTURE_ALIGN */
    case 0x21: if (a[1] >= 8) { wr32(p, 0); wr32(p + 4, 0xffffffff); return 8; } break;
    case 0x22: if (a[1] >= 8) { wr32(p, 0xffff); wr32(p + 4, 0); return 8; } break;
    case 0x20: if (a[1] >= 16) { wr32(p, 0); wr32(p + 4, 0); wr32(p + 8, win_w); wr32(p + 12, win_h); return 16; } break;
    case 0x2a: v = 8; break;                     /* GR_BITS_GAMMA */
    default: LOG("grGet(%#x) unknown", a[0]); return 0;
    }
    if (a[1] >= 4 && p) wr32(p, v);
    return 4;
}
static uint32_t str_ext, str_hw, str_rend, str_vendor, str_ver;
K(grGetString) {
    if (!str_ext) {
        str_ext = host_strdup(""); str_hw = host_strdup("Voodoo2"); str_rend = host_strdup("Glide");
        str_vendor = host_strdup("3Dfx Interactive"); str_ver = host_strdup("3.10");
    }
    switch (a[0]) { case 0xa0: return str_ext; case 0xa1: return str_hw; case 0xa2: return str_rend; case 0xa3: return str_vendor; default: return str_ver; }
}

/* ---------------- textures ---------------- */
static int bpp_of(int fmt) { return fmt >= 8 ? 2 : 1; }
static int lod_w(int lod_log2, int aspect) { int s = 1 << lod_log2; return aspect >= 0 ? s : s >> -aspect; }
static int lod_h(int lod_log2, int aspect) { int s = 1 << lod_log2; return aspect >= 0 ? s >> aspect : s; }
static uint32_t level_bytes(int lod, int aspect, int fmt) {
    int w = lod_w(lod, aspect), h = lod_h(lod, aspect);
    if (w < 1) w = 1; if (h < 1) h = 1;
    return (uint32_t)w * h * bpp_of(fmt);
}
K(grTexCalcMemRequired) {   /* (small_lod, large_lod, aspect, fmt) */
    uint32_t n = 0;
    for (int l = (int)a[1]; l >= (int)a[0]; l--) n += (level_bytes(l, (int32_t)a[2], a[3]) + 7) & ~7u;
    return n;
}
K(grTexMinAddress) { return 0; }
K(grTexMaxAddress) { return TMU_MEM - 8; }
K(grTexDownloadTable) {
    static int n; if (n++ < 5) LOG("grTexDownloadTable type %u", a[0]);
    if (a[0] == 2 || a[0] == 3) memcpy(palette, MEM + a[1], sizeof palette);
    return 0;
}

static void decode(uint8_t *out, uint32_t src, int n, int fmt) {
    for (int i = 0; i < n; i++) {
        uint8_t *o = out + 4 * i, r = 0, g = 0, b = 0, al = 255;
        if (fmt < 8) {
            uint8_t v = MEM[src + i];
            switch (fmt) {
            case 0: r = (v >> 5) * 255 / 7; g = ((v >> 2) & 7) * 255 / 7; b = (v & 3) * 255 / 3; break;   /* RGB_332 */
            case 2: r = g = b = 255; al = v; break;                                                       /* ALPHA_8 */
            case 3: r = g = b = v; break;                                                                 /* INTENSITY_8 */
            case 4: r = g = b = (v & 15) * 17; al = (v >> 4) * 17; break;                                 /* ALPHA_INTENSITY_44 */
            case 5: { uint32_t p = palette[v]; r = p >> 16; g = p >> 8; b = p; break; }                   /* P_8 */
            default: r = g = b = v;
            }
        } else {
            uint16_t v = rd16(src + 2 * i);
            switch (fmt) {
            case 0xa: r = (v >> 11) * 255 / 31; g = ((v >> 5) & 63) * 255 / 63; b = (v & 31) * 255 / 31; break;               /* RGB_565 */
            case 0xb: al = v & 0x8000 ? 255 : 0; r = ((v >> 10) & 31) * 255 / 31; g = ((v >> 5) & 31) * 255 / 31; b = (v & 31) * 255 / 31; break;
            case 0xc: al = (v >> 12) * 17; r = ((v >> 8) & 15) * 17; g = ((v >> 4) & 15) * 17; b = (v & 15) * 17; break;     /* ARGB_4444 */
            case 0xd: r = g = b = v & 255; al = v >> 8; break;                                                                  /* AI_88 */
            case 0x8: al = v >> 8; r = ((v >> 5) & 7) * 255 / 7; g = ((v >> 2) & 7) * 255 / 7; b = (v & 3) * 255 / 3; break; /* ARGB_8332 */
            case 0xe: { uint32_t p = palette[v & 255]; r = p >> 16; g = p >> 8; b = p; al = v >> 8; break; }                 /* AP_88 */
            default: r = g = b = v >> 8;
            }
        }
        o[0] = r; o[1] = g; o[2] = b; o[3] = al;
    }
}
static GTex *tex_at(int tmu, uint32_t addr, bool create) {
    for (int i = 0; i < ntex; i++) if (texs[i].tmu == tmu && texs[i].addr == addr) return &texs[i];
    if (!create) return NULL;
    if (ntex == MAX_TEX) fatal("too many Glide textures");
    GTex *t = &texs[ntex++];
    memset(t, 0, sizeof *t);
    t->tmu = tmu; t->addr = addr;
    t->id = rb_tex_new();
    return t;
}
/* GrTexInfo: small_lod, large_lod, aspect, format, data */
K(grTexDownloadMipMap) { flush_batch();   /* (tmu, start, evenOdd, info*) */
    gl_setup();
    uint32_t info = a[3];
    int small = (int32_t)rd32(info), large = (int32_t)rd32(info + 4), aspect = (int32_t)rd32(info + 8), fmt = rd32(info + 12);
    uint32_t data = rd32(info + 16);
    GTex *t = tex_at(a[0] & 1, a[1], true);
    { static uint32_t seen; if (!(seen & (1u << (fmt & 31)))) { seen |= 1u << (fmt & 31); LOG("Glide texture format %#x first used (%dx%d)", fmt, lod_w(large, aspect), lod_h(large, aspect)); } }
    t->small_log2 = small; t->large_log2 = large; t->aspect_log2 = aspect; t->fmt = fmt;
    t->w = lod_w(large, aspect); t->h = lod_h(large, aspect);
    rb_tex_alloc(t->id, t->w, t->h, large - small + 1);
    int lv = 0;
    uint8_t *buf = malloc((size_t)t->w * t->h * 4 + 16);
    for (int l = large; l >= small; l--, lv++) {
        int w = lod_w(l, aspect), h = lod_h(l, aspect);
        if (w < 1) w = 1; if (h < 1) h = 1;
        decode(buf, data, w * h, fmt);
        rb_tex_upload(t->id, lv, 0, w, h, buf);
        data += w * h * bpp_of(fmt);
    }
    free(buf);
    rb_tex_levels(t->id, lv - 1);
    dirty = true;
    return 0;
}
K(grTexDownloadMipMapLevelPartial) { flush_batch();   /* (tmu, start, thisLod, largeLod, aspect, fmt, evenOdd, data, start_row, end_row) */
    gl_setup();
    GTex *t = tex_at(a[0] & 1, a[1], true);
    int lod = (int32_t)a[2], large = (int32_t)a[3], aspect = (int32_t)a[4], fmt = a[5];
    if (!t->w || t->large_log2 != large || t->aspect_log2 != aspect || t->fmt != fmt) {
        t->large_log2 = large; t->small_log2 = lod; t->aspect_log2 = aspect; t->fmt = fmt;
        t->w = lod_w(large, aspect); t->h = lod_h(large, aspect);
        /* the whole chain down to the smallest level of this size, so later partial downloads of
           smaller levels land in defined levels (an incomplete texture samples as black) */
        rb_tex_alloc(t->id, t->w, t->h, large + 1);
        t->small_log2 = large;
    }
    int level = large - lod;
    if (lod < t->small_log2) {
        t->small_log2 = lod;
        rb_tex_levels(t->id, level);
    }
    int w = lod_w(lod, aspect), h = lod_h(lod, aspect);
    if (w < 1) w = 1; if (h < 1) h = 1;
    int r0 = a[8], r1 = a[9];
    if (r1 >= h) r1 = h - 1;
    int rows = r1 - r0 + 1;
    if (rows <= 0) return 0;
    uint8_t *buf = malloc((size_t)w * rows * 4);
    decode(buf, a[7], w * rows, fmt);   /* data points at start_row */
    rb_tex_upload(t->id, level, r0, w, rows, buf);
    free(buf);
    dirty = true;
    return 0;
}
K(grTexSource) {   /* (tmu, start, evenOdd, info*) */
    int tmu = a[0] & 1;
    GTex *t = tex_at(tmu, a[1], false);
    if (!t) { static int n; if (n++ < 20) LOG("grTexSource: nothing downloaded at tmu %d address %#x", tmu, a[1]); }
    if (bound[tmu] != t) { bound[tmu] = t; dirty = true; }
    return 0;
}
/* the community patch's nfs5.ini Filtering=1: bilinear instead of point sampling (menus, text, HUD) */
static int force_bilinear = -1;
static bool bilinear_fix(void) {
    if (force_bilinear < 0) {
        force_bilinear = 1;
        char p[2048]; host_path("nfs5.ini", p, sizeof p);
        FILE *f = fopen(p, "r");
        if (f) { char l[256]; while (fgets(l, sizeof l, f)) if (!strncasecmp(l, "Filtering=", 10)) force_bilinear = atoi(l + 10) != 0; fclose(f); }
        const char *e = getenv("NFS_FILTERING"); if (e) force_bilinear = atoi(e) != 0;
    }
    return force_bilinear;
}
K(grTexFilterMode) { int t = a[0] & 1; bool b = bilinear_fix(); SET(filt_min[t], (int)(a[1] != 0 || b)); SET(filt_mag[t], (int)(a[2] != 0 || b)); return 0; }
K(grTexClampMode) { int t = a[0] & 1; SET(clamp_s[t], (int)a[1]); SET(clamp_t[t], (int)a[2]); return 0; }
K(grTexMipMapMode) { int t = a[0] & 1; SET(mip_mode[t], a[1]); return 0; }
K(grTexLodBiasValue) { return 0; }

/* ---------------- linear frame buffer ---------------- */
/* reads/writes go through a game-resolution RGB565/ARGB buffer in guest memory */
static uint32_t lfb_mem, lfb_w, lfb_h;
static int lfb_write_mode;
static bool lfb_locked_write;
#define LFB_MARK 0xf81f   /* RGB565 magenta 0xf8,0x00,0xf8: marks untouched pixels of a write lock */
static uint16_t to565(const uint8_t *p) { return (uint16_t)(((p[0] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[2] >> 3)); }
static void read_fb_to(uint32_t dst, int stride16, int x, int y, int w, int h) {
    /* read the scaled target and sample down to game pixels */
    int fw, fh, gw, gh; rb_target(&fw, &fh, &gw, &gh);
    uint8_t *px = malloc((size_t)fw * fh * 4);
    rb_read_target(px, &fw, &fh);
    for (int r = 0; r < h; r++)
        for (int col = 0; col < w; col++) {
            int gx = x + col, gy = y + r;
            int sx = (int)((gx + 0.5) * fw / win_w), sy = (int)((gy + 0.5) * fh / win_h);
            if (!origin_lower) sy = fh - 1 - sy;
            if (sx >= fw) sx = fw - 1; if (sy < 0) sy = 0; if (sy >= fh) sy = fh - 1;
            wr16(dst + (r * stride16 + col) * 2, to565(px + ((size_t)sy * fw + sx) * 4));
        }
    free(px);
}
/* draw a game-pixel image (RGBA8) at (x, y) straight into the target, bypassing the combiners */
static bool blit_rgba_keyed;   /* skip pixels with alpha 0 */
static void blit_rgba(const uint8_t *img, int x, int y, int w, int h) {
    gl_setup();
    rb_blit(img, x, y, w, h, blit_rgba_keyed, origin_lower, win_w, win_h);
    dirty = true;
}
static void lfb_pixels_to_rgba(uint8_t *out, uint32_t src, int stride_bytes, int w, int h, int mode) {
    for (int r = 0; r < h; r++)
        for (int col = 0; col < w; col++) {
            uint8_t *o = out + ((size_t)r * w + col) * 4;
            uint32_t p = src + r * stride_bytes;
            switch (mode) {
            case 0: { uint16_t v = rd16(p + col * 2); o[0] = (v >> 11) * 255 / 31; o[1] = ((v >> 5) & 63) * 255 / 63; o[2] = (v & 31) * 255 / 31; o[3] = 255; break; }   /* 565 */
            case 1: case 2: { uint16_t v = rd16(p + col * 2); o[0] = ((v >> 10) & 31) * 255 / 31; o[1] = ((v >> 5) & 31) * 255 / 31; o[2] = (v & 31) * 255 / 31; o[3] = 255; break; }
            case 4: { o[0] = MEM[p + col * 4 + 2]; o[1] = MEM[p + col * 4 + 1]; o[2] = MEM[p + col * 4]; o[3] = 255; break; }   /* 888 in 32 bits */
            case 5: { o[0] = MEM[p + col * 4 + 2]; o[1] = MEM[p + col * 4 + 1]; o[2] = MEM[p + col * 4]; o[3] = MEM[p + col * 4 + 3]; break; }
            default: { uint16_t v = rd16(p + col * 2); o[0] = (v >> 11) * 255 / 31; o[1] = ((v >> 5) & 63) * 255 / 63; o[2] = (v & 31) * 255 / 31; o[3] = 255; }
            }
        }
}
/* writes to the front buffer (movies) are shown at once, at most every 8 ms */
static void present_front_write(uint32_t buffer) {
    static uint64_t last;
    if (buffer != 0) return;   /* GR_BUFFER_FRONTBUFFER */
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now - last < 8000000) return;
    last = now;
    rb_present();
    dirty = true;
}
/* GrLfbInfo: size, lfbPtr, strideInBytes, writeMode, origin */
K(grLfbLock) { flush_batch();   /* (type, buffer, writeMode, origin, pixelPipeline, info*) */
    gl_setup();
    if (!lfb_mem || lfb_w != (uint32_t)win_w || lfb_h != (uint32_t)win_h) {
        if (lfb_mem) gheap_free(lfb_mem);
        lfb_w = win_w; lfb_h = win_h;
        lfb_mem = gheap_alloc(lfb_w * lfb_h * 4, true);
    }
    lfb_write_mode = a[2] == 0xff ? 0 : a[2];
    int bpp = lfb_write_mode >= 4 && lfb_write_mode <= 5 ? 4 : 2;
    lfb_locked_write = (a[0] & 1) != 0;
    if (!lfb_locked_write) {
        read_fb_to(lfb_mem, lfb_w, 0, 0, win_w, win_h);   /* read lock: the real frame */
    } else if (bpp == 2) {
        /* write lock: pixels the game leaves untouched keep a marker and are skipped at unlock,
           so the frame does not have to be read back (that was slow at window resolution) */
        for (uint32_t i = 0; i < lfb_w * lfb_h; i++) wr16(lfb_mem + 2 * i, LFB_MARK);
    } else {
        memset(MEM + lfb_mem, 0, lfb_w * lfb_h * 4);
    }
    uint32_t info = a[5];
    wr32(info + 4, lfb_mem);
    wr32(info + 8, lfb_w * bpp);
    wr32(info + 12, lfb_write_mode);
    wr32(info + 16, a[3]);
    return 1;
}
K(grLfbUnlock) { flush_batch();   /* (type, buffer): a write lock puts the buffer on screen */
    if ((a[0] & 1) && lfb_mem) {
        int bpp = lfb_write_mode >= 4 && lfb_write_mode <= 5 ? 4 : 2;
        uint8_t *img = malloc((size_t)lfb_w * lfb_h * 4);
        lfb_pixels_to_rgba(img, lfb_mem, lfb_w * bpp, lfb_w, lfb_h, lfb_write_mode);
        uint32_t marked = 0;
        if (bpp == 2)
            for (uint32_t i = 0; i < lfb_w * lfb_h; i++)
                if (rd16(lfb_mem + 2 * i) == LFB_MARK) { img[4 * i + 3] = 0; marked++; }
        if (marked == lfb_w * lfb_h) { free(img); return 1; }   /* nothing written */
        blit_rgba_keyed = marked > 0;   /* a full frame (movie) keeps smooth scaling */
        blit_rgba(img, 0, 0, lfb_w, lfb_h);
        blit_rgba_keyed = false;
        free(img);
        present_front_write(a[1]);
    }
    return 1;
}
K(grLfbWriteRegion) { flush_batch();   /* (dst_buffer, x, y, src_format, w, h, pixelPipeline, stride, data) */
    int w = a[4], h = a[5];
    if (w <= 0 || h <= 0) return 1;
    uint8_t *img = malloc((size_t)w * h * 4);
    lfb_pixels_to_rgba(img, a[8], a[7], w, h, a[3]);
    blit_rgba(img, a[1], a[2], w, h);
    free(img);
    present_front_write(a[0]);
    return 1;
}
K(grLfbReadRegion) { flush_batch();   /* (src_buffer, x, y, w, h, stride, dst): 565 */
    gl_setup();
    read_fb_to(a[6], a[5] / 2, a[1], a[2], a[3], a[4]);
    return 1;
}

#define S(n, k) {"glide3x", "_" #n "@" #k, n, k / 4, false}
static const Import T[] = {
    S(grAADrawTriangle, 24), S(grAlphaBlendFunction, 16), S(grAlphaCombine, 20), S(grAlphaTestFunction, 4),
    S(grAlphaTestReferenceValue, 4), S(grBufferClear, 12), S(grBufferSwap, 4), S(grChromakeyMode, 4), S(grChromakeyValue, 4),
    S(grClipWindow, 16), S(grColorCombine, 20), S(grColorMask, 8), S(grCoordinateSpace, 4), S(grCullMode, 4),
    S(grDepthBiasLevel, 4), S(grDepthBufferFunction, 4), S(grDepthBufferMode, 4), S(grDepthMask, 4), S(grDisable, 4),
    S(grDitherMode, 4), S(grDrawLine, 8), S(grDrawPoint, 4), S(grDrawTriangle, 12), S(grEnable, 4), S(grErrorSetCallback, 4),
    S(grFinish, 0), S(grFogColorValue, 4), S(grFogMode, 4), S(grFogTable, 4), S(grGet, 12), S(grGetString, 4),
    S(grGlideInit, 0), S(grGlideShutdown, 0), S(grLfbLock, 24), S(grLfbReadRegion, 28), S(grLfbUnlock, 8),
    S(grLfbWriteRegion, 36), S(grQueryResolutions, 8), S(grRenderBuffer, 4), S(grSstSelect, 4), S(grSstWinClose, 4),
    S(grSstWinOpen, 28), S(grTexCalcMemRequired, 16), S(grTexClampMode, 12), S(grTexCombine, 28), S(grTexDownloadMipMap, 16),
    S(grTexDownloadMipMapLevelPartial, 40), S(grTexDownloadTable, 8), S(grTexFilterMode, 12), S(grTexLodBiasValue, 8),
    S(grTexMaxAddress, 4), S(grTexMinAddress, 4), S(grTexMipMapMode, 12), S(grTexSource, 16), S(grVertexLayout, 12),
    S(guGammaCorrectionRGB, 12),
};
RbBackend RB;
bool renderer_metal(void) {
#if TARGET_OS_IPHONE
    return true;
#endif
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("NFS_RENDERER"), *d = getenv("NFS_DRIVER");
        m = e && !strcasecmp(e, "metal") && !(d && !strcasecmp(d, "opengl"));
    }
    return m;
}
void glide_init(void) {
    RB = renderer_metal() ? RB_METAL : RB_GL;
    LOG("renderer: %s", RB.name);
    register_imports(T, sizeof T / sizeof T[0]);
}
