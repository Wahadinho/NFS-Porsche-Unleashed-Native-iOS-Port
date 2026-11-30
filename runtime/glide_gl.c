/* OpenGL 2.1 backend of the Glide layer (see rbackend.h): one GLSL program per Glide state, the
   offscreen target and the window are shared with gl.c. */
#include "rt.h"
#define RB_IMPL
#include "rbackend.h"
#include <SDL3/SDL.h>
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>

void glide_gl_attach(void);
void glide_gl_invalidate(void);
void glide_gl_present(void);
void glide_gl_target(int *fw, int *fh, int *gw, int *gh);

/* ---------------- shader ---------------- */
static const char *VS =
    "#version 120\n"
    "uniform vec2 res;\n"
    "attribute vec4 a_pos;\n"      /* x, y, z(0..65535), oow */
    "attribute vec4 a_col;\n"      /* 0..255 */
    "attribute vec3 a_t0;\n"       /* sow, tow, qow */
    "attribute vec3 a_t1;\n"
    "attribute float a_fog;\n"
    "varying vec4 v_col; varying vec3 v_t0, v_t1; varying float v_oow, v_z, v_fog;\n"
    "void main() {\n"
    "  gl_Position = vec4(a_pos.x / res.x * 2.0 - 1.0, 1.0 - a_pos.y / res.y * 2.0, 0.0, 1.0);\n"
    "  v_col = a_col / 255.0; v_t0 = a_t0; v_t1 = a_t1; v_oow = a_pos.w; v_z = a_pos.z; v_fog = a_fog;\n"
    "}\n";

