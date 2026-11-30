#include <TargetConditionals.h>
#include "touch_ios.h"
/* Metal backend of the Glide layer (see rbackend.h, docs/METAL.md). Same image as the OpenGL
   backend: one fragment program per Glide state (function constants), an offscreen target at the
   window's pixel size, presented letterboxed into a CAMetalLayer. Called from the thread that holds
   the Glide lock; the window and its layer belong to the main thread. */
#define RB_IMPL
#include "rbackend.h"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdatomic.h>

#define LOG(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
__attribute__((noreturn)) void fatal(const char *fmt, ...);
SDL_Window *main_sdl_window(void);
void main_window_size(int *w, int *h);      /* the game's display mode */
/* shared with gl.c */
void hud_update(float frame_ms);
const uint8_t *hud_panel(int ww, int wh, int gw, int gh, int fw, int fh, const char *pipeline, int *x, int *y, int *w, int *h);
bool present_lock60_now(void);
int present_vsync(void);
void present_count_fps(void);
bool shot_due(void);
void shot_write(const uint8_t *px, int w, int h, int bpp);

/* ---------------- shaders ---------------- */
static NSString *const MSL = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct VOut { float4 position [[position]]; float point_size [[point_size]]; float4 col; float3 t0; float3 t1; float oow; float z; float fog; };\n"
"vertex VOut vs_glide(uint vid [[vertex_id]], const device float *v [[buffer(0)]], constant float2 &res [[buffer(1)]]) {\n"
"  const device float *p = v + vid * 15; VOut o;\n"
"  o.position = float4(p[0] / res.x * 2.0 - 1.0, 1.0 - p[1] / res.y * 2.0, 0.0, 1.0);\n"
"  o.point_size = 1.0; o.col = float4(p[4], p[5], p[6], p[7]) / 255.0;\n"
"  o.t0 = float3(p[8], p[9], p[10]); o.t1 = float3(p[11], p[12], p[13]); o.oow = p[3]; o.z = p[2]; o.fog = p[14];\n"
"  return o;\n"
"}\n"
"constant int CC_F [[function_constant(0)]]; constant int CC_FAC [[function_constant(1)]]; constant int CC_L [[function_constant(2)]];\n"
"constant int CC_O [[function_constant(3)]]; constant int CC_INV [[function_constant(4)]];\n"
"constant int AC_F [[function_constant(5)]]; constant int AC_FAC [[function_constant(6)]]; constant int AC_L [[function_constant(7)]];\n"
"constant int AC_O [[function_constant(8)]]; constant int AC_INV [[function_constant(9)]];\n"
"constant int T0_RF [[function_constant(10)]]; constant int T0_RFAC [[function_constant(11)]]; constant int T0_AF [[function_constant(12)]];\n"
"constant int T0_AFAC [[function_constant(13)]]; constant int T0_RINV [[function_constant(14)]]; constant int T0_AINV [[function_constant(15)]];\n"
"constant int T1_RF [[function_constant(16)]]; constant int T1_RFAC [[function_constant(17)]]; constant int T1_AF [[function_constant(18)]];\n"
"constant int T1_AFAC [[function_constant(19)]]; constant int T1_RINV [[function_constant(20)]]; constant int T1_AINV [[function_constant(21)]];\n"
"constant int USE0 [[function_constant(22)]]; constant int USE1 [[function_constant(23)]]; constant int Q_FROM [[function_constant(24)]];\n"
"constant int FOG_MODE [[function_constant(25)]]; constant int ALPHA_FUNC [[function_constant(26)]]; constant int CHROMA_ON [[function_constant(27)]];\n"
"constant int DEPTH_MODE [[function_constant(28)]];\n"
"struct FU { float4 fog_color; float4 chroma; float2 scale0; float2 scale1; float alpha_ref; float bias; float pad0; float pad1; };\n"
"static float3 comb_rgb(int func, float3 fac, float3 l, float la, float3 o) {\n"
"  if (func == 0) return float3(0.0); if (func == 1) return l; if (func == 2) return float3(la);\n"
"  if (func == 3) return fac * o; if (func == 4) return fac * o + l; if (func == 5) return fac * o + float3(la);\n"
"  if (func == 6) return fac * (o - l); if (func == 7) return fac * (o - l) + l; if (func == 8) return fac * (o - l) + float3(la);\n"
"  if (func == 9) return fac * (-l) + l;\n"
"  return fac * (-l) + float3(la);\n"
"}\n"
"static float comb_a(int func, float fac, float l, float o) {\n"
"  if (func == 0) return 0.0; if (func == 1 || func == 2) return l; if (func == 3) return fac * o;\n"
"  if (func == 4 || func == 5) return fac * o + l; if (func == 6) return fac * (o - l); if (func == 7 || func == 8) return fac * (o - l) + l;\n"
"  return fac * (-l) + l;\n"
"}\n"
"static float3 cfac(int f, float3 l, float la, float oa, float4 t) {\n"
"  if (f == 0) return float3(0.0); if (f == 1) return l; if (f == 2) return float3(oa); if (f == 3) return float3(la);\n"
"  if (f == 4) return float3(t.a); if (f == 5) return t.rgb; if (f == 8) return float3(1.0); if (f == 9) return 1.0 - l;\n"
"  if (f == 10) return float3(1.0 - oa); if (f == 11) return float3(1.0 - la); if (f == 12) return float3(1.0 - t.a);\n"
"  return float3(1.0);\n"
"}\n"
"static float afac(int f, float l, float oa, float4 t) {\n"
"  if (f == 0) return 0.0; if (f == 1 || f == 3) return l; if (f == 2) return oa; if (f == 4) return t.a;\n"
"  if (f == 8) return 1.0; if (f == 9 || f == 11) return 1.0 - l; if (f == 10) return 1.0 - oa; if (f == 12) return 1.0 - t.a;\n"
"  return 1.0;\n"
"}\n"
"static float3 tfac(int f, float4 l, float4 o) {\n"
"  if (f == 0 || f == 4 || f == 5) return float3(0.0); if (f == 1) return l.rgb; if (f == 2) return float3(o.a);\n"
"  if (f == 3) return float3(l.a); if (f == 9) return 1.0 - l.rgb; if (f == 10) return float3(1.0 - o.a);\n"
"  if (f == 11) return float3(1.0 - l.a); return float3(1.0);\n"
"}\n"
"static float tafac(int f, float4 l, float4 o) {\n"
"  if (f == 0 || f == 4 || f == 5) return 0.0; if (f == 1 || f == 3) return l.a; if (f == 2) return o.a;\n"
"  if (f == 9 || f == 11) return 1.0 - l.a; if (f == 10) return 1.0 - o.a; return 1.0;\n"
"}\n"
"static float4 tmu(int rf, int rfac, int af, int afac_, int rinv, int ainv, float4 l, float4 o) {\n"
"  float3 rgb = comb_rgb(rf, tfac(rfac, l, o), l.rgb, l.a, o.rgb);\n"
"  float al = comb_a(af, tafac(afac_, l, o), l.a, o.a);\n"
"  if (rinv != 0) rgb = 1.0 - rgb; if (ainv != 0) al = 1.0 - al;\n"
"  return clamp(float4(rgb, al), 0.0, 1.0);\n"
"}\n"
"struct Shaded { float4 color; bool keep; float w; };\n"
"static Shaded shade(VOut in, constant FU &u, texture2d<float> tex0, sampler s0, texture2d<float> tex1, sampler s1, texture2d<float> fogt, sampler fs) {\n"
"  Shaded r; r.keep = true;\n"
"  float4 t1 = float4(0.0), t0 = float4(0.0);\n"
"  if (USE1 != 0) { float q = Q_FROM != 0 ? in.t1.z : in.oow; t1 = tex1.sample(s1, in.t1.xy / q / u.scale1); }\n"
"  if (USE0 != 0) { float q = Q_FROM != 0 ? in.t0.z : in.oow; t0 = tex0.sample(s0, in.t0.xy / q / u.scale0); }\n"
"  float4 up = USE1 != 0 ? tmu(T1_RF, T1_RFAC, T1_AF, T1_AFAC, T1_RINV, T1_AINV, t1, float4(0.0)) : float4(0.0);\n"
"  float4 tex = USE0 != 0 ? tmu(T0_RF, T0_RFAC, T0_AF, T0_AFAC, T0_RINV, T0_AINV, t0, up) : up;\n"
"  if (CHROMA_ON != 0 && all(abs(tex.rgb - u.chroma.rgb) < float3(0.5 / 255.0))) { r.keep = false; return r; }\n"
"  float4 iter = in.col;\n"
"  float4 cl = CC_L == 0 ? iter : float4(0.0);\n"
"  float4 co = CC_O == 0 ? iter : CC_O == 1 ? tex : float4(0.0);\n"
"  float al = AC_L == 0 ? iter.a : 0.0;\n"
"  float ao = AC_O == 0 ? iter.a : AC_O == 1 ? tex.a : 0.0;\n"
"  float3 rgb = comb_rgb(CC_F, cfac(CC_FAC, cl.rgb, al, ao, tex), cl.rgb, al, co.rgb);\n"
"  float alpha = comb_a(AC_F, afac(AC_FAC, al, ao, tex), al, ao);\n"
"  if (CC_INV != 0) rgb = 1.0 - rgb; if (AC_INV != 0) alpha = 1.0 - alpha;\n"
"  rgb = clamp(rgb, 0.0, 1.0); alpha = clamp(alpha, 0.0, 1.0);\n"
"  float w = 1.0 / max(in.oow, 1e-8);\n"
"  if (FOG_MODE != 0) {\n"
"    float lw = log2(max(w, 1.0));\n"
"    float f = fogt.sample(fs, float2(clamp((lw * 4.0 + 0.5) / 64.0, 0.0, 1.0), 0.5)).r;\n"
"    if (FOG_MODE == 1) f = in.fog;\n"
"    rgb = mix(rgb, u.fog_color.rgb, f);\n"
"  }\n"
"  if (ALPHA_FUNC != 7) {\n"
"    float rf = u.alpha_ref; bool pass = true;\n"
"    if (ALPHA_FUNC == 0) pass = false; else if (ALPHA_FUNC == 1) pass = alpha < rf; else if (ALPHA_FUNC == 2) pass = abs(alpha - rf) < 0.5/255.0;\n"
"    else if (ALPHA_FUNC == 3) pass = alpha <= rf + 0.5/255.0; else if (ALPHA_FUNC == 4) pass = alpha > rf; else if (ALPHA_FUNC == 5) pass = abs(alpha - rf) >= 0.5/255.0;\n"
"    else if (ALPHA_FUNC == 6) pass = alpha >= rf - 0.5/255.0;\n"
"    if (!pass) { r.keep = false; return r; }\n"
"  }\n"
"  r.color = float4(rgb, alpha); r.w = w;\n"
"  return r;\n"
"}\n"
"fragment float4 fs_glide(VOut in [[stage_in]], constant FU &u [[buffer(0)]],\n"
"    texture2d<float> tex0 [[texture(0)]], sampler s0 [[sampler(0)]], texture2d<float> tex1 [[texture(1)]], sampler s1 [[sampler(1)]],\n"
"    texture2d<float> fogt [[texture(2)]], sampler fs [[sampler(2)]]) {\n"
"  Shaded r = shade(in, u, tex0, s0, tex1, s1, fogt, fs);\n"
"  if (!r.keep) discard_fragment();\n"
"  return r.color;\n"
"}\n"
"struct DOut { float4 color [[color(0)]]; float depth [[depth(any)]]; };\n"
"fragment DOut fs_glide_depth(VOut in [[stage_in]], constant FU &u [[buffer(0)]],\n"
"    texture2d<float> tex0 [[texture(0)]], sampler s0 [[sampler(0)]], texture2d<float> tex1 [[texture(1)]], sampler s1 [[sampler(1)]],\n"
"    texture2d<float> fogt [[texture(2)]], sampler fs [[sampler(2)]]) {\n"
"  Shaded r = shade(in, u, tex0, s0, tex1, s1, fogt, fs);\n"
"  if (!r.keep) discard_fragment();\n"
"  DOut o; o.color = r.color;\n"
"  float d = DEPTH_MODE == 2 || DEPTH_MODE == 4 ? clamp(log2(max(r.w, 1.0)) / 20.0, 0.0, 1.0) : clamp(in.z / 65535.0, 0.0, 1.0);\n"
"  o.depth = clamp(d + u.bias, 0.0, 1.0);\n"
"  return o;\n"
"}\n"
/* clears, blits and the present: plain quads */
"struct QOut { float4 position [[position]]; float2 uv; };\n"
"struct QV { float2 pos; float2 uv; };\n"
"vertex QOut vs_quad(uint vid [[vertex_id]], constant QV *v [[buffer(0)]], constant float2 &res [[buffer(1)]]) {\n"
"  QOut o; o.position = float4(v[vid].pos.x / res.x * 2.0 - 1.0, 1.0 - v[vid].pos.y / res.y * 2.0, 0.0, 1.0); o.uv = v[vid].uv; return o;\n"
"}\n"
"struct CU { float4 color; float depth; };\n"
"struct COut { float4 color [[color(0)]]; float depth [[depth(any)]]; };\n"
"fragment COut fs_clear(QOut in [[stage_in]], constant CU &u [[buffer(0)]]) { COut o; o.color = u.color; o.depth = u.depth; return o; }\n"
"fragment float4 fs_tex(QOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, in.uv); }\n"
"fragment float4 fs_tex_keyed(QOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
"  float4 c = t.sample(s, in.uv); if (c.a <= 0.5) discard_fragment(); return c;\n"
"}\n";

