
with open("runtime/glide.c", "r") as f:
    gc = f.read()
if "#include <TargetConditionals.h>" not in gc:
    gc = "#include <TargetConditionals.h>\n" + gc
gc = gc.replace(
    "bool renderer_metal(void) {",
    "bool renderer_metal(void) {\n#if TARGET_OS_IPHONE\n    return true;\n#endif"
)
with open("runtime/glide.c", "w") as f:
    f.write(gc)

with open("runtime/stats.c", "r") as f:
    sc = f.read()
if "#include <TargetConditionals.h>" not in sc:
    sc = "#include <TargetConditionals.h>\n" + sc
sc = sc.replace("#include <IOKit/IOKitLib.h>", "#if !TARGET_OS_IPHONE\n#include <IOKit/IOKitLib.h>\n#endif")
sc = sc.replace("#include <libproc.h>", "#if !TARGET_OS_IPHONE\n#include <libproc.h>\n#endif")
sc = sc.replace("static io_connect_t smc;", "#if !TARGET_OS_IPHONE\nstatic io_connect_t smc;")
sc = sc.replace("static void *stats_thread", "#else\nstatic bool smc_read(const char *k, float *out) { (void)k; (void)out; return false; }\n#endif\nstatic void *stats_thread")
with open("runtime/stats.c", "w") as f:
    f.write(sc)

with open("runtime/main.c", "r") as f:
    mc = f.read()
if "#include <TargetConditionals.h>" not in mc:
    mc = "#include <TargetConditionals.h>\n#if TARGET_OS_IPHONE\n#include <SDL3/SDL_main.h>\n#include <dirent.h>\n#endif\n" + mc

ios_save_helper = """
#if TARGET_OS_IPHONE
static void ios_copy_dir(const char *src, const char *dst) {
    mkdir(dst, 0755);
    DIR *d = opendir(src);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        char sp, dp;
        snprintf(sp, sizeof sp, "%s/%s", src, ent->d_name);
        snprintf(dp, sizeof dp, "%s/%s", dst, ent->d_name);
        struct stat st;
        if (!stat(sp, &st) && S_ISDIR(st.st_mode)) ios_copy_dir(sp, dp);
        else {
            FILE *in = fopen(sp, "rb"), *out = fopen(dp, "wb");
            if (in && out) {
                char buf; size_t n;
                while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
            }
            if (in) fclose(in); if (out) fclose(out);
        }
    }
    closedir(d);
}
#endif
int main(int argc, char **argv) {
"""
mc = mc.replace("int main(int argc, char **argv) {", ios_save_helper, 1)

old_bundle_check = """    if (!dir) {
        static char d;
        _NSGetExecutablePath(exe, &sz);
        snprintf(d, sizeof d, "%s/../Resources/game", dirname(exe));
        dir = d;
    }"""
new_bundle_check = """    if (!dir) {
        static char d;
        _NSGetExecutablePath(exe, &sz);
#if TARGET_OS_IPHONE
        snprintf(d, sizeof d, "%s/game", dirname(exe));
#else
        snprintf(d, sizeof d, "%s/../Resources/game", dirname(exe));
#endif
        dir = d;
    }"""
mc = mc.replace(old_bundle_check, new_bundle_check)

old_save_block = """        else if (strstr(GAME_DIR, ".app/Contents/Resources/") && getenv("HOME"))
            snprintf(USER_DIR, sizeof USER_DIR, "%s/Library/Application Support/NFS Porsche", getenv("HOME"));
        if (USER_DIR) {
            char sd; snprintf(sd, sizeof sd, "%s/SaveData", USER_DIR);
            struct stat st;
            if (stat(sd, &st)) {
                char cmd;
                snprintf(cmd, sizeof cmd, "mkdir -p '%s' && cp -R '%s/SaveData' '%s/'", USER_DIR, GAME_DIR, USER_DIR);
                if (system(cmd)) fatal("Cannot create the save folder %s", sd);
            }
            snprintf(SAVE_DIR, sizeof SAVE_DIR, "%s", sd);
        }"""
