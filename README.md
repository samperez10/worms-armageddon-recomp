# Worms Armageddon (Android ARM64 Static Recompilation)

Static x86-to-C recompilation and native **Android ARM64 (`arm64-v8a`)** port of **Worms Armageddon v3.8.1 (GOG)**.

## Highlights
- **100% Static Recompilation:** All `13,130` functions (`673,645` x86 instructions) lifted to C with `550/550` SIMD sites verified bit-exact against Unicorn.
- **Zero Quality Loss:** Exact original `640×480` frontend and `800×600` (plus `1024×576` / `1280×720` widescreen) OpenGL software palette rendering, and **100% lossless FLAC** audio streaming decoded on the fly via `miniaudio`.
- **Full Touch Controls:**
  - **Menus:** Direct tap/drag/double-tap, two-finger right-click, auto-IME soft keyboard for team/worm/scheme inputs, and native Android Back gesture support.
  - **In-Match HUD (auto-appears during battles):** Independent multi-touch Walk/Aim D-Pad, hold-to-charge **FIRE**, **JUMP** (double-tap for high jump), **FLIP** (backflip), **WPN** (weapon panel toggle + direct tap selection), **WORM** switch (`Tab`), **FUSE** timer (`1s–5s`), **TAP/PAN** camera toggle (plus two-finger drag camera pan), and **MENU** (`Esc`).
- **Zero-Extraction Packaging:** Streams retail assets directly from the APK via `AAssetManager` + `funopen` with copy-on-write persistent saves (`wa_save/`).

## Download
Grab the latest signed Android ARM64 APK from the [latest-apk release](https://github.com/samperez10/worms-armageddon-recomp/releases/tag/latest-apk).