typedef struct FU { float fog_color[4], chroma[4], scale0[2], scale1[2], alpha_ref, bias, pad0, pad1; } FU;
typedef struct QV { float pos[2], uv[2]; } QV;
typedef struct CU { float color[4], depth, pad[3]; } CU;

/* ---------------- device, target, frames ---------------- */
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static CAMetalLayer *layer;
static id<MTLLibrary> lib;
static id<MTLFunction> f_vs, f_vs_quad, f_clear, f_tex, f_tex_keyed;
static id<MTLTexture> tgt_color, tgt_depth, fog_tex;
static int tgt_w, tgt_h, game_w, game_h;
static id<MTLCommandBuffer> cb;
static id<MTLRenderCommandEncoder> enc;
static uint64_t serial;                       /* of cb */
static _Atomic uint64_t completed;            /* last finished command buffer */
static dispatch_semaphore_t frames_sem;
enum { FRAMES = 3, RING = 16 << 20 };
static id<MTLBuffer> ring[FRAMES];
static int frame_ix; static size_t ring_off;
static bool ready;
static RbState st; static bool st_valid, st_bound;

static void main_make_layer(void *p) {
    SDL_MetalView v = SDL_Metal_CreateView(main_sdl_window());
    if (!v) fatal("SDL_Metal_CreateView: %s", SDL_GetError());
    layer = (__bridge CAMetalLayer *)SDL_Metal_GetLayer(v);
    layer.device = dev;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = getenv("NFS_SHOT_WINDOW") == NULL;   /* debug window captures read the drawable */
    layer.maximumDrawableCount = 3;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    layer.colorspace = cs;
    CGColorSpaceRelease(cs);
}
typedef struct { int w, h; } DSize;
static void main_set_drawable(void *p) { DSize *s = p; layer.drawableSize = CGSizeMake(s->w, s->h); free(s); }

