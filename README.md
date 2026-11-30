# Need for Speed: Porsche Unleashed — iOS & iPadOS Port

An **iOS and iPadOS fork** of [RazoBoyOne/nfs-pu-port](https://github.com), bringing static x86 recompilation of *Need for Speed: Porsche Unleashed* (PC / Win32) natively to **iPhone and iPad** (A12 Bionic and newer) via **Apple Metal** and **SDL3**.

## Architecture & Rendering Pipeline

```text
Win32 x86 (Porsche.exe + nfs5.exe + voodoo2z.dll)
  ──► Static Recompilation (ARM64 C)
  ──► Win32 / DirectInput / DirectSound HLE Runtime
  ──► Glide 3x ──► Native Apple Metal Backend (iOS / iPadOS)
  ──► CoreText Liquid Glass Touch Controls & Layout Editor
```

## Key Features on iOS & iPadOS

- **Native ARM64 & Apple Metal:** Runs on iPhone and iPad (A12+ and M-series) at full Retina resolution with 60 FPS pacing.
- **Liquid Glass Touch Controls & Layout Editor:** Anti-aliased CoreText buttons (`<`, `>`, `GAS`, `BRK`, `HB`, `S+`, `S-`, `CAM`, `II`), top-bar `PAD` toggle, native iOS keyboard trigger (`KB`), and a live **Drag & Resize** editor saved to `Documents/NFS Porsche/touch_layout.cfg`.
- **Dual IPA Packaging (Full & Lite):** Supports both a self-contained **Full IPA** (~200 MB) and a lightweight **Lite IPA** (~12 MB) that loads assets from the Apple **Files** app (`On My iPad / iPhone -> NFS: PU -> game`).

## Documentation

- [Building from Source (BUILD.md)](BUILD.md) — Step-by-step setup from scratch using `gh`, Python, SDL3, and Xcode Command Line Tools.
- [Technical Port Fixes (IOS_PORT_FIXES.md)](IOS_PORT_FIXES.md) — Dynamic 4 GB memory base, APFS case-insensitive handling, read-only bundle redirection, and CoreText UI.
- [Player & Sideloading Guide (USER_GUIDE.md)](USER_GUIDE.md) — Installation via LiveContainer, SideStore, AltStore, Feather, or TrollStore, plus touch controls guide.

## Credits & Acknowledgements

This repository is a fork dedicated to bringing the game to iOS and iPadOS, building directly on the work of:

- **[RazoBoyOne/nfs-pu-port](https://github.com)** — Creator of the original macOS Apple Silicon port, x86-to-C static recompiler, Win32/DirectInput/DirectSound runtime, and native Metal Glide backend.
- **[libsdl-org/SDL](https://github.com) (SDL3)** — Cross-platform windowing, audio, gamepad, and multi-touch input layer.
- **Verok** — Modern PC compatibility patches referenced by the upstream recompiler.
- **Electronic Arts / Eden Studios** — Original creators of *Need for Speed: Porsche Unleashed* (2000).

## Legal Notice

This repository contains no copyrighted game assets (`Porsche.exe`, `nfs5.exe`, `NFS5.dll`, `.crp`, `.fsh`, `.mad`, `.viv`). You must provide your own legally owned PC copy of *Need for Speed: Porsche Unleashed*.