/* Glide combine: f(local, other) per function, scaled by a factor; all in 0..1 */
static const char *FS =
    "uniform sampler2D tex0, tex1; uniform vec2 scale0, scale1;\n"
    "uniform vec3 fog_color; uniform sampler2D fog_tab;\n"
    "uniform float alpha_ref;\n"
    "uniform vec3 chroma;\n"
    "uniform float bias;\n"
    "varying vec4 v_col; varying vec3 v_t0, v_t1; varying float v_oow, v_z, v_fog;\n"
    "vec3 comb_rgb(int func, vec3 fac, vec3 l, float la, vec3 o) {\n"
    "  if (func == 0) return vec3(0.0);\n"
    "  if (func == 1) return l;\n"
    "  if (func == 2) return vec3(la);\n"
    "  if (func == 3) return fac * o;\n"
    "  if (func == 4) return fac * o + l;\n"
    "  if (func == 5) return fac * o + vec3(la);\n"
    "  if (func == 6) return fac * (o - l);\n"
    "  if (func == 7) return fac * (o - l) + l;\n"
    "  if (func == 8) return fac * (o - l) + vec3(la);\n"
    "  if (func == 9) return fac * (-l) + l;\n"
    "  return fac * (-l) + vec3(la);\n"   /* 0x10 */
    "}\n"
    "float comb_a(int func, float fac, float l, float o) {\n"
    "  if (func == 0) return 0.0;\n"
    "  if (func == 1 || func == 2) return l;\n"
    "  if (func == 3) return fac * o;\n"
    "  if (func == 4 || func == 5) return fac * o + l;\n"
    "  if (func == 6) return fac * (o - l);\n"
    "  if (func == 7 || func == 8) return fac * (o - l) + l;\n"
    "  return fac * (-l) + l;\n"
    "}\n"
    /* color/alpha combine factor: 0 zero, 1 local, 2 other alpha, 3 local alpha, 4 texture alpha,
       5 texture rgb, 8 one, 9 1-local, 10 1-other alpha, 11 1-local alpha, 12 1-texture alpha */
    "vec3 cfac(int f, vec3 l, float la, float oa, vec4 t) {\n"
    "  if (f == 0) return vec3(0.0); if (f == 1) return l; if (f == 2) return vec3(oa); if (f == 3) return vec3(la);\n"
    "  if (f == 4) return vec3(t.a); if (f == 5) return t.rgb; if (f == 8) return vec3(1.0); if (f == 9) return 1.0 - l;\n"
    "  if (f == 10) return vec3(1.0 - oa); if (f == 11) return vec3(1.0 - la); if (f == 12) return vec3(1.0 - t.a);\n"
    "  return vec3(1.0);\n"
    "}\n"
    "float afac(int f, float l, float oa, vec4 t) {\n"
    "  if (f == 0) return 0.0; if (f == 1 || f == 3) return l; if (f == 2) return oa; if (f == 4) return t.a;\n"
    "  if (f == 8) return 1.0; if (f == 9 || f == 11) return 1.0 - l; if (f == 10) return 1.0 - oa; if (f == 12) return 1.0 - t.a;\n"
    "  return 1.0;\n"
    "}\n"
    /* texture combine factors: 0 zero, 1 local, 2 other alpha, 3 local alpha, 4 detail, 5 lod fraction,
       8 one, 9 1-local, 10 1-other alpha, 11 1-local alpha, 12 1-detail, 13 1-lod fraction */
    "vec3 tfac(int f, vec4 l, vec4 o) {\n"
    "  if (f == 0 || f == 4 || f == 5) return vec3(0.0); if (f == 1) return l.rgb; if (f == 2) return vec3(o.a);\n"
    "  if (f == 3) return vec3(l.a); if (f == 9) return 1.0 - l.rgb; if (f == 10) return vec3(1.0 - o.a);\n"
    "  if (f == 11) return vec3(1.0 - l.a); return vec3(1.0);\n"
    "}\n"
    "float tafac(int f, vec4 l, vec4 o) {\n"
    "  if (f == 0 || f == 4 || f == 5) return 0.0; if (f == 1 || f == 3) return l.a; if (f == 2) return o.a;\n"
    "  if (f == 9 || f == 11) return 1.0 - l.a; if (f == 10) return 1.0 - o.a; return 1.0;\n"
    "}\n"
    "vec4 tmu(ivec4 m, ivec2 inv, vec4 l, vec4 o) {\n"
    "  vec3 rgb = comb_rgb(m.x, tfac(m.y, l, o), l.rgb, l.a, o.rgb);\n"
    "  float al = comb_a(m.z, tafac(m.w, l, o), l.a, o.a);\n"
    "  if (inv.x != 0) rgb = 1.0 - rgb; if (inv.y != 0) al = 1.0 - al;\n"
    "  return clamp(vec4(rgb, al), 0.0, 1.0);\n"
    "}\n"
    "void main() {\n"
    "  vec4 t1 = vec4(0.0), t0 = vec4(0.0);\n"
    "  if (use1 != 0) { float q = q_from != 0 ? v_t1.z : v_oow; t1 = texture2D(tex1, v_t1.xy / q / scale1); }\n"
    "  if (use0 != 0) { float q = q_from != 0 ? v_t0.z : v_oow; t0 = texture2D(tex0, v_t0.xy / q / scale0); }\n"
    "  vec4 up = use1 != 0 ? tmu(tc1, tc1_inv, t1, vec4(0.0)) : vec4(0.0);\n"
    "  vec4 tex = use0 != 0 ? tmu(tc0, tc0_inv, t0, up) : up;\n"
    "  if (chroma_on != 0 && all(lessThan(abs(tex.rgb - chroma), vec3(0.5 / 255.0)))) discard;\n"
    "  vec4 iter = v_col;\n"
    "  vec4 cl = cc.z == 0 ? iter : vec4(0.0);\n"            /* local: iterated or constant (0) */
    "  vec4 co = cc.w == 0 ? iter : cc.w == 1 ? tex : vec4(0.0);\n"
    "  float al = ac.z == 0 ? iter.a : 0.0;\n"
    "  float ao = ac.w == 0 ? iter.a : ac.w == 1 ? tex.a : 0.0;\n"
    "  vec3 rgb = comb_rgb(cc.x, cfac(cc.y, cl.rgb, al, ao, tex), cl.rgb, al, co.rgb);\n"
    "  float alpha = comb_a(ac.x, afac(ac.y, al, ao, tex), al, ao);\n"
    "  if (cc_inv != 0) rgb = 1.0 - rgb; if (ac_inv != 0) alpha = 1.0 - alpha;\n"
    "  rgb = clamp(rgb, 0.0, 1.0); alpha = clamp(alpha, 0.0, 1.0);\n"
    "  float w = 1.0 / max(v_oow, 1e-8);\n"
    "  if (fog_mode != 0) {\n"
    /* fog table index from w: 64 entries, w(i) = 2^(i/4) * (1 + (i%4)/4) (Glide's table layout) */
    "    float lw = log2(max(w, 1.0));\n"
    "    float f = texture2D(fog_tab, vec2(clamp((lw * 4.0 + 0.5) / 64.0, 0.0, 1.0), 0.5)).r;\n"
    "    if (fog_mode == 1) f = v_fog;\n"
    "    rgb = mix(rgb, fog_color, f);\n"
    "  }\n"
    "  if (alpha_func != 7) {\n"
    "    float r = alpha_ref; bool pass = true;\n"
    "    if (alpha_func == 0) pass = false; else if (alpha_func == 1) pass = alpha < r; else if (alpha_func == 2) pass = abs(alpha - r) < 0.5/255.0;\n"
    "    else if (alpha_func == 3) pass = alpha <= r + 0.5/255.0; else if (alpha_func == 4) pass = alpha > r; else if (alpha_func == 5) pass = abs(alpha - r) >= 0.5/255.0;\n"
    "    else if (alpha_func == 6) pass = alpha >= r - 0.5/255.0;\n"
    "    if (!pass) discard;\n"
    "  }\n"
    "  gl_FragColor = vec4(rgb, alpha);\n"
    /* depth: z buffer from vertex z (0..65535), w buffer from log2(w) (monotonic like a float w) */
    "#if DEPTH\n"
    "  float d = depth_mode == 2 || depth_mode == 4 ? clamp(log2(max(w, 1.0)) / 20.0, 0.0, 1.0) : clamp(v_z / 65535.0, 0.0, 1.0);\n"
    "  gl_FragDepth = clamp(d + bias, 0.0, 1.0);\n"
    "#endif\n"
    "}\n";