static id<MTLFunction> fn(NSString *name) {
    id<MTLFunction> f = [lib newFunctionWithName:name];
    if (!f) fatal("Metal function %s missing", name.UTF8String);
    return f;
}
static void new_cb(void) {
    cb = [queue commandBuffer];
    serial++;
    uint64_t s = serial;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
        uint64_t c = atomic_load(&completed);
        while (c < s && !atomic_compare_exchange_weak(&completed, &c, s)) {}
    }];
}
static void end_pass(void) { if (enc) { [enc endEncoding]; enc = nil; } st_bound = false; }

/* target size: the game's display mode scaled up to the window's pixels (as gl.c ensure_fbo) */
static void target_size(int *tw, int *th, int *gw, int *gh) {
    int w, h; main_window_size(&w, &h);
    int ww = 0, wh = 0;
    SDL_GetWindowSizeInPixels(main_sdl_window(), &ww, &wh);
    double k = fmin((double)ww / w, (double)wh / h);
    static double scale = -1;
    if (scale < 0) { const char *e = getenv("NFS_RENDER_SCALE"); scale = e && atof(e) > 0 ? atof(e) : 0; }
    if (scale > 0) k = scale;
    if (k < 1) k = 1;
    int x = (int)lround(w * k), y = (int)lround(h * k);
    if (x > 8192 || y > 8192) { double f = fmin(8192.0 / x, 8192.0 / y); x = (int)(x * f); y = (int)(y * f); }
    *tw = x; *th = y; *gw = w; *gh = h;
}
static void ensure_target(void) {
    int tw, th, gw, gh; target_size(&tw, &th, &gw, &gh);
    if (tgt_color && tw == tgt_w && th == tgt_h && gw == game_w && gh == game_h) return;
    end_pass();
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:tw height:th mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModePrivate;
    tgt_color = [dev newTextureWithDescriptor:d];
    d.pixelFormat = MTLPixelFormatDepth32Float;
    d.usage = MTLTextureUsageRenderTarget;
    tgt_depth = [dev newTextureWithDescriptor:d];
    tgt_w = tw; tgt_h = th; game_w = gw; game_h = gh;
    LOG("render target %dx%d for game resolution %dx%d (Metal)", tw, th, gw, gh);
}
static void begin_pass(void) {
    if (enc) return;
    ensure_target();
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = tgt_color;
    p.colorAttachments[0].loadAction = MTLLoadActionLoad;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    p.depthAttachment.texture = tgt_depth;
    p.depthAttachment.loadAction = MTLLoadActionLoad;
    p.depthAttachment.storeAction = MTLStoreActionStore;
    enc = [cb renderCommandEncoderWithDescriptor:p];
    st_bound = false;
}
static void setup(void) {
    if (ready) return;
    ready = true;
    dev = MTLCreateSystemDefaultDevice();
    if (!dev) fatal("no Metal device");
    queue = [dev newCommandQueue];
    if (!SDL_RunOnMainThread(main_make_layer, NULL, true)) fatal("SDL_RunOnMainThread");
    NSError *err = nil;
    MTLCompileOptions *o = [MTLCompileOptions new];
    o.mathMode = MTLMathModeSafe;   /* no fast-math reassociation: same results as the GL program */
    lib = [dev newLibraryWithSource:MSL options:o error:&err];
    if (!lib) fatal("Metal shaders: %s", err.localizedDescription.UTF8String);
    f_vs = fn(@"vs_glide"); f_vs_quad = fn(@"vs_quad"); f_clear = fn(@"fs_clear"); f_tex = fn(@"fs_tex"); f_tex_keyed = fn(@"fs_tex_keyed");
    for (int i = 0; i < FRAMES; i++) ring[i] = [dev newBufferWithLength:RING options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
    frames_sem = dispatch_semaphore_create(FRAMES);
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:64 height:1 mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    fog_tex = [dev newTextureWithDescriptor:d];
    static const uint8_t zero[64];
    [fog_tex replaceRegion:MTLRegionMake2D(0, 0, 64, 1) mipmapLevel:0 withBytes:zero bytesPerRow:64];
    dispatch_semaphore_wait(frames_sem, DISPATCH_TIME_FOREVER);
    new_cb();
    ensure_target();
    LOG("Glide: Metal ready (%s)", dev.name.UTF8String);
}

/* ---------------- pipelines and states ---------------- */
typedef struct Pipe { int key[RB_NKEY]; uint32_t blend[4]; int mask; id<MTLRenderPipelineState> ps; } Pipe;
#define MAX_PIPE 2048
static Pipe *pipes; static int npipe;
static MTLBlendFactor blend_factor(uint32_t f, bool src) {
    switch (f) {
    case 0: return MTLBlendFactorZero; case 1: return MTLBlendFactorSourceAlpha;
    case 2: return src ? MTLBlendFactorDestinationColor : MTLBlendFactorSourceColor;
    case 3: return MTLBlendFactorDestinationAlpha; case 4: return MTLBlendFactorOne; case 5: return MTLBlendFactorOneMinusSourceAlpha;
    case 6: return src ? MTLBlendFactorOneMinusDestinationColor : MTLBlendFactorOneMinusSourceColor;
    case 7: return MTLBlendFactorOneMinusDestinationAlpha; case 0xf: return MTLBlendFactorSourceAlphaSaturated;
    default: return MTLBlendFactorOne;
    }
}
static MTLColorWriteMask write_mask(int mask) {
    return (mask & 1 ? MTLColorWriteMaskRed | MTLColorWriteMaskGreen | MTLColorWriteMaskBlue : 0) | (mask & 2 ? MTLColorWriteMaskAlpha : 0);
}
static id<MTLRenderPipelineState> make_pipe(id<MTLFunction> vs, id<MTLFunction> fs, const uint32_t *blend, int mask, bool premul) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = vs; d.fragmentFunction = fs;
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    d.colorAttachments[0].writeMask = write_mask(mask);
    if (blend && !(blend[0] == 4 && blend[1] == 0 && blend[2] == 4 && blend[3] == 0)) {
        d.colorAttachments[0].blendingEnabled = YES;
        d.colorAttachments[0].sourceRGBBlendFactor = blend_factor(blend[0], true);
        d.colorAttachments[0].destinationRGBBlendFactor = blend_factor(blend[1], false);
        d.colorAttachments[0].sourceAlphaBlendFactor = blend_factor(blend[2], true);
        d.colorAttachments[0].destinationAlphaBlendFactor = blend_factor(blend[3], false);
    }
    d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    (void)premul;
    NSError *err = nil;
    id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:d error:&err];
    if (!ps) fatal("Metal pipeline: %s", err.localizedDescription.UTF8String);
    return ps;
}
static id<MTLRenderPipelineState> pipe_for(const RbState *s) {
    int mask = (s->mask_rgb ? 1 : 0) | (s->mask_a ? 2 : 0);
    for (int i = 0; i < npipe; i++)
        if (pipes[i].mask == mask && !memcmp(pipes[i].key, s->key, sizeof s->key) && !memcmp(pipes[i].blend, s->blend, sizeof s->blend)) return pipes[i].ps;
    if (!pipes) pipes = calloc(MAX_PIPE, sizeof *pipes);
    if (npipe == MAX_PIPE) fatal("too many Metal pipelines");
    MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
    for (int i = 0; i < RB_NKEY; i++) { int v = s->key[i]; [cv setConstantValue:&v type:MTLDataTypeInt atIndex:i]; }
    NSError *err = nil;
    id<MTLFunction> fs = [lib newFunctionWithName:s->key[28] ? @"fs_glide_depth" : @"fs_glide" constantValues:cv error:&err];
    if (!fs) fatal("Metal fragment variant: %s", err.localizedDescription.UTF8String);
    Pipe *p = &pipes[npipe++];
    memcpy(p->key, s->key, sizeof p->key); memcpy(p->blend, s->blend, sizeof p->blend); p->mask = mask;
    p->ps = make_pipe(f_vs, fs, s->blend, mask, false);
    if (npipe % 16 == 0) LOG("Glide: %d Metal pipelines", npipe);
    return p->ps;
}
static id<MTLDepthStencilState> depth_states[2][8][2];
static id<MTLDepthStencilState> depth_state(bool test, int func, bool write) {
    id<MTLDepthStencilState> __strong *slot = &depth_states[test][func & 7][write];
    if (!*slot) {
        MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
        d.depthCompareFunction = test ? (MTLCompareFunction)(func & 7) : MTLCompareFunctionAlways;   /* Glide GR_CMP_* = MTLCompareFunction order */
        d.depthWriteEnabled = test && write;
        *slot = [dev newDepthStencilStateWithDescriptor:d];
    }
    return *slot;
}
static id<MTLSamplerState> samplers[2][2][2][3][3][16];
static id<MTLSamplerState> sampler_for(bool min_l, bool mag_l, bool mip, int ws, int wt, int max_level) {
    if (max_level < 0) max_level = 0; if (max_level > 15) max_level = 15;
    id<MTLSamplerState> __strong *slot = &samplers[min_l][mag_l][mip][ws % 3][wt % 3][max_level];
    if (!*slot) {
        static const MTLSamplerAddressMode am[3] = {MTLSamplerAddressModeRepeat, MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeMirrorRepeat};
        MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
        d.minFilter = min_l ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        d.magFilter = mag_l ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        d.mipFilter = mip ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterNotMipmapped;
        d.sAddressMode = am[ws % 3]; d.tAddressMode = am[wt % 3];
        d.lodMinClamp = 0; d.lodMaxClamp = max_level;
        *slot = [dev newSamplerStateWithDescriptor:d];
    }
    return *slot;
}
static id<MTLSamplerState> sampler_linear_clamp(void) { return sampler_for(true, true, false, 1, 1, 0); }
static id<MTLSamplerState> sampler_nearest_clamp(void) { return sampler_for(false, false, false, 1, 1, 0); }

