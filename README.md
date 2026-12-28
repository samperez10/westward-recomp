# Westward Recomp (ARM64 Android & Linux Host)

Static x86-to-C11 recompilation of **Westward** (2007, Sandlot Games, v1.03 Encore) into a native 60 FPS **Android ARM64 (`arm64-v8a`)** port and headless Linux host build.

> **Legal / Assets Notice:** This repository contains **zero** copyrighted retail game files (`*.exe`, `*.dll`, `*.data`, `*.zdata`). You must supply your own legally owned Windows copy of Westward v1.03 Encore.

## Architecture Highlights

- **De-SecuROM & Harvard Data Image (`tools/deobf_pe.py`):**
  - Unpacks SecuROM 7 / Fairlight wrapper via Unicorn to OEP (`0x004CBAB8`), recovering all 214 imports across 9 DLLs and all 1,886 lazy/pre-resolved `ff 25` redirects.
  - Resolves and patches 80 key-record IAT sites, 4 devirtualized struct helpers, 255 Idiom E encrypted calls, 31 overlapping `eb ff` anti-disassembly jumps, 23 `add [esp], delta` Idiom F wrappers, and 9 Idiom G obfuscated jumps — 0 failures.
  - Classifies all 461 Idiom F descriptors (including wide-offset struct writes up to `+0xCEC`) into an O(1) binary-search table (`generated/securom_f_table.h`).
  - Emits a Harvard-architecture `orig_image.bin` (`WWIM`) preserving unpatched post-decryption code bytes and 26 SecuROM code-as-data constant/anti-tamper pages (104 KB).
- **Static Lifter (`tools/ww_lift.py`, `tools/lift.py`):**
  - Lifts 12,764 functions / 355,540 x86 instructions (0 unhandled mnemonics) across 8 parallel C11 translation units compiled with `-O3 -fomit-frame-pointer`.
  - Hooks `UIEditBox::SetFocus` (`0x00499480`), `UIEditBox::~UIEditBox` (`0x00499B30`), and `StateMenu::Update` (`0x004099F0`) for automatic Android IME and smart Back-button behavior.
- **Native Runtime Shims (`runtime/`):**
  - **GapiDraw 2.04 (`ww_gapidraw.c`):** 41-method MSVC `__thiscall` shim with a 16,384-slot O(1) open-addressing surface hash table, ARM64 NEON blitting (`AlphaBltFast`, `BltFast`, `FillRect`), `libjpeg`/Android `BitmapFactory` fallback for progressive Adobe JPEGs, and cooperative 60 FPS VSync presentation.
  - **BASS 2.1 Audio (`ww_bass.c`):** Full OGG/WAV Music, SFX, and 3D positional Ambient audio via `miniaudio.h` + `stb_vorbis.c`.
  - **Win32 + GDI + zlib1 (`win32_core.c`, `ww_gdi.c`, `ww_zlib.c`, `ww_vfs.c`):** Full `MessageBoxA` -> Android `AlertDialog` bridge, `GetCursorPos` touch border-parking (suppresses accidental PC edge-scrolling), `zlib1` `gzopen`/`gzread` decompression of `Westward_00.zdata` / `Westward_02.zdata`, and case-insensitive APK/host VFS.

## Android Controls & UX

- **1-Finger Tap / Drag:** Left Mouse (drag settlers to jobs, lasso groups, UI buttons & sliders).
- **2-Finger Drag:** Smooth Right-Mouse-Drag map panning (cleanly cancels any initial 1-finger press).
- **2-Finger Quick Tap:** `Shift + Right-Click` group move command.
- **Automatic Soft Keyboard (IME):** Pops up automatically when any in-game `UIEditBox` gains focus and smoothly pans the GLES2 viewport upward so the text box stays visible above the keyboard.
- **Minimal Right-Edge Quick Menu (`‹`):** Auto-fading collapsible drawer with `Display: FIT 4:3 / FILL`, `1-Finger: Drag / Pan`, `Audio: ON / MUTED`, `Menu / Back (ESC)`, and `Exit Game`.

## Local Build & Verification (Linux Host)

```bash
# 1. De-SecuROM & unpack retail Westward.exe
python3 tools/deobf_pe.py --exe /path/to/Westward/Westward.exe --out work/unpacked --force-unpack

# 2. Lift clean PE -> 8 C11 translation units + Harvard image.bin
python3 tools/ww_lift.py work/unpacked/Westward_unpacked.exe -o generated

# 3. Build & run headless host verification suite
cmake -B build -G Ninja -DCMAKE_C_COMPILER=clang -DWW_ASSETS=/path/to/Westward
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure -V
```

## CI / GitHub Actions

- [`.github/workflows/ww-host.yml`](.github/workflows/ww-host.yml): Downloads retail archive from the `assets-ww` release, runs de-SecuROM + lift + Clang host build + CTest.
- [`.github/workflows/build-apk.yml`](.github/workflows/build-apk.yml): Builds, signs, verifies (`apksigner`, `aapt2`, `unzip -t`, `dir_index.txt`), and publishes `westward-arm64.apk` to the `latest-apk` release.
