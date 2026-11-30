# iOS & iPadOS Technical Port Fixes

## 1. Dynamic 4 GB Guest Address Space (`recomp/include/cpu.h`, `runtime/main.c`)
- **Problem:** Fixed macOS address `0x600000000000` exceeds the iOS user-space virtual address range without special entitlements.
- **Fix:** Converted `MEM` from a compile-time constant to a global pointer (`extern uint8_t *MEM`) initialized via `mmap(NULL, (1ull << 32) + 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0)`.

## 2. APFS Case-Sensitivity & Read-Only App Bundle Redirection (`runtime/main.c`)
- **Problem:** iOS APFS is case-sensitive (`NFS5.dll` vs `nfs5.dll`), and the `.app` bundle is read-only at runtime (`fe_out.txt`, `nfspu_registry.reg`, `SaveData/`).
- **Fix:** Added `ios_lower_path()` across `host_path()` and `load_pe()`, normalized bundled assets to lowercase during packaging, and redirected writable runtime files and `SaveData/` to `~/Documents/NFS Porsche/`.

## 3. Native Apple Metal & SDL3 iOS Integration (`runtime/glide.c`, `runtime/metal.m`, `runtime/user32.c`)
- **Fix:** Forced `renderer_metal()` on `TARGET_OS_IPHONE`, replaced desktop OpenGL/IOKit dependencies with lightweight stubs, enabled `SDL_WINDOW_FULLSCREEN`, and connected `SDL_EVENT_KEY_DOWN` (filtering repeats) for native iPad/iPhone keyboard input.

## 4. CoreText Liquid Glass Touch Controls & Layout Editor (`runtime/touch_ios.c`)
- **Fix:** Implemented multi-touch on-screen driving controls (`<`, `>`, `GAS`, `BRK`, `HB`, `S+`, `S-`, `CAM`, `II`) rendered with SDF rounded glass capsules and Apple `CoreText` typography, plus an interactive drag-and-resize editor persisted to `touch_layout.cfg`.
