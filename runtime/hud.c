/* Performance HUD (Cmd+J): system info, FPS, frame-time line graph, CPU/GPU/memory.
   Drawn with CoreGraphics/CoreText into a premultiplied RGBA bitmap of the panel; the render
   backend puts that bitmap over the frame (no GPU-API code here). */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>
#include <CoreText/CoreText.h>
#include <CoreGraphics/CoreGraphics.h>
#include <sys/sysctl.h>
#include <math.h>

extern volatile float stat_cpu, stat_gpu, stat_ram_mb, stat_game_w, stat_sys_w, stat_cpu_c, stat_gpu_c;
SDL_Window *main_sdl_window(void);

/* ---------------- text ---------------- */
/* Menlo (terminal face), else SF Mono, else the system monospaced face */
static CTFontRef mono_font(float size, bool bold) {
    const char *names[] = {bold ? "Menlo-Bold" : "Menlo-Regular", bold ? "SFMono-Semibold" : "SFMono-Regular"};
    for (int i = 0; i < 2; i++) {
        CFStringRef n = CFStringCreateWithCString(NULL, names[i], kCFStringEncodingUTF8);
        CTFontRef f = CTFontCreateWithName(n, size, NULL);
        CFRelease(n);
        CFStringRef got = CTFontCopyPostScriptName(f);
        char buf[64] = ""; CFStringGetCString(got, buf, sizeof buf, kCFStringEncodingUTF8); CFRelease(got);
        if (!strncmp(buf, names[i], 6)) return f;
        CFRelease(f);
    }
    return CTFontCreateUIFontForLanguage(kCTFontUIFontUserFixedPitch, size, NULL);
}
static CTFontRef fonts[2]; static float font_size;
static CGContextRef cg;   /* the panel bitmap, flipped so y grows downwards */

static CTLineRef make_line(const char *s, bool bold, float r, float g, float b) {
    CFStringRef str = CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8);
    CGColorRef col = CGColorCreateSRGB(r, g, b, 1);
    CFStringRef keys[] = {kCTFontAttributeName, kCTForegroundColorAttributeName};
    CFTypeRef vals[] = {fonts[bold], col};
    CFDictionaryRef attr = CFDictionaryCreate(NULL, (const void **)keys, (const void **)vals, 2,
                                              &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef as = CFAttributedStringCreate(NULL, str, attr);
    CTLineRef line = CTLineCreateWithAttributedString(as);
    CFRelease(as); CFRelease(attr); CGColorRelease(col); CFRelease(str);
    return line;
}
/* text with its top-left at (x, y); right-aligned at x when right */
static void text(float x, float y, const char *s, bool bold, bool right, float r, float g, float b) {
    CTLineRef line = make_line(s, bold, r, g, b);
    CGFloat asc, desc, lead;
    double w = CTLineGetTypographicBounds(line, &asc, &desc, &lead);
    CGContextSetTextMatrix(cg, CGAffineTransformMakeScale(1, -1));
    CGContextSetTextPosition(cg, right ? x - w : x, y + 1 + asc);
    CTLineDraw(line, cg);
    CFRelease(line);
}

/* ---------------- shapes ---------------- */
static void rect(float x, float y, float w, float h, float r, float g, float b, float a) {
    CGContextSetRGBFillColor(cg, r, g, b, a);
    CGContextFillRect(cg, CGRectMake(x, y, w, h));
}
static void rounded(float x, float y, float w, float h, float rad, float r, float g, float b, float a) {
    CGPathRef p = CGPathCreateWithRoundedRect(CGRectMake(x, y, w, h), rad, rad, NULL);
    CGContextSetRGBFillColor(cg, r, g, b, a);
    CGContextAddPath(cg, p); CGContextFillPath(cg);
    CGPathRelease(p);
}
static void frame_color(float ms, float a) {   /* green up to 120 Hz, yellow to 60 Hz, red beyond */
    if (ms <= 8.4f) CGContextSetRGBStrokeColor(cg, 0.35f, 0.95f, 0.55f, a);
    else if (ms <= 16.8f) CGContextSetRGBStrokeColor(cg, 1.0f, 0.85f, 0.3f, a);
    else CGContextSetRGBStrokeColor(cg, 1.0f, 0.38f, 0.33f, a);
}

/* ---------------- system info (once) ---------------- */
static char chip[64], os[32], refresh[16];
static void sysinfo(void) {
    if (chip[0]) return;
    size_t n = sizeof chip; if (sysctlbyname("machdep.cpu.brand_string", chip, &n, NULL, 0)) strcpy(chip, "Mac");
    char v[32]; n = sizeof v;
    snprintf(os, sizeof os, "macOS %s", sysctlbyname("kern.osproductversion", v, &n, NULL, 0) ? "?" : v);
    const SDL_DisplayMode *dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(main_sdl_window()));
    snprintf(refresh, sizeof refresh, "%.0f Hz", dm ? dm->refresh_rate : 60.0f);
}

/* ---------------- HUD ---------------- */
/* Draws the panel for a ww x wh pixel window; returns the premultiplied RGBA bitmap (top row first)
   and its place in the window. gpu: the GPU's name (on Apple silicon the chip's). */
