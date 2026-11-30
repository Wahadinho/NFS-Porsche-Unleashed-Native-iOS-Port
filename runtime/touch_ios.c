#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include "touch_ios.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

bool glide_in_race(void);
static int pad_mode = -1;
static bool edit_mode = false;
static int sel_btn = 0;
static bool is_pad_active(void) { return edit_mode || (pad_mode >= 0 ? (pad_mode == 1) : glide_in_race()); }

enum {
    BTN_LEFT = 0, BTN_RIGHT, BTN_BRAKE, BTN_GAS, BTN_HANDBRAKE,
    BTN_SHIFT_UP, BTN_SHIFT_DN, BTN_PAUSE, BTN_CAM, BTN_EDIT, BTN_KB, BTN_TOGGLE, BTN_COUNT
};

typedef struct {
    float x, y, w, h;
    SDL_Scancode sc1, sc2;
    const char *label;
    bool pressed;
    bool menu_vis;
} TouchBtn;

static const TouchBtn default_btns[BTN_COUNT] = {
    {0.025f, 0.77f, 0.085f, 0.14f, SDL_SCANCODE_LEFT,   SDL_SCANCODE_UNKNOWN, "<",    false, false},
    {0.122f, 0.77f, 0.085f, 0.14f, SDL_SCANCODE_RIGHT,  SDL_SCANCODE_UNKNOWN, ">",    false, false},
    {0.735f, 0.78f, 0.095f, 0.14f, SDL_SCANCODE_DOWN,   SDL_SCANCODE_UNKNOWN, "BRK",  false, false},
    {0.845f, 0.71f, 0.115f, 0.21f, SDL_SCANCODE_UP,     SDL_SCANCODE_UNKNOWN, "GAS",  false, false},
    {0.865f, 0.55f, 0.095f, 0.12f, SDL_SCANCODE_SPACE,  SDL_SCANCODE_UNKNOWN, "HB",   false, false},
    {0.865f, 0.27f, 0.095f, 0.11f, SDL_SCANCODE_A,      SDL_SCANCODE_LSHIFT,  "S+",   false, false},
    {0.865f, 0.40f, 0.095f, 0.11f, SDL_SCANCODE_Z,      SDL_SCANCODE_LCTRL,   "S-",   false, false},
    {0.020f, 0.19f, 0.065f, 0.075f,SDL_SCANCODE_ESCAPE, SDL_SCANCODE_UNKNOWN, "II",   false, true},
    {0.610f, 0.025f,0.070f, 0.070f,SDL_SCANCODE_C,      SDL_SCANCODE_UNKNOWN, "CAM",  false, false},
    {0.690f, 0.025f,0.070f, 0.070f,SDL_SCANCODE_UNKNOWN,SDL_SCANCODE_UNKNOWN, "EDIT", false, false},
    {0.320f, 0.025f,0.070f, 0.070f,SDL_SCANCODE_UNKNOWN,SDL_SCANCODE_UNKNOWN, "KB",   false, true},
    {0.240f, 0.025f,0.070f, 0.070f,SDL_SCANCODE_UNKNOWN,SDL_SCANCODE_UNKNOWN, "PAD",  false, true},
};

static TouchBtn btns[BTN_COUNT];
static bool btns_inited = false;

static void layout_path(char *out, size_t n) {
    const char *h = getenv("HOME");
    snprintf(out, n, "%s/Documents/NFS Porsche/touch_layout.cfg", h ? h : "/tmp");
}

static void save_layout(void) {
    char p[1024]; layout_path(p, sizeof p);
    FILE *f = fopen(p, "w");
    if (!f) return;
    for (int i = 0; i < BTN_COUNT; i++)
        fprintf(f, "%d %.5f %.5f %.5f %.5f\n", i, btns[i].x, btns[i].y, btns[i].w, btns[i].h);
    fclose(f);
}

