#include "rbackend.h"
#include <stdbool.h>
void gl_init(void) {}
bool present_vsync(void) { return true; }
bool present_lock60_now(void) { return true; }
void present_count_fps(void) {}
bool shot_due(void) { return false; }
void shot_write(const char *p, const uint8_t *rgba, int w, int h) { (void)p;(void)rgba;(void)w;(void)h; }
bool hud_on = false;
bool lock60 = true;
void hud_update(float dt) { (void)dt; }
const uint8_t *hud_panel(int ww, int wh, int gw, int gh, int tw, int th, const char *b, int *hx, int *hy, int *hw, int *hh) {
    (void)ww;(void)wh;(void)gw;(void)gh;(void)tw;(void)th;(void)b;(void)hx;(void)hy;(void)hw;(void)hh;
    return 0;
}
const RbBackend RB_GL = {"OpenGL-Stub"};