static GLuint compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[2048]; glGetShaderInfoLog(s, sizeof log, NULL, log); fatal("Glide shader: %s", log); }
    return s;
}
enum { A_POS = 0, A_COL = 1, A_T0 = 2, A_T1 = 3, A_FOG = 4 };
/* Shader variants: the combine modes, texture use, fog mode, alpha test, chroma key and depth mode
   are compile-time constants of each fragment program (no per-pixel branching on them; no depth
   writes when the depth buffer is off), compiled on first use and kept. */
typedef struct Variant { int key[RB_NKEY]; GLuint prog; GLint res, scale[2], fog_color, alpha_ref, chroma, bias; } Variant;
#define MAX_VAR 1024
static Variant variants[MAX_VAR]; static int nvar;
static GLuint vs_shader, fog_tex;
static bool ready;
static void setup(void) {
    if (ready) return;
    glide_gl_attach();
    ready = true;
    vs_shader = compile(GL_VERTEX_SHADER, VS);
    glGenTextures(1, &fog_tex);
    static const uint8_t zero[64];
    glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, fog_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, 64, 1, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, zero);
    glActiveTexture(GL_TEXTURE0);
    glDisable(GL_CULL_FACE); glDisable(GL_LIGHTING);
    LOG("Glide: GL program ready");
}
static Variant *variant_for(const int *k) {
    for (int i = 0; i < nvar; i++) if (!memcmp(variants[i].key, k, sizeof variants[i].key)) return &variants[i];
    if (nvar == MAX_VAR) fatal("too many Glide shader variants");
    char hdr[1024];
    snprintf(hdr, sizeof hdr,
             "#version 120\n#define DEPTH %d\n"
             "const ivec4 cc = ivec4(%d, %d, %d, %d); const int cc_inv = %d;\n"
             "const ivec4 ac = ivec4(%d, %d, %d, %d); const int ac_inv = %d;\n"
             "const ivec4 tc0 = ivec4(%d, %d, %d, %d); const ivec2 tc0_inv = ivec2(%d, %d);\n"
             "const ivec4 tc1 = ivec4(%d, %d, %d, %d); const ivec2 tc1_inv = ivec2(%d, %d);\n"
             "const int use0 = %d; const int use1 = %d; const int q_from = %d; const int fog_mode = %d;\n"
             "const int alpha_func = %d; const int chroma_on = %d; const int depth_mode = %d;\n",
             k[28] != 0, k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7], k[8], k[9],
             k[10], k[11], k[12], k[13], k[14], k[15], k[16], k[17], k[18], k[19], k[20], k[21],
             k[22], k[23], k[24], k[25], k[26], k[27], k[28]);
    size_t n = strlen(hdr) + strlen(FS) + 1;
    char *src = malloc(n); snprintf(src, n, "%s%s", hdr, FS);
    Variant *v = &variants[nvar];
    GLuint p = glCreateProgram();
    glAttachShader(p, vs_shader);
    GLuint f = compile(GL_FRAGMENT_SHADER, src);
    free(src);
    glAttachShader(p, f);
    glBindAttribLocation(p, A_POS, "a_pos"); glBindAttribLocation(p, A_COL, "a_col");
    glBindAttribLocation(p, A_T0, "a_t0"); glBindAttribLocation(p, A_T1, "a_t1"); glBindAttribLocation(p, A_FOG, "a_fog");
    glLinkProgram(p);
    GLint ok; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { char log[2048]; glGetProgramInfoLog(p, sizeof log, NULL, log); fatal("Glide program: %s", log); }
    glDeleteShader(f);
    glUseProgram(p);
    glUniform1i(glGetUniformLocation(p, "tex0"), 0); glUniform1i(glGetUniformLocation(p, "tex1"), 1);
    glUniform1i(glGetUniformLocation(p, "fog_tab"), 2);
    memcpy(v->key, k, sizeof v->key); v->prog = p;
    v->res = glGetUniformLocation(p, "res"); v->scale[0] = glGetUniformLocation(p, "scale0"); v->scale[1] = glGetUniformLocation(p, "scale1");
    v->fog_color = glGetUniformLocation(p, "fog_color"); v->alpha_ref = glGetUniformLocation(p, "alpha_ref");
    v->chroma = glGetUniformLocation(p, "chroma"); v->bias = glGetUniformLocation(p, "bias");
    nvar++;
    if (nvar % 16 == 0) LOG("Glide: %d shader variants", nvar);
    return v;
}