/* ---------------- textures ---------------- */
typedef struct MTex { __strong id<MTLTexture> t; int max_level; uint64_t used; } MTex;
#define MAX_MTEX 8192
static MTex *mtex; static int nmtex;
static void tex_used(MTex *x) { x->used = serial; }
static bool tex_busy(const MTex *x) { return x->used > atomic_load(&completed); }

/* GPU-ordered upload (the texture is used by work not finished yet): a blit in the command stream */
static void upload_ordered(id<MTLTexture> t, int level, int x, int y, int w, int h, const uint8_t *px, int bpp) {
    end_pass();
    id<MTLBuffer> b = [dev newBufferWithBytes:px length:(size_t)w * h * bpp options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:(NSUInteger)w * bpp sourceBytesPerImage:(NSUInteger)w * h * bpp
            sourceSize:MTLSizeMake(w, h, 1) toTexture:t destinationSlice:0 destinationLevel:level destinationOrigin:MTLOriginMake(x, y, 0)];
    [be endEncoding];
}

static int mt_tex_new(void) {
    setup();
    if (!mtex) mtex = calloc(MAX_MTEX, sizeof *mtex);
    if (nmtex + 1 >= MAX_MTEX) fatal("too many Metal textures");
    return ++nmtex;   /* id 0 = none */
}
static void mt_tex_alloc(int id, int w, int h, int levels) {
    MTex *x = &mtex[id];
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:h mipmapped:levels > 1];
    if (levels > 1) {
        int full = 1 + (int)floor(log2(fmax(w, h)));
        d.mipmapLevelCount = levels < full ? levels : full;
    }
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead;
    x->t = [dev newTextureWithDescriptor:d];   /* a new object: work still using the old one keeps it */
    x->max_level = 0;
    x->used = 0;
}
static void mt_tex_upload(int id, int level, int y, int w, int h, const uint8_t *rgba) {
    MTex *x = &mtex[id];
    if (!x->t || level >= (int)x->t.mipmapLevelCount) return;
    if (tex_busy(x)) upload_ordered(x->t, level, 0, y, w, h, rgba, 4);
    else [x->t replaceRegion:MTLRegionMake2D(0, y, w, h) mipmapLevel:level withBytes:rgba bytesPerRow:(NSUInteger)w * 4];
}
static void mt_tex_levels(int id, int max_level) { mtex[id].max_level = max_level; st_bound = false; }
static bool mt_tex_read(int id, int w, int h, uint8_t *rgba) {
    MTex *x = &mtex[id];
    if (!x->t) return false;
    if (tex_busy(x)) { end_pass(); [cb commit]; [cb waitUntilCompleted]; new_cb(); }
    [x->t getBytes:rgba bytesPerRow:(NSUInteger)w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    return true;
}
static uint64_t fog_used;   /* command buffer that last used the fog table */
static void mt_fog_table(const uint8_t table[64]) {
    setup();
    if (fog_used > atomic_load(&completed)) {
        /* a fresh texture: work still in flight keeps the old table */
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:64 height:1 mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        fog_tex = [dev newTextureWithDescriptor:d];
        fog_used = 0;
    }
    [fog_tex replaceRegion:MTLRegionMake2D(0, 0, 64, 1) mipmapLevel:0 withBytes:table bytesPerRow:64];
    st_bound = false;
}

/* ---------------- drawing ---------------- */
static void scissor_for(const int *clip, float win_w, float win_h, MTLScissorRect *r) {
    /* the GL backend's rounding (glScissor from the bottom), turned into rows from the top */
    double kx = tgt_w / win_w, ky = tgt_h / win_h;
    long x = lround(clip[0] * kx), yb = lround((win_h - clip[3]) * ky), w = lround((clip[2] - clip[0]) * kx), h = lround((clip[3] - clip[1]) * ky);
    long yt = tgt_h - (yb + h);
    if (x < 0) { w += x; x = 0; } if (yt < 0) { h += yt; yt = 0; }
    if (x > tgt_w) x = tgt_w; if (yt > tgt_h) yt = tgt_h;
    if (x + w > tgt_w) w = tgt_w - x; if (yt + h > tgt_h) h = tgt_h - yt;
    if (w < 0) w = 0; if (h < 0) h = 0;
    r->x = x; r->y = yt; r->width = w; r->height = h;
}
static void bind_state(void) {
    if (st_bound) return;
    begin_pass();
    const RbState *s = &st;
    [enc setRenderPipelineState:pipe_for(s)];
    [enc setDepthStencilState:depth_state(s->depth_mode != 0, s->depth_func, s->depth_write)];
    [enc setViewport:(MTLViewport){0, 0, tgt_w, tgt_h, 0, 1}];
    MTLScissorRect sr; scissor_for(s->clip, s->res[0], s->res[1], &sr);
    [enc setScissorRect:sr];
    FU u; memset(&u, 0, sizeof u);
    for (int t = 0; t < 2; t++) {
        const RbTexUnit *x = &s->t[t];
        if (!x->tex || !mtex[x->tex].t) {
            if (x->tex) LOG("Metal: texture %d used before it has contents", x->tex);
            continue;
        }
        MTex *m = &mtex[x->tex];
        tex_used(m);
        [enc setFragmentTexture:m->t atIndex:t];
        [enc setFragmentSamplerState:sampler_for(x->min_linear, x->mag_linear, x->mip, x->wrap_s, x->wrap_t, m->max_level) atIndex:t];
        float *sc = t ? u.scale1 : u.scale0; sc[0] = x->scale[0]; sc[1] = x->scale[1];
    }
    [enc setFragmentTexture:fog_tex atIndex:2]; fog_used = serial;
    [enc setFragmentSamplerState:sampler_linear_clamp() atIndex:2];
    memcpy(u.fog_color, s->fog_color, sizeof s->fog_color); memcpy(u.chroma, s->chroma, sizeof s->chroma);
    u.alpha_ref = s->alpha_ref; u.bias = s->bias;
    [enc setFragmentBytes:&u length:sizeof u atIndex:0];
    float res[2] = {s->res[0], s->res[1]};
    [enc setVertexBytes:res length:sizeof res atIndex:1];
    st_bound = true;
}
static void mt_set_state(const RbState *s) {
    setup();
    st = *s; st_valid = true; st_bound = false;
    ensure_target();
}
static void mt_draw(int prim, const float *v, int n) {
    if (!n || !st_valid) return;
    bind_state();
    size_t bytes = (size_t)n * RB_VF * sizeof(float);
    id<MTLBuffer> b = ring[frame_ix]; size_t off = ring_off;
    if (ring_off + bytes > RING) { b = [dev newBufferWithBytes:v length:bytes options:MTLResourceStorageModeShared]; off = 0; }
    else { memcpy((uint8_t *)b.contents + ring_off, v, bytes); ring_off += (bytes + 255) & ~(size_t)255; }
    [enc setVertexBuffer:b offset:off atIndex:0];
    MTLPrimitiveType pt = prim == RB_LINES ? MTLPrimitiveTypeLine : prim == RB_POINTS ? MTLPrimitiveTypePoint : MTLPrimitiveTypeTriangle;
    [enc drawPrimitives:pt vertexStart:0 vertexCount:n];
}
static id<MTLRenderPipelineState> clear_pipes[4][2];   /* [color mask][depth] */
static void quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, float rw, float rh) {
    QV q[6] = {{{x0, y0}, {u0, v0}}, {{x1, y0}, {u1, v0}}, {{x1, y1}, {u1, v1}}, {{x0, y0}, {u0, v0}}, {{x1, y1}, {u1, v1}}, {{x0, y1}, {u0, v1}}};
    float res[2] = {rw, rh};
    [enc setVertexBytes:q length:sizeof q atIndex:0];
    [enc setVertexBytes:res length:sizeof res atIndex:1];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
}
static void mt_clear(const float c[4], double depth, bool clear_depth, bool depth_write) {
    if (!st_valid) return;
    begin_pass();
    int mask = (st.mask_rgb ? 1 : 0) | (st.mask_a ? 2 : 0);
    id<MTLRenderPipelineState> __strong *slot = &clear_pipes[mask][0];
    if (!*slot) *slot = make_pipe(f_vs_quad, f_clear, NULL, mask, false);
    [enc setRenderPipelineState:*slot];
    [enc setDepthStencilState:depth_state(true, 7, clear_depth && depth_write)];   /* always pass; write = depth cleared */
    [enc setViewport:(MTLViewport){0, 0, tgt_w, tgt_h, 0, 1}];
    MTLScissorRect sr; scissor_for(st.clip, st.res[0], st.res[1], &sr);
    [enc setScissorRect:sr];
    CU u = {{c[0], c[1], c[2], c[3]}, (float)depth, {0, 0, 0}};
    [enc setFragmentBytes:&u length:sizeof u atIndex:0];
    quad(0, 0, st.res[0], st.res[1], 0, 0, 1, 1, st.res[0], st.res[1]);
    st_bound = false;
}

