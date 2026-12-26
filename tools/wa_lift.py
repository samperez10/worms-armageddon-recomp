#!/usr/bin/env python3
"""Worms Armageddon v3.8.1 (GOG, PE32) to C11 static lifter."""
from __future__ import annotations

import argparse
import hashlib
import sys
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))

import pefile
from lift import lift_module

WA_EXE_NAME = "WA.exe"
WA_EXE_SHA256 = "10d8172b5761bb5a1cb4ec219fdaca5015c0b86b6638c8dbcc8f5d0618c0a8b9"
WA_NUM_TUS = 16
# Static C++ atexit() destructor thunks at the tail of .text registered dynamically
# via onexit() during CRT startup (called on clean Quit / ExitProcess).
WA_EXTRA_ENTRIES = {
    0x00618C55,
    0x00618FA3,
    0x00619463,
    0x006194C9,
}
# Statically linked MSVC CRT _setjmp3 / longjmp (used by libpng error unwinding)
WA_STATIC_SETJMP_VA = 0x006062CC
WA_STATIC_LONGJMP_VA = 0x005D6926
# Runtime hooks intercepted by runtime/wa_coroutine.c (recomp_cheat_hook):
# - 0x564760 / 0x564730: CPU AI cooperative coroutine step/resume & yield
# - 0x541FE0: Weapon Panel sprite queue (Hide cursor toggle)
# - 0x535046: Esc Pause Menu & Confirm Popup draw (Hide cursor toggle)
# - 0x5408F0 / 0x535B10: Esc Pause Menu "Minimize Game" -> "Resume Game" on Android
# - 0x554520 / 0x55A0C0: Track active cam_mgr & turn_mgr for 1:1 touch camera pan & target placement
# - 0x58C3D0 / 0x53DFD0: Real-time Wi-Fi LAN packet flush (clamp 1-2s dial-up countdown to 0) + Host safety guard
WA_HOOK_VAS = {
    0x00564760,
    0x00564730,
    0x00541FE0,
    0x00535046,
    0x005408F0,
    0x00535B10,
    0x00554520,
    0x0055A0C0,
    0x0058C3D0,
    0x0053DFD0,
}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gamefiles", type=Path, help="Directory containing WA.exe and DATA/")
    parser.add_argument("-o", "--out", type=Path, required=True, help="Output directory for generated C")
    args = parser.parse_args()

    exe_path = args.gamefiles / WA_EXE_NAME
    if not exe_path.is_file():
        raise FileNotFoundError(f"Expected Worms Armageddon executable at {exe_path}")
    digest = hashlib.sha256(exe_path.read_bytes()).hexdigest()
    if digest != WA_EXE_SHA256:
        raise ValueError(f"Unexpected WA.exe SHA-256: {digest} (expected {WA_EXE_SHA256})")

    exe = pefile.PE(str(exe_path))
    args.out.mkdir(parents=True, exist_ok=True)

    result = lift_module(
        exe,
        "exe",
        args.out / "exe",
        WA_EXTRA_ENTRIES,
        {},
        WA_NUM_TUS,
        prefix="wa",
        static_setjmp_va=WA_STATIC_SETJMP_VA,
        static_longjmp_va=WA_STATIC_LONGJMP_VA,
        hook_vas=WA_HOOK_VAS,
    )

    header = [
        "#pragma once",
        f"#define WA_EXE_IMAGE_BASE 0x{result['image_base']:08x}u",
        f"#define WA_EXE_IMAGE_SIZE 0x{result['image_size']:08x}u",
        f"#define WA_EXE_ENTRY {result['oep']}u",
    ]
    (args.out / "wa_images.h").write_text("\n".join(header) + "\n", encoding="utf-8")
    print(
        f"wa exe: {result['functions']} functions, {result['emitted_instructions']} instructions, "
        f"{sum(result['simd_emitted'].values())} vector operations",
        flush=True,
    )


if __name__ == "__main__":
    main()