/* ---------------- target / frames ---------------- */
static void gl_attach(void) { glide_gl_attach(); }
static void gl_invalidate(void) { glide_gl_invalidate(); }
static void gl_target(int *fw, int *fh, int *gw, int *gh) { glide_gl_target(fw, fh, gw, gh); }
static void gl_present(void) { setup(); glUseProgram(0); glDisable(GL_SCISSOR_TEST); glide_gl_present(); }
static void gl_finish(void) { if (ready) glFinish(); }

/* ---------------- state ---------------- */
static GLenum blend(uint32_t f, bool src) {
    switch (f) {
    case 0: return GL_ZERO; case 1: return GL_SRC_ALPHA; case 2: return src ? GL_DST_COLOR : GL_SRC_COLOR;
    case 3: return GL_DST_ALPHA; case 4: return GL_ONE; case 5: return GL_ONE_MINUS_SRC_ALPHA;
    case 6: return src ? GL_ONE_MINUS_DST_COLOR : GL_ONE_MINUS_SRC_COLOR; case 7: return GL_ONE_MINUS_DST_ALPHA;
    case 0xf: return GL_SRC_ALPHA_SATURATE; default: return GL_ONE;
    }
}
static void set_scissor(const int *clip, float win_w, float win_h, int fbw, int fbh) {
    /* clip window in game pixels (top-left origin) -> scaled GL scissor (bottom-left origin) */
    double kx = fbw / win_w, ky = fbh / win_h;
    int x0 = clip[0], y0 = clip[1], x1 = clip[2], y1 = clip[3];
    glEnable(GL_SCISSOR_TEST);
    glScissor(lround(x0 * kx), lround((win_h - y1) * ky), lround((x1 - x0) * kx), lround((y1 - y0) * ky));
}
static void gl_set_state(const RbState *s) {
    setup();
    int fbw, fbh, gw, gh;
    glide_gl_target(&fbw, &fbh, &gw, &gh);
    glViewport(0, 0, fbw, fbh);
    Variant *var = variant_for(s->key);
    glUseProgram(var->prog);
    glUniform2f(var->res, s->res[0], s->res[1]);
    set_scissor(s->clip, s->res[0], s->res[1], fbw, fbh);
    for (int t = 0; t < 2; t++) {
        const RbTexUnit *u = &s->t[t];
        if (!u->tex) continue;
        glActiveTexture(GL_TEXTURE0 + t);
        glBindTexture(GL_TEXTURE_2D, u->tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, u->mag_linear ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                        u->mip ? (u->min_linear ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST) : (u->min_linear ? GL_LINEAR : GL_NEAREST));
        static const GLint wrap[3] = {GL_REPEAT, GL_CLAMP_TO_EDGE, GL_MIRRORED_REPEAT};
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap[u->wrap_s % 3]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap[u->wrap_t % 3]);
        glUniform2f(var->scale[t], u->scale[0], u->scale[1]);
    }
    glActiveTexture(GL_TEXTURE0);
    glUniform3f(var->fog_color, s->fog_color[0], s->fog_color[1], s->fog_color[2]);
    glUniform1f(var->alpha_ref, s->alpha_ref);
    glUniform3f(var->chroma, s->chroma[0], s->chroma[1], s->chroma[2]);
    glUniform1f(var->bias, s->bias);
    if (s->depth_mode) { glEnable(GL_DEPTH_TEST); glDepthFunc(GL_NEVER + s->depth_func); }
    else glDisable(GL_DEPTH_TEST);
    glDepthMask(s->depth_write);
    glColorMask(s->mask_rgb, s->mask_rgb, s->mask_rgb, s->mask_a);
    const uint32_t *b = s->blend;
    if (b[0] == 4 && b[1] == 0 && b[2] == 4 && b[3] == 0) glDisable(GL_BLEND);
    else { glEnable(GL_BLEND); glBlendFuncSeparate(blend(b[0], true), blend(b[1], false), blend(b[2], true), blend(b[3], false)); }
}
static void gl_draw(int prim, const float *v, int n) {
    if (!n) return;
    const GLsizei st = RB_VF * sizeof(float);
    glEnableVertexAttribArray(A_POS); glVertexAttribPointer(A_POS, 4, GL_FLOAT, GL_FALSE, st, v);
    glEnableVertexAttribArray(A_COL); glVertexAttribPointer(A_COL, 4, GL_FLOAT, GL_FALSE, st, v + 4);
    glEnableVertexAttribArray(A_T0); glVertexAttribPointer(A_T0, 3, GL_FLOAT, GL_FALSE, st, v + 8);
    glEnableVertexAttribArray(A_T1); glVertexAttribPointer(A_T1, 3, GL_FLOAT, GL_FALSE, st, v + 11);
    glEnableVertexAttribArray(A_FOG); glVertexAttribPointer(A_FOG, 1, GL_FLOAT, GL_FALSE, st, v + 14);
    glDrawArrays(prim == RB_LINES ? GL_LINES : prim == RB_POINTS ? GL_POINTS : GL_TRIANGLES, 0, n);
    glDisableVertexAttribArray(A_POS); glDisableVertexAttribArray(A_COL); glDisableVertexAttribArray(A_T0);
    glDisableVertexAttribArray(A_T1); glDisableVertexAttribArray(A_FOG);
}
static void gl_clear(const float c[4], double depth, bool clear_depth, bool depth_write) {
    glClearColor(c[0], c[1], c[2], c[3]);
    glClearDepth(depth);
    glDepthMask(depth_write);
    glClear(GL_COLOR_BUFFER_BIT | (clear_depth ? GL_DEPTH_BUFFER_BIT : 0));
}
static void gl_fog_table(const uint8_t table[64]) {
    setup();
    glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, fog_tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 64, 1, GL_LUMINANCE, GL_UNSIGNED_BYTE, table);
    glActiveTexture(GL_TEXTURE0);
}