/* ---------------- linear frame buffer ---------------- */
static void read_target_rgba(uint8_t *rgba) {   /* bottom row first, like glReadPixels */
    end_pass();
    size_t row = (size_t)tgt_w * 4;
    id<MTLBuffer> b = [dev newBufferWithLength:row * tgt_h options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromTexture:tgt_color sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(tgt_w, tgt_h, 1)
               toBuffer:b destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:row * tgt_h];
    [be endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    new_cb();
    const uint8_t *src = b.contents;
    for (int y = 0; y < tgt_h; y++) memcpy(rgba + (size_t)y * row, src + (size_t)(tgt_h - 1 - y) * row, row);
}
static void mt_read_target(uint8_t *rgba, int *fw, int *fh) {
    setup(); ensure_target();
    *fw = tgt_w; *fh = tgt_h;
    read_target_rgba(rgba);
}
static void mt_blit(const uint8_t *img, int x, int y, int w, int h, bool keyed, bool origin_lower, int win_w, int win_h) {
    setup();
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:h mipmapped:NO];
    d.storageMode = MTLStorageModeShared; d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> t = [dev newTextureWithDescriptor:d];
    [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:img bytesPerRow:(NSUInteger)w * 4];
    begin_pass();
    static id<MTLRenderPipelineState> ps[2];
    if (!ps[keyed]) ps[keyed] = make_pipe(f_vs_quad, keyed ? f_tex_keyed : f_tex, NULL, 3, false);
    [enc setRenderPipelineState:ps[keyed]];
    [enc setDepthStencilState:depth_state(false, 7, false)];
    [enc setViewport:(MTLViewport){0, 0, tgt_w, tgt_h, 0, 1}];
    [enc setScissorRect:(MTLScissorRect){0, 0, (NSUInteger)tgt_w, (NSUInteger)tgt_h}];
    [enc setFragmentTexture:t atIndex:0];
    [enc setFragmentSamplerState:keyed ? sampler_nearest_clamp() : sampler_linear_clamp() atIndex:0];
    /* image rows: top first, or bottom first with origin_lower (texture row 0 is its first row) */
    float y0 = origin_lower ? win_h - y - h : y, y1 = y0 + h;
    float v0 = origin_lower ? 1 : 0, v1 = origin_lower ? 0 : 1;
    quad(x, y0, x + w, y1, 0, v0, 1, v1, win_w, win_h);
    st_bound = false;
}