static void init_btns(void) {
    if (btns_inited) return;
    btns_inited = true;
    memcpy(btns, default_btns, sizeof btns);
    char p[1024]; layout_path(p, sizeof p);
    FILE *f = fopen(p, "r");
    if (!f) return;
    int idx; float x, y, w, h;
    while (fscanf(f, "%d %f %f %f %f", &idx, &x, &y, &w, &h) == 5) {
        if (idx >= 0 && idx < BTN_COUNT && w >= 0.03f && w <= 0.45f && h >= 0.03f && h <= 0.45f) {
            btns[idx].x = x; btns[idx].y = y; btns[idx].w = w; btns[idx].h = h;
        }
    }
    fclose(f);
}

typedef struct { bool active; int64_t id; float x, y, lx, ly; } FingerSlot;
static FingerSlot fingers[12];
static int drag_btn = -1;

static bool in_box(int b, float x, float y) {
    return x >= btns[b].x && x <= btns[b].x + btns[b].w &&
           y >= btns[b].y && y <= btns[b].y + btns[b].h;
}

static bool in_rect(float rx, float ry, float rw, float rh, float x, float y) {
    return x >= rx && x <= rx + rw && y >= ry && y <= ry + rh;
}

static void release_all_keys(void) {
    for (int b = 0; b < BTN_COUNT; b++) {
        if (btns[b].pressed) {
            btns[b].pressed = false;
            if (btns[b].sc1 != SDL_SCANCODE_UNKNOWN) ios_send_scancode(btns[b].sc1, false);
            if (btns[b].sc2 != SDL_SCANCODE_UNKNOWN) ios_send_scancode(btns[b].sc2, false);
        }
    }
}

static void update_buttons(void) {
    if (edit_mode) { release_all_keys(); return; }
    bool active = is_pad_active();
    for (int b = 0; b < BTN_EDIT; b++) {
        bool vis = active || btns[b].menu_vis;
        bool hit = false;
        if (vis) {
            for (int f = 0; f < 12; f++) {
                if (!fingers[f].active) continue;
                if (in_box(b, fingers[f].x, fingers[f].y)) { hit = true; break; }
            }
        }
        if (btns[b].pressed != hit) {
            btns[b].pressed = hit;
            if (btns[b].sc1 != SDL_SCANCODE_UNKNOWN) ios_send_scancode(btns[b].sc1, hit);
            if (btns[b].sc2 != SDL_SCANCODE_UNKNOWN) ios_send_scancode(btns[b].sc2, hit);
        }
    }
}

static void scale_btn(int b, float factor) {
    if (b < 0 || b >= BTN_COUNT) return;
    float cx = btns[b].x + 0.5f * btns[b].w;
    float cy = btns[b].y + 0.5f * btns[b].h;
    float nw = btns[b].w * factor, nh = btns[b].h * factor;
    if (nw < 0.04f) nw = 0.04f; if (nw > 0.35f) nw = 0.35f;
    if (nh < 0.04f) nh = 0.04f; if (nh > 0.35f) nh = 0.35f;
    btns[b].w = nw; btns[b].h = nh;
    btns[b].x = cx - 0.5f * nw; btns[b].y = cy - 0.5f * nh;
}