new_save_block = """#if TARGET_OS_IPHONE
        else if (getenv("HOME"))
            snprintf(USER_DIR, sizeof USER_DIR, "%s/Documents/NFS Porsche", getenv("HOME"));
#else
        else if (strstr(GAME_DIR, ".app/Contents/Resources/") && getenv("HOME"))
            snprintf(USER_DIR, sizeof USER_DIR, "%s/Library/Application Support/NFS Porsche", getenv("HOME"));
#endif
        if (USER_DIR) {
            char sd; snprintf(sd, sizeof sd, "%s/SaveData", USER_DIR);
            struct stat st;
            if (stat(sd, &st)) {
#if TARGET_OS_IPHONE
                mkdir(USER_DIR, 0755);
                char src_sd; snprintf(src_sd, sizeof src_sd, "%s/SaveData", GAME_DIR);
                ios_copy_dir(src_sd, sd);
#else
                char cmd;
                snprintf(cmd, sizeof cmd, "mkdir -p '%s' && cp -R '%s/SaveData' '%s/'", USER_DIR, GAME_DIR, USER_DIR);
                if (system(cmd)) fatal("Cannot create the save folder %s", sd);
#endif
            }
            snprintf(SAVE_DIR, sizeof SAVE_DIR, "%s", sd);
        }"""
mc = mc.replace(old_save_block, new_save_block)
with open("runtime/main.c", "w") as f:
    f.write(mc)

with open("runtime/user32.c", "r") as f:
    uc = f.read()
if '#include "touch_ios.h"' not in uc:
    uc = '#include <TargetConditionals.h>\n#include "touch_ios.h"\n' + uc

touch_bridge = """
#if TARGET_OS_IPHONE
static void ios_mouse_btn(bool down, float x, float y) {
    mouse_btn = down;
    vk_down = down;
    mouse_pos(x, y);
    if (nwins) post(wins.hwnd, down ? WM_LBUTTONDOWN : WM_LBUTTONUP, mk_state(), (mouse_y << 16) | (mouse_x & 0xffff));
}
#endif
void host_event_loop(void) {
"""
uc = uc.replace("void host_event_loop(void) {", touch_bridge, 1)

finger_case = """        do {
#if TARGET_OS_IPHONE
            if (e.type == SDL_EVENT_FINGER_DOWN || e.type == SDL_EVENT_FINGER_MOTION || e.type == SDL_EVENT_FINGER_UP) {
                int ww = 1024, wh = 768;
                if (nwins && wins.sdl) SDL_GetWindowSize(wins.sdl, &ww, &wh);
                if (touch_ios_handle_event(&e, ww, wh, mouse_pos, ios_mouse_btn)) continue;
            }
#endif
            switch (e.type) {"""
uc = uc.replace("        do {\n            switch (e.type) {", finger_case, 1)
with open("runtime/user32.c", "w") as f:
    f.write(uc)

with open("runtime/metal.m", "r") as f:
    mm = f.read()
if '#include "touch_ios.h"' not in mm:
    mm = '#include <TargetConditionals.h>\n#include "touch_ios.h"\n' + mm

touch_draw = """            int hx, hy, hw, hh;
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
            int tw = 0, th = 0;
            const uint8_t *tp = touch_ios_overlay(ww, wh, &tw, &th);
            if (tp && tw > 0 && th > 0) {
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:tw height:th mipmapped:NO];
                td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageShaderRead;
                id<MTLTexture> tt = [dev newTextureWithDescriptor:td];
                [tt replaceRegion:MTLRegionMake2D(0, 0, tw, th) mipmapLevel:0 withBytes:tp bytesPerRow:(NSUInteger)tw * 4];
                [e setRenderPipelineState:ps_hud];
                [e setFragmentTexture:tt atIndex:0];
                [e setFragmentSamplerState:sampler_linear_clamp() atIndex:0];
                quad(0, 0, ww, wh, 0, 0, 1, 1, ww, wh);
            }
#endif"""
old_hud_block = """            int hx, hy, hw, hh;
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
            }"""
assert old_hud_block in mm, "HUD block not found in metal.m"
mm = mm.replace(old_hud_block, touch_draw, 1)
with open("runtime/metal.m", "w") as f:
    f.write(mm)

print("All iOS runtime patches applied cleanly!")