/* ---------------- frames ---------------- */
static void mt_attach(void) { setup(); }
static void mt_invalidate(void) {}
static void mt_target(int *fw, int *fh, int *gw, int *gh) { setup(); ensure_target(); *fw = tgt_w; *fh = tgt_h; *gw = game_w; *gh = game_h; }
/* grFinish (the driver calls it every frame): nothing here needs the CPU to wait for the GPU (reads of
   the frame or of textures wait for their own data), so it does not stall; frames in flight stay limited
   by the present */
static void mt_finish(void) {}
static int drawable_w, drawable_h;
static void mt_present(void) {
    setup();
    @autoreleasepool {
        end_pass();
        if (shot_due()) {
            uint8_t *px = malloc((size_t)tgt_w * tgt_h * 4);
            read_target_rgba(px);
            shot_write(px, tgt_w, tgt_h, 4);
            free(px);
        }
        int ww = 0, wh = 0;
        SDL_GetWindowSizeInPixels(main_sdl_window(), &ww, &wh);
        if (ww > 0 && wh > 0 && (ww != drawable_w || wh != drawable_h)) {
            drawable_w = ww; drawable_h = wh;
            DSize *s = malloc(sizeof *s); s->w = ww; s->h = wh;
            SDL_RunOnMainThread(main_set_drawable, s, true);
        }
        bool vs = present_vsync() != 0;
        #if !TARGET_OS_IPHONE
        if (layer.displaySyncEnabled != vs) layer.displaySyncEnabled = vs;
#endif
        static uint64_t last_present;
        uint64_t tnow = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        hud_update(last_present ? (tnow - last_present) / 1e6f : 0);
        last_present = tnow;
        id<CAMetalDrawable> dr = ww > 0 && wh > 0 ? [layer nextDrawable] : nil;
        if (dr) {
            MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
            p.colorAttachments[0].texture = dr.texture;
            p.colorAttachments[0].loadAction = MTLLoadActionClear;
            p.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            p.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
            static id<MTLRenderPipelineState> ps_img, ps_hud;
            if (!ps_img) {
                MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
                d.vertexFunction = f_vs_quad; d.fragmentFunction = f_tex;
                d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
                NSError *err = nil;
                ps_img = [dev newRenderPipelineStateWithDescriptor:d error:&err];
                d.colorAttachments[0].blendingEnabled = YES;   /* the HUD bitmap is premultiplied */
                d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
                d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
                d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                ps_hud = [dev newRenderPipelineStateWithDescriptor:d error:&err];
                if (!ps_img || !ps_hud) fatal("Metal present pipeline: %s", err.localizedDescription.UTF8String);
            }
            /* fit, keep aspect (as the GL present) */
            int dw = ww, dh = (int)((long)ww * tgt_h / tgt_w);
            if (dh > wh) { dh = wh; dw = (int)((long)wh * tgt_w / tgt_h); }
            int dx = (ww - dw) / 2, dy = (wh - dh) / 2;
            enc = e;
            [e setRenderPipelineState:ps_img];
            [e setViewport:(MTLViewport){0, 0, ww, wh, 0, 1}];
            [e setFragmentTexture:tgt_color atIndex:0];
            [e setFragmentSamplerState:sampler_linear_clamp() atIndex:0];
            quad(dx, dy, dx + dw, dy + dh, 0, 0, 1, 1, ww, wh);
            int hx, hy, hw, hh;
            const uint8_t *hp = hud_panel(ww, wh, game_w, game_h, tgt_w, tgt_h, "Glide 3 → Metal", &hx, &hy, &hw, &hh);
            if (hp) {
                MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:hw height:hh mipmapped:NO];
                d.storageMode = MTLStorageModeShared; d.usage = MTLTextureUsageShaderRead;
                id<MTLTexture> t = [dev newTextureWithDescriptor:d];
                [t replaceRegion:MTLRegionMake2D(0, 0, hw, hh) mipmapLevel:0 withBytes:hp bytesPerRow:(NSUInteger)hw * 4];
                [e setRenderPipelineState:ps_hud];
                [e setFragmentTexture:t atIndex:0];
                [e setFragmentSamplerState:sampler_nearest_clamp() atIndex:0];
                quad(hx, hy, hx + hw, hy + hh, 0, 0, 1, 1, ww, wh);
            }
#if TARGET_OS_IPHONE
            int tw = 0, th = 0; const uint8_t *tp = touch_ios_overlay(ww, wh, &tw, &th);
            if (tp && tw > 0 && th > 0) {
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:tw height:th mipmapped:NO];
                td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageShaderRead;
                id<MTLTexture> tt = [dev newTextureWithDescriptor:td];
                [tt replaceRegion:MTLRegionMake2D(0, 0, tw, th) mipmapLevel:0 withBytes:tp bytesPerRow:(NSUInteger)tw * 4];
                [e setRenderPipelineState:ps_hud]; [e setFragmentTexture:tt atIndex:0]; [e setFragmentSamplerState:sampler_linear_clamp() atIndex:0];
                quad(0, 0, ww, wh, 0, 0, 1, 1, ww, wh);
            }
#endif
            [e endEncoding];
            enc = nil;
            {   /* debug: NFS_SHOT_WINDOW=<file.ppm> saves the final window image (with the HUD) every 120 frames */
                static const char *wf = (const char *)1; static int wn;
                if (wf == (const char *)1) wf = getenv("NFS_SHOT_WINDOW");
                if (wf && ++wn % 120 == 0) {
                    size_t row = (size_t)ww * 4;
                    id<MTLBuffer> b = [dev newBufferWithLength:row * wh options:MTLResourceStorageModeShared];
                    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
                    [be copyFromTexture:dr.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(ww, wh, 1)
                               toBuffer:b destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:row * wh];
                    [be endEncoding];
                    const char *path = wf;
                    [cb addCompletedHandler:^(id<MTLCommandBuffer> x) {
                        FILE *f = fopen(path, "wb");
                        if (!f) return;
                        fprintf(f, "P6 %d %d 255\n", ww, wh);
                        const uint8_t *px = b.contents;
                        for (size_t i = 0; i < (size_t)ww * wh; i++) { uint8_t rgb[3] = {px[4 * i + 2], px[4 * i + 1], px[4 * i]}; fwrite(rgb, 1, 3, f); }
                        fclose(f);
                    }];
                }
            }
            if (present_lock60_now()) [cb presentDrawable:dr afterMinimumDuration:1.0 / 60.0];
            else [cb presentDrawable:dr];
        }
        dispatch_semaphore_t sem = frames_sem;
        [cb addCompletedHandler:^(id<MTLCommandBuffer> b) { dispatch_semaphore_signal(sem); }];
        [cb commit];
        present_count_fps();
        dispatch_semaphore_wait(frames_sem, DISPATCH_TIME_FOREVER);
        frame_ix = (frame_ix + 1) % FRAMES; ring_off = 0;
        new_cb();
        st_bound = false;
        ensure_target();   /* follows window resizes and game mode changes */
    }
}

const RbBackend RB_METAL = {"Metal", mt_attach, mt_invalidate, mt_target, mt_present, mt_finish, mt_set_state, mt_draw, mt_clear,
                            mt_fog_table, mt_tex_new, mt_tex_alloc, mt_tex_upload, mt_tex_levels, mt_tex_read, mt_read_target, mt_blit};
