# Submarine Titans → Linux Wayland & PS4 (EutherPort)

Native static x86-32 recompilation and **EutherPort** zero-copyright PS4 installer for **Submarine Titans** (Ellipse Studios / Strategy First, 2000) — targeting **Linux native Wayland** and **PlayStation 4 (OpenOrbis / GoldHEN)**.

> **Zero-Copyright Policy:** This repository and installer PKG contain **0 bytes** of copyrighted game code, binaries (`ST.exe`, `ST_String.dll`, `binkw32.dll`), lifted `chunk_*.c`/`dispatch.c`, or game assets (`.bin`/`.cue`, `.DKD`/`.DKX`, `.BIK`/`.AVI`). Players supply their own legally owned *Submarine Titans* CD-ROM image.

## Download (PS4 Installer PKG)

- **Latest Release (`v1.0.0`):** [Download `IV0000-EPRT00006_00-SUBTITANINST0001.pkg` (35 MB)](https://github.com/NichlasEk/Submarine_Titans_PS4/releases/tag/v1.0.0)
- Install the PKG on a jailbroken PS4 (GoldHEN), launch **Submarine Titans Installer**, open the displayed LAN URL in a browser on your PC/phone, and select your legally owned *Submarine Titans* `.bin` or `.iso` CD image. The browser compiles `ST.exe` natively via WebAssembly and pushes the finished game PKG (`SUBT00001`) straight to your PS4.

## Screenshots (PS4 / shadPS4)

| EutherPort PS4 Installer (`EPRT00006`) | Submarine Titans on PS4 (`SUBT00001`) |
|---|---|
| ![EutherPort PS4 Installer](assets/shot_installer_ps4.png) | ![Submarine Titans on PS4](assets/shot_title_ps4.png) |

## Architecture & Highlights

- **Pure-Python & Pure-JS CD-ROM / PQSetup Extractor (`tools/extract_game.py`, `eutherport/installer/iso_st.js`)**:
  - Reads raw 2352-byte MODE2/2352 `.bin` or 2048-byte `.iso` images directly and decompresses Ellipse Studios' `PQSetup` (`SETUP.DAT`, 274 files, LZEXE-style 16-bit bitstream) without Windows or Wine.
- **Pure-Python Static x86-32 Lifter (`tools/x86_decode.py` + `tools/lift_x86.py`)**:
  - Lifts all **18,532 functions / 916,758 x86-32 instructions / 1,155 switch tables** (including MSVC 6 ILT thunks and `_setjmp3`/`longjmp`) from `ST.exe` into 16 C99 chunks (`--pure`, `python.wasm` compatible).
- **Native Runtime & HAL (`runtime/`, `hal/`)**:
  - Clean-room Win32 + DirectDraw + DirectSound + DirectInput + GDI32 + D3DRM + `ST_String.dll` resource loader + offline FSGS/DirectPlay/Bink shims.
  - **True 16:9 Widescreen Gameplay (`1280×720`)**: Automatically switches from crisp 4:3 (`800×600`) menus into true 16:9 (`1280×720`, exact 3:2 scaled to `1920×1080` on PS4) when entering gameplay.
  - **Linux Native Wayland HAL (`hal/hal_wayland.c`)**: Hardware-accelerated SDL2 Wayland backend, coalesced 60 Hz presentation, 48 kHz stereo audio mixer, WASD camera scrolling, click-to-lock cursor, and `--headless` / `--screenshot` capture.
  - **PS4 OpenOrbis HAL (`hal/hal_ps4_vk.c`, `hal/ps4_overlay.h`)**: Triple-buffered 1080p `sceVideoOut` with direct 8-bit paletted upload and L1-cached scanline scaling, 48 kHz `SceAudioOut`, DualShock 4 RTS controls, `L3+R3` overlay menu, and `L3` virtual keyboard.
- **Assigned PS4 Title IDs**:
  - **Installer:** `EPRT00006` (`IV0000-EPRT00006_00-SUBTITANINST0001`)
  - **Game:** `SUBT00001` (`IV0000-SUBT00001_00-SUBMARINETITANS1`)

## Controls

### PlayStation 4 (DualShock 4)

| Input | Action |
|---|---|
| **Right Stick** | Move tactical cursor |
| **Left Stick / D-Pad** | Scroll ocean map (arrow keys) |
| **Cross (✕)** | Left click / Select / Confirm |
| **Circle (○)** | Right click / Move / Attack / Cancel |
| **L2 (Hold)** | Precision slow cursor / Ctrl |
| **R2 (Hold)** | Shift / Multi-select / Queue |
| **Options** | In-game Menu / Pause (`ESC`) |
| **Tap L3** | Toggle **PS4 Virtual Keyboard** (for player name, save names, etc.) |
| **L3 + R3** | Open **Submarine Titans PS4 Menu** |

#### PS4 Overlay Menu (`L3 + R3`)
- **Virtual Keyboard (`Tap L3`)** — On-screen keyboard (`✕` Type, `□` Backspace, `△` Space, `Options` Enter, `○` Close)
- **Quick-Type Name: Captain** — Instant name entry
- **Gameplay Res:** `16:9 (1280x720)` (default) / `4:3 (800x600)`
- **Menu Aspect:** `4:3 Pillar` / `16:9 Wide`
- **Cursor Speed:** `Slow` / `Normal` / `Fast`
- **Game Menu / Save (`ESC`)**

### Linux Wayland

| Input | Action |
|---|---|
| **Click Window** | Lock cursor for relative mouse movement |
| **Right Ctrl** or **F10** | Release / toggle cursor lock |
| **W / A / S / D** or **Arrow Keys** | Scroll ocean map |
| **Mouse Left / Right** | Select / Command |
| **ESC** | In-game Menu / Save |

Set `ST_NO_WIDESCREEN=1` to force classic 4:3 (`800×600`) gameplay on Linux.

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
SDL_VIDEODRIVER=wayland ./build-wayland/st_recomp extracted
```

## Building PS4 OpenOrbis & EutherPort Installer PKG

Requires the [OpenOrbis PS4 Toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain) (`OO_PS4_TOOLCHAIN`) and `OrbisRecompProvisioner`.

```bash
# 1. Cross-compile PS4 eboot.bin
bash tools/build-ps4.sh

# 2. Build zero-copyright EutherPort browser compiler + PS4 Installer PKG
python3 eutherport/browser/prepare_inputs.py
python3 eutherport/browser/compile_all.py
(cd build-eutherport/browser-compiler && node ../../eutherport/browser/link_game.cjs)
python3 eutherport/build_installer.py
```

Install `build-eutherport/installer-pkg/IV0000-EPRT00006_00-SUBTITANINST0001.pkg` on PS4 via GoldHEN Package Installer, open the displayed URL in Firefox/Chrome on your PC/phone, and select your legal *Submarine Titans* `.bin`/`.iso` CD image.