bool touch_ios_handle_event(const SDL_Event *e, int win_w, int win_h,
                            void (*mouse_pos_fn)(float, float),
                            void (*mouse_btn_fn)(bool, float, float)) {
    init_btns();
    float nx = 0, ny = 0; int64_t pid = 0; int st = 0;
    if (e->type == SDL_EVENT_FINGER_DOWN || e->type == SDL_EVENT_FINGER_MOTION || e->type == SDL_EVENT_FINGER_UP) {
        nx = e->tfinger.x; ny = e->tfinger.y; pid = (int64_t)e->tfinger.fingerID + 100;
        st = (e->type == SDL_EVENT_FINGER_DOWN) ? 1 : (e->type == SDL_EVENT_FINGER_MOTION ? 2 : 3);
    } else if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN || e->type == SDL_EVENT_MOUSE_BUTTON_UP) {
        if (e->button.which == SDL_TOUCH_MOUSEID) return true;
        nx = e->button.x / (float)(win_w > 0 ? win_w : 1); ny = e->button.y / (float)(win_h > 0 ? win_h : 1);
        pid = 1; st = (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN) ? 1 : 3;
    } else if (e->type == SDL_EVENT_MOUSE_MOTION) {
        if (e->motion.which == SDL_TOUCH_MOUSEID) return true;
        nx = e->motion.x / (float)(win_w > 0 ? win_w : 1); ny = e->motion.y / (float)(win_h > 0 ? win_h : 1);
        pid = 1; st = 2;
    } else return false;

    if (st == 1 && !edit_mode && !is_pad_active() && in_box(BTN_KB, nx, ny)) {
        SDL_Window **ws = SDL_GetWindows(NULL);
        if (ws && ws[0]) {
            if (SDL_TextInputActive(ws[0])) { SDL_StopTextInput(ws[0]); btns[BTN_KB].pressed = false; }
            else { SDL_StartTextInput(ws[0]); btns[BTN_KB].pressed = true; }
        }
        if (ws) SDL_free(ws);
        return true;
    }
    if (st == 1 && !edit_mode && in_box(BTN_TOGGLE, nx, ny)) {
        pad_mode = is_pad_active() ? 0 : 1;
        btns[BTN_TOGGLE].pressed = true;
        update_buttons();
        return true;
    }
    if (st == 1 && is_pad_active() && in_box(BTN_EDIT, nx, ny)) {
        edit_mode = !edit_mode;
        drag_btn = -1;
        if (!edit_mode) save_layout();
        update_buttons();
        return true;
    }
    if (st == 3) { btns[BTN_TOGGLE].pressed = false; btns[BTN_EDIT].pressed = false; }

    if (edit_mode) {
        /* Top toolbar in edit mode: [-] [+] [RST] [DONE] */
        if (st == 1) {
            if (in_rect(0.30f, 0.025f, 0.075f, 0.070f, nx, ny)) { scale_btn(sel_btn, 0.88f); return true; }
            if (in_rect(0.385f,0.025f, 0.075f, 0.070f, nx, ny)) { scale_btn(sel_btn, 1.13f); return true; }
            if (in_rect(0.475f,0.025f, 0.085f, 0.070f, nx, ny)) { memcpy(btns, default_btns, sizeof btns); return true; }
            if (in_rect(0.575f,0.025f, 0.095f, 0.070f, nx, ny)) { edit_mode = false; drag_btn = -1; save_layout(); return true; }
            for (int b = 0; b < BTN_COUNT; b++) {
                if (in_box(b, nx, ny)) { sel_btn = b; drag_btn = b; break; }
            }
        } else if (st == 2 && drag_btn >= 0) {
            for (int i = 0; i < 12; i++) if (fingers[i].active && fingers[i].id == pid) {
                btns[drag_btn].x += (nx - fingers[i].x);
                btns[drag_btn].y += (ny - fingers[i].y);
                if (btns[drag_btn].x < 0.0f) btns[drag_btn].x = 0.0f;
                if (btns[drag_btn].y < 0.0f) btns[drag_btn].y = 0.0f;
                if (btns[drag_btn].x + btns[drag_btn].w > 1.0f) btns[drag_btn].x = 1.0f - btns[drag_btn].w;
                if (btns[drag_btn].y + btns[drag_btn].h > 1.0f) btns[drag_btn].y = 1.0f - btns[drag_btn].h;
                break;
            }
        } else if (st == 3) { drag_btn = -1; }
    }

    if (st == 1) {
        for (int i = 0; i < 12; i++) if (!fingers[i].active) { fingers[i] = (FingerSlot){true, pid, nx, ny, nx, ny}; break; }
    } else if (st == 2) {
        for (int i = 0; i < 12; i++) if (fingers[i].active && fingers[i].id == pid) { fingers[i].x = nx; fingers[i].y = ny; break; }
    } else {
        for (int i = 0; i < 12; i++) if (fingers[i].active && fingers[i].id == pid) { fingers[i].active = false; break; }
    }

    if (edit_mode) return true;
    update_buttons();
    if (is_pad_active()) return true;
    for (int b = 0; b < BTN_COUNT; b++) if (btns[b].menu_vis && in_box(b, nx, ny)) return true;

    float sx = nx * (float)win_w, sy = ny * (float)win_h;
    if (st == 1) { mouse_pos_fn(sx, sy); mouse_btn_fn(true, sx, sy); }
    else if (st == 2) mouse_pos_fn(sx, sy);
    else { mouse_pos_fn(sx, sy); mouse_btn_fn(false, sx, sy); }
    return true;
}

