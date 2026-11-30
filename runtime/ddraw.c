/* DirectDraw (DDRAW.dll): only what the game uses outside THRASH. Unlisted methods abort with their name. */
#include "rt.h"
#define K(name) static uint32_t name(CPU *c, const uint32_t *a)

static uint32_t vt_dd;
K(AddRef) { return 1; }
K(Release) { return 0; }
K(QI) { wr32(a[2], 0); return E_NOINTERFACE; }
K(OK) { return COM_OK; }
K(GetDisplayMode) {   /* DDSURFACEDESC: 640x480x32 */
    uint32_t p = a[1];
    memset(MEM + p + 4, 0, rd32(p) > 4 ? rd32(p) - 4 : 104);
    wr32(p + 4, 0x1006); wr32(p + 8, 480); wr32(p + 12, 640); wr32(p + 16, 640 * 4);
    wr32(p + 72, 32); wr32(p + 76, 0x40); wr32(p + 84, 32);
    wr32(p + 88, 0xff0000); wr32(p + 92, 0xff00); wr32(p + 96, 0xff);
    return COM_OK;
}
K(GetCaps) {   /* DDCAPS: report 64 MB video memory */
    for (int k = 1; k < 3; k++) if (a[k]) {
        uint32_t p = a[k], n = rd32(p);
        memset(MEM + p + 4, 0, n > 4 ? n - 4 : 0);
        if (n > 64) { wr32(p + 60, 64u << 20); wr32(p + 64, 64u << 20); }
    }
    return COM_OK;
}

static const ComM DD[] = {
    {"QueryInterface", QI, 3}, {"AddRef", AddRef, 1}, {"Release", Release, 1}, {"Compact", OK, 1},
    {"CreateClipper", NULL, 4}, {"CreatePalette", NULL, 5}, {"CreateSurface", NULL, 4},
    {"DuplicateSurface", NULL, 3}, {"EnumDisplayModes", NULL, 5}, {"EnumSurfaces", NULL, 5},
    {"FlipToGDISurface", OK, 1}, {"GetCaps", GetCaps, 3}, {"GetDisplayMode", GetDisplayMode, 2}, {"GetFourCCCodes", NULL, 3},
    {"GetGDISurface", NULL, 2}, {"GetMonitorFrequency", NULL, 2}, {"GetScanLine", NULL, 2},
    {"GetVerticalBlankStatus", NULL, 2}, {"Initialize", OK, 2}, {"RestoreDisplayMode", OK, 1},
    {"SetCooperativeLevel", OK, 3}, {"SetDisplayMode", OK, 4}, {"WaitForVerticalBlank", OK, 3},
};

K(DirectDrawEnumerateA) {   /* (callback, ctx): one display, the primary */
    uint32_t desc = host_strdup("Primary Display Driver"), name = host_strdup("display");
    uint32_t args[4] = {0, desc, name, a[1]};
    call_guest(c, a[0], 4, args);
    return COM_OK;
}
K(DirectDrawCreate) {   /* (guid, lplpDD, outer) */
    if (!vt_dd) vt_dd = com_vtbl("IDirectDraw", DD, 23);
    wr32(a[1], com_new(vt_dd, NULL));
    return COM_OK;
}
static const Import T[] = {
    {"ddraw", "DirectDrawEnumerateA", DirectDrawEnumerateA, 2, false},
    {"ddraw", "DirectDrawCreate", DirectDrawCreate, 3, false},
};
void ddraw_init(void) { register_imports(T, 2); }