/* ---------------- textures ---------------- */
static int gl_tex_new(void) { setup(); GLuint id; glGenTextures(1, &id); return (int)id; }
static void gl_tex_alloc(int id, int w, int h, int levels) {
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, id);
    for (int lv = 0; lv < levels; lv++) {
        glTexImage2D(GL_TEXTURE_2D, lv, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
}
static void gl_tex_upload(int id, int level, int y, int w, int h, const uint8_t *rgba) {
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, id);
    glTexSubImage2D(GL_TEXTURE_2D, level, 0, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
}
static void gl_tex_levels(int id, int max_level) {
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, max_level);
}
static bool gl_tex_read(int id, int w, int h, uint8_t *rgba) {
    (void)w; (void)h;
    glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_2D, id);   /* a unit the draws do not use */
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glActiveTexture(GL_TEXTURE0);
    return true;
}

/* ---------------- linear frame buffer ---------------- */
static void gl_read_target(uint8_t *rgba, int *fw, int *fh) {
    int gw, gh; glide_gl_target(fw, fh, &gw, &gh);
    glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, 0);
    glide_gl_invalidate(); glide_gl_attach();
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, *fw, *fh, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
}
static void gl_blit(const uint8_t *img, int x, int y, int w, int h, bool keyed, bool origin_lower, int win_w, int win_h) {
    setup();
    static GLuint t;
    if (!t) glGenTextures(1, &t);
    glUseProgram(0);
    int fw, fh, gw, gh; glide_gl_target(&fw, &fh, &gw, &gh);
    glViewport(0, 0, fw, fh);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_ALPHA_TEST); glDisable(GL_FOG);
    glColorMask(1, 1, 1, 1);
    glActiveTexture(GL_TEXTURE1); glDisable(GL_TEXTURE_2D); glActiveTexture(GL_TEXTURE0);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    if (keyed) { glEnable(GL_ALPHA_TEST); glAlphaFunc(GL_GREATER, 0.5f);
                 glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST); }
    glMatrixMode(GL_PROJECTION); glPushMatrix(); glLoadIdentity(); glOrtho(0, win_w, win_h, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW); glPushMatrix(); glLoadIdentity();
    float y0 = origin_lower ? win_h - y - h : y, y1 = y0 + h;
    float ty0 = origin_lower ? 1 : 0, ty1 = origin_lower ? 0 : 1;
    glBegin(GL_QUADS);
    glTexCoord2f(0, ty0); glVertex2f(x, y0); glTexCoord2f(1, ty0); glVertex2f(x + w, y0);
    glTexCoord2f(1, ty1); glVertex2f(x + w, y1); glTexCoord2f(0, ty1); glVertex2f(x, y1);
    glEnd();
    glPopMatrix(); glMatrixMode(GL_PROJECTION); glPopMatrix(); glMatrixMode(GL_MODELVIEW);
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_ALPHA_TEST);
}

const RbBackend RB_GL = {"OpenGL", gl_attach, gl_invalidate, gl_target, gl_present, gl_finish, gl_set_state, gl_draw, gl_clear,
                         gl_fog_table, gl_tex_new, gl_tex_alloc, gl_tex_upload, gl_tex_levels, gl_tex_read, gl_read_target, gl_blit};
