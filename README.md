# Submarine Titans → Linux Wayland & PS4 (EutherPort)

Native static x86-32 recompilation and **EutherPort** zero-copyright PS4 installer for **Submarine Titans** (Ellipse Studios / Strategy First, 2000) — first targeting **Linux native Wayland**, then **PlayStation 4 (OpenOrbis / GoldHEN)**.

> **Zero-Copyright Policy:** This repository and installer PKG contain **0 bytes** of copyrighted game code, binaries (`ST.exe`, `ST_String.dll`, `binkw32.dll`), lifted `chunk_*.c`/`dispatch.c`, or game assets (`.bin`/`.cue`, `.DKD`/`.DKX`, `.BIK`/`.AVI`). Players supply their own legally owned *Submarine Titans* CD-ROM image.

## Architecture & Highlights

- **Pure-Python CD-ROM & PQSetup Extractor (`tools/extract_game.py`)**:
  - Reads raw 2352-byte MODE2/2352 `.bin` or 2048-byte `.iso` images directly and decompresses Ellipse Studios' `PQSetup` (`SETUP.DAT`, 274 files, LZEXE-style 16-bit bitstream) without Windows or Wine.
- **Pure-Python Static x86-32 Lifter (`tools/x86_decode.py` + `tools/lift_x86.py`)**:
  - Lifts all **14,446 functions / 916,502 x86-32 instructions / 1,155 switch tables** from `ST.exe` into 16 C99 chunks (`--pure`, `python.wasm` compatible).
- **Native Runtime & HAL (`runtime/`, `hal/`)**:
  - Clean-room Win32 + DirectDraw + DirectSound + DirectInput + GDI32 + D3DRM + `ST_String.dll` resource loader + offline FSGS/DirectPlay/Bink shims.
  - **Linux Native Wayland HAL (`hal/hal_wayland.c`)**: SDL2 Wayland backend, 2D backbuffer presentation, 48 kHz stereo audio mixer, keyboard/mouse/gamepad input, and `--headless` / `--screenshot` capture.
  - **PS4 OpenOrbis HAL (`hal/hal_ps4_vk.c`)**: 1080p `sceVideoOut`, 48 kHz `SceAudioOut`, and DualShock 4 RTS controls.
- **Assigned PS4 Title IDs**:
  - **Installer:** `EPRT00006` (`IV0000-EPRT00006_00-SUBTITANINST0001`)
  - **Game:** `SUBT00001` (`IV0000-SUBT00001_00-SUBMARINETITANS1`)

## Building Locally (Linux Wayland)

```bash
# 1. Extract your legal Submarine Titans CD-ROM image
python3 tools/extract_game.py "data/Submarine Titans (USA).bin" extracted

# 2. Lift ST.exe to C99
python3 tools/lift_x86.py --pure -j 16 -o generated extracted/ST.exe

# 3. Build native Wayland binary
cmake -B build-wayland -DCMAKE_BUILD_TYPE=Release
cmake --build build-wayland -j$(nproc)

# 4. Run
./build-wayland/st_recomp extracted
```