static float sd_round_box(float px, float py, float cx, float cy, float hx, float hy, float r) {
    float qx = fabsf(px - cx) - (hx - r), qy = fabsf(py - cy) - (hy - r);
    float ox = qx > 0.0f ? qx : 0.0f, oy = qy > 0.0f ? qy : 0.0f;
    float inside = (qx > qy ? qx : qy); if (inside > 0.0f) inside = 0.0f;
    return sqrtf(ox * ox + oy * oy) + inside - r;
}

static void draw_cg_label(uint8_t *buf, int rw, int rh, float cx, float cy, float hx, float hy, const char *lbl) {
    if (!lbl || !*lbl) return;
    int bw = (int)(hx * 2.0f), bh = (int)(hy * 2.0f);
    if (bw < 8 || bh < 8) return;
    uint8_t *tmp = calloc((size_t)bw * bh * 4, 1);
    if (!tmp) return;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(tmp, bw, bh, 8, bw * 4, cs, kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(cs);
    if (ctx) {
        float fsize = fminf(bh * 0.44f, (bw * 0.78f) / (float)strlen(lbl));
        if (fsize < 9.0f) fsize = 9.0f;
        CTFontRef font = CTFontCreateWithName(CFSTR("HelveticaNeue-Medium"), fsize, NULL);
        CFStringRef str = CFStringCreateWithCString(kCFAllocatorDefault, lbl, kCFStringEncodingUTF8);
        const void *keys[2] = { kCTFontAttributeName, kCTForegroundColorFromContextAttributeName };
        const void *vals[2] = { font, kCFBooleanTrue };
        CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFAttributedStringRef attrStr = CFAttributedStringCreate(kCFAllocatorDefault, str, attrs);
        CTLineRef line = CTLineCreateWithAttributedString(attrStr);
        CGRect bounds = CTLineGetBoundsWithOptions(line, 0);
        CGContextSetRGBFillColor(ctx, 0.97f, 0.98f, 1.0f, 0.96f);
        CGContextSetTextPosition(ctx, (bw - bounds.size.width) * 0.5f - bounds.origin.x, (bh - (bounds.size.height)) * 0.5f - bounds.origin.y);
        CTLineDraw(line, ctx);
        CFRelease(line); CFRelease(attrStr); CFRelease(attrs); CFRelease(str); CFRelease(font);
        CGContextRelease(ctx);

        int ox = (int)(cx - hx), oy = (int)(cy - hy);
        for (int y = 0; y < bh; y++) {
            int dy = oy + y; if (dy < 0 || dy >= rh) continue;
            for (int x = 0; x < bw; x++) {
                int dx = ox + x; if (dx < 0 || dx >= rw) continue;
                int si = (y * bw + x) * 4;
                uint8_t sa = tmp[si + 3];
                if (!sa) continue;
                int di = (dy * rw + dx) * 4;
                float a = sa / 255.0f, inv = 1.0f - a;
                buf[di]     = (uint8_t)(tmp[si]     + buf[di]     * inv);
                buf[di + 1] = (uint8_t)(tmp[si + 1] + buf[di + 1] * inv);
                buf[di + 2] = (uint8_t)(tmp[si + 2] + buf[di + 2] * inv);
                buf[di + 3] = (uint8_t)(sa + buf[di + 3] * inv);
            }
        }
    }
    free(tmp);
}

static void draw_glass_pill(uint8_t *buf, int rw, int rh, float nx, float ny, float nw, float nh, const char *lbl, bool lit, bool selected) {
    float x0 = nx * rw, y0 = ny * rh, x1 = (nx + nw) * rw, y1 = (ny + nh) * rh;
    float cx = 0.5f * (x0 + x1), cy = 0.5f * (y0 + y1), hx = 0.5f * (x1 - x0), hy = 0.5f * (y1 - y0);
    float rad = fminf(hx, hy) * 0.45f;
    int ix0 = (int)x0 - 2, iy0 = (int)y0 - 2, ix1 = (int)x1 + 3, iy1 = (int)y1 + 3;
    if (ix0 < 0) ix0 = 0; if (iy0 < 0) iy0 = 0; if (ix1 > rw) ix1 = rw; if (iy1 > rh) iy1 = rh;
    for (int y = iy0; y < iy1; y++) {
        float vg = 1.0f - ((float)y - y0) / (y1 - y0 + 1.0f);
        if (vg < 0.0f) vg = 0.0f; if (vg > 1.0f) vg = 1.0f;
        for (int x = ix0; x < ix1; x++) {
            float d = sd_round_box((float)x + 0.5f, (float)y + 0.5f, cx, cy, hx, hy, rad);
            if (d > 1.5f) continue;
            float cov = 1.0f - (d + 0.5f) / 1.5f; if (cov < 0.0f) cov = 0.0f; if (cov > 1.0f) cov = 1.0f;
            float rim = (d > -1.6f) ? 1.0f : 0.0f, sheen = powf(vg, 2.5f);
            float a = ((rim > 0.0f) ? (lit || selected ? 0.90f : 0.58f) : ((lit ? 0.45f : 0.20f) + sheen * 0.14f)) * cov;
            float r_c = selected ? 110.0f : ((rim > 0.0f) ? (228.0f + 27.0f * vg) : (lit ? 195.0f : 28.0f + 145.0f * sheen));
            float g_c = selected ? 210.0f : r_c;
            float b_c = selected ? 255.0f : (r_c + (rim > 0.0f ? 8.0f : 4.0f));
            int idx = (y * rw + x) * 4;
            buf[idx] = (uint8_t)(r_c * a); buf[idx+1] = (uint8_t)(g_c * a); buf[idx+2] = (uint8_t)(b_c * a); buf[idx+3] = (uint8_t)(a * 255.0f);
        }
    }
    draw_cg_label(buf, rw, rh, cx, cy, hx, hy, lbl);
}

const uint8_t *touch_ios_overlay(int ww, int wh, int *tex_w, int *tex_h) {
    init_btns();
    if (ww <= 0 || wh <= 0) return NULL;
    int rw = ww / 2, rh = wh / 2;
    if (rw < 320 || rh < 200) return NULL;
    static uint8_t *buf = NULL; static int cap = 0;
    if (rw * rh * 4 > cap) { free(buf); cap = rw * rh * 4; buf = malloc(cap); }
    memset(buf, 0, rw * rh * 4);
    bool active = is_pad_active();
    for (int b = 0; b < BTN_COUNT; b++) {
        if (!active && !btns[b].menu_vis) continue;
        if (active && b == BTN_KB) continue;
        bool lit = btns[b].pressed || (b == BTN_TOGGLE && active) || (b == BTN_EDIT && edit_mode);
        draw_glass_pill(buf, rw, rh, btns[b].x, btns[b].y, btns[b].w, btns[b].h,
                        btns[b].label, lit, edit_mode && sel_btn == b);
    }
    if (edit_mode) {
        draw_glass_pill(buf, rw, rh, 0.30f,  0.025f, 0.075f, 0.070f, "-",    false, false);
        draw_glass_pill(buf, rw, rh, 0.385f, 0.025f, 0.075f, 0.070f, "+",    false, false);
        draw_glass_pill(buf, rw, rh, 0.475f, 0.025f, 0.085f, 0.070f, "RST",  false, false);
        draw_glass_pill(buf, rw, rh, 0.575f, 0.025f, 0.095f, 0.070f, "DONE", true,  false);
    }
    *tex_w = rw; *tex_h = rh;
    return buf;
}