static uint8_t *bits; static int bits_w, bits_h;
const uint8_t *hud_bitmap(int ww, int wh, const float *hist, int n, int pos, int cap, float avg_ms,
                          int game_w, int game_h, int fbo_w, int fbo_h, const char *pipeline,
                          int *ox, int *oy, int *ow, int *oh) {
    sysinfo();
    /* compact panel in the style of a performance HUD: label left, value right, monospaced */
    float s = wh / 1100.0f; if (s < 1) s = 1;
    float fs = 11.5f * s, row = 16 * s, pad = 10 * s;
    float X = 14 * s, Y = 14 * s, W = 300 * s;
    float gh = 34 * s;
    float H = pad * 2 + row * 13 + 8 * s + gh + 4 * s;
    int bw = (int)ceilf(W) + 2, bh = (int)ceilf(H) + 2;
    if (!cg || bw != bits_w || bh != bits_h || fs != font_size) {
        if (cg) CGContextRelease(cg);
        free(bits);
        bits = calloc((size_t)bw * bh, 4); bits_w = bw; bits_h = bh;
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        cg = CGBitmapContextCreate(bits, bw, bh, 8, (size_t)bw * 4, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
        CGColorSpaceRelease(cs);
        CGContextTranslateCTM(cg, 0, bh); CGContextScaleCTM(cg, 1, -1);
        CGContextSetShouldSmoothFonts(cg, false);
        for (int b = 0; b < 2; b++) { if (fonts[b]) CFRelease(fonts[b]); fonts[b] = mono_font(fs, b); }
        font_size = fs;
    }
    CGContextClearRect(cg, CGRectMake(0, 0, bw, bh));
    float x0 = 1, y0 = 1;   /* the panel inside the bitmap */
    float minv = 1e9f, maxv = 0;
    for (int i = 0; i < n; i++) { float v = hist[(pos - n + i + cap) % cap]; if (v < minv) minv = v; if (v > maxv) maxv = v; }
    if (!n) minv = 0;
    float fps = avg_ms > 0 ? 1000.0f / avg_ms : 0;
    char v[13][64];
    /* system, resolutions, load, then the frame numbers right above the graph */
    const char *lab[13] = {"Device", "OS", "Display", "Pipeline", "Game", "Render", "CPU", "GPU", "RAM", "Power", "FPS", "Frame", "Min/Max"};
    snprintf(v[0], 64, "%s", chip); snprintf(v[1], 64, "%s", os); snprintf(v[2], 64, "%s  %s", chip, refresh);
    snprintf(v[3], 64, "%s", pipeline); snprintf(v[4], 64, "%d x %d", game_w, game_h); snprintf(v[5], 64, "%d x %d", fbo_w, fbo_h);
    snprintf(v[6], 64, "%.0f %%", stat_cpu < 0 ? 0 : stat_cpu); snprintf(v[7], 64, "%.0f %%", stat_gpu < 0 ? 0 : stat_gpu);
    if (stat_cpu_c > 0) snprintf(v[6] + strlen(v[6]), 64 - strlen(v[6]), "  %.0f \u00b0C", stat_cpu_c);
    if (stat_gpu_c > 0) snprintf(v[7] + strlen(v[7]), 64 - strlen(v[7]), "  %.0f \u00b0C", stat_gpu_c);
    snprintf(v[8], 64, "%.0f MB", stat_ram_mb < 0 ? 0 : stat_ram_mb);
    /* power: the game's own CPU energy, and the whole Mac (SMC sensor, or battery drain) */
    if (stat_sys_w >= 0) snprintf(v[9], 64, "game %.1f W  Mac %.1f W", stat_game_w < 0 ? 0 : stat_game_w, stat_sys_w);
    else snprintf(v[9], 64, "game %.1f W", stat_game_w < 0 ? 0 : stat_game_w);
    snprintf(v[10], 64, "%.0f", fps); snprintf(v[11], 64, "%.2f ms", avg_ms); snprintf(v[12], 64, "%.1f / %.1f ms", minv, maxv);
    rounded(x0, y0, W, H, 8 * s, 0.0f, 0.0f, 0.0f, 0.62f);
    float y = y0 + pad;
    for (int i = 0; i < 13; i++) {
        bool hot = i == 10;
        text(x0 + pad, y, lab[i], false, false, 0.62f, 0.64f, 0.68f);
        float r = 1, g = 1, b = 1;
        if (i == 10) { if (fps >= 110) { r = 0.4f; g = 0.95f; b = 0.55f; } else if (fps >= 55) { r = 1; g = 0.85f; b = 0.3f; } else { r = 1; g = 0.4f; b = 0.35f; } }
        text(x0 + W - pad, y, v[i], hot, true, r, g, b);
        y += row;
        if (i == 3 || i == 5 || i == 9) rect(x0 + pad, y + 1 * s, W - 2 * pad, 1 * s, 1, 1, 1, 0.08f);   /* separators */
    }
    y += 6 * s;
    /* frame-time line graph, 0..33 ms, guides at 120 and 60 Hz */
    float gx = x0 + pad, gw = W - 2 * pad, top = 33.3f;
    rect(gx, y, gw, gh, 1, 1, 1, 0.05f);
    const float guides[2] = {8.33f, 16.67f};
    for (int k = 0; k < 2; k++) rect(gx, y + gh - gh * guides[k] / top, gw, 1 * s, 1, 1, 1, 0.14f);
    if (n > 1) {
        CGContextSetLineWidth(cg, 1.5f * s);
        CGContextSetLineCap(cg, kCGLineCapRound);
        for (int i = 1; i < n; i++) {
            float a = hist[(pos - n + i - 1 + cap) % cap], b = hist[(pos - n + i + cap) % cap];
            if (a > top) a = top; if (b > top) b = top;
            frame_color(b, 0.95f);
            CGContextMoveToPoint(cg, gx + gw * (i - 1) / (cap - 1), y + gh - gh * a / top);
            CGContextAddLineToPoint(cg, gx + gw * i / (cap - 1), y + gh - gh * b / top);
            CGContextStrokePath(cg);
        }
    }
    CGContextFlush(cg);
    *ox = (int)(X - x0); *oy = (int)(Y - y0); *ow = bw; *oh = bh;
    return bits;
}
