# Super3D

[![Version](https://img.shields.io/badge/version-v0.7.0-e60012?style=flat-square)](https://github.com/vfjoo888/Super3D/releases)
[![Platforms](https://img.shields.io/badge/platforms-Windows%20%7C%20Linux-0078d4?style=flat-square)](#supported-platforms)
[![Graphics](https://img.shields.io/badge/graphics-Vulkan%201.3-ac162c?style=flat-square)](#requirements)
[![License](https://img.shields.io/badge/license-MIT-green?style=flat-square)](LICENSE)

A static recompilation of **Super Mario 3D World + Bowser's Fury** (`010028600EBDA000`, `v1.0.0` & `v1.2.2`) for PC using a native Vulkan / NVN runtime.

> **Disclaimer:** This repository contains **no copyrighted game assets, binaries, shaders, or keys**. You must supply your own legally dumped Nintendo Switch copy (ExeFS & RomFS).

---

## Project Status & Testing

- **Tested Hardware & Performance:** Tested on **NVIDIA RTX 5060 Ti (16 GB VRAM)**:
  - **Linux:** Tested in **World 1** and the first levels of **World Star** at a stable **240 FPS**.
  - **Windows:** Tested up to **World 2** at **200–240 FPS**.
- **Other GPUs:** Other graphics cards (AMD, Intel, and other NVIDIA models) are currently **largely untested** — performance may vary depending on your PC.
- **Game Coverage:** Later worlds and ***Bowser's Fury*** have not been fully tested yet.

## Supported Platforms

- **Windows (x64)** and **Linux (x64)**, supporting **16:9**, **16:10**, **21:9**, and **32:9** (including `2.39:1` / `2.40:1` cinema ultrawide).

## Built On

Super3D is built on the **ToTK recomp** framework and [**SuperWonders**](https://github.com/vfjoo888/SuperWonders).

---

## Features

### Graphics & Display
- **Native Vulkan 1.3 Backend** — Full NVN-to-Vulkan translation with Maxwell-to-SPIR-V shader translation, GPU ASTC decoding, async pipeline compilation, and internal resolution scaling (up to **4K+** with crisp 1x bloom/blur passes).
- **High-FPS Support (up to 240 FPS)** — Fixed 60 Hz simulation timestep with interpolated camera and skeletal animations (`30 / 60 / 72 / 80 / 90 / 120 / 144 / 240 FPS`).
- **Ultrawide & 16:10 Support** — Native camera/projection scaling, widened render targets, cinema `2.39:1` / `2.40:1` HUD overscan, and automatic UI layout mods.
- **HDR & Visual Enhancements** — Optional scRGB HDR output with scene grading, FSR 1 / Mitchell-Netravali / Bilinear upscaling (with linear-space Box/Area downscaling), 3D-only FXAA/SMAA anti-aliasing (keeping 2D UI crisp), anisotropic filtering (`up to 16x`), and shadow resolution scaling (`1x / 2x / 4x`).

### Controls, Camera & Online
- **Mouse Camera, Touch Pointer & Keyboard Rebinding** — Smooth direct mouse camera control in both *3D World* and *Bowser's Fury*, customizable left/right click actions, optional **Right Stick touch pointer** (`R` + Right Stick with `R3` click and adjustable sensitivity), auto-hiding cursor after inactivity, and full keyboard movement (`WASD` / custom) + controller remapping with per-stick deadzones.
- **Controller-Friendly Software Keyboard (`swkbd`)** — Built-in Switch-style on-screen keyboard navigable with both gamepad and mouse/keyboard, localized in 13 languages.
- **Nextendo Online & Local Wireless (`ldn:u`)** — Online multiplayer support with automatic OAuth/NEX token refresh and online-safe cheat/speedrun guards.

### Gameplay, Cheats & QoL
- **In-Game Overlay (`F1`)** — Dear ImGui menu (`13` languages) for display, graphics, audio, controller remapping, performance metrics, and speedrun timer.
- **Built-in Cheats & Physics Tweaks** — **Inf time**, **999 lives**, **Max green stars (380)**, **Invincibility**, **Disable Depth of Field**, **360° analog movement**, **Wii U physics**, **Camera speed**, and **FOV scale** *(automatically disabled while Nextendo Online is active)*.
- **Profiles & Emulator Save Import** — Multiple user profiles with automatic save detection (`GameData.bin`) from Eden, Ryujinx, Ryubing, Yuzu, Sudachi, Suyu, and Citron.
- **Polished Windows Experience** — Native GUI application (no background console window), clear fatal-error dialogs, and automatic runtime DLL discovery.

---

## Requirements

- **Your own dumped copy** of *Super Mario 3D World + Bowser's Fury* (`v1.0.0` or `v1.2.2`, `ExeFS` + `RomFS`)
- **OS:** Windows 10/11 (64-bit) or Linux (x86-64)
- **GPU:** Vulkan 1.3 capable GPU with up-to-date drivers *(older Vulkan 1.2 GPUs such as NVIDIA Kepler GTX 600/700 series are not supported)*

### Estimated Hardware Requirements

> **Note:** These specs are approximate estimates based on how the runtime behaves — only an RTX 5060 Ti has been extensively tested so far.

**Minimum (720p / 60 FPS):**
- **CPU:** Modern 4+ core x86-64 CPU with SSE4.2 (e.g., Intel Core i5-8400 / AMD Ryzen 5 2600 or newer — single-thread performance matters most)
- **GPU:** Vulkan 1.3 GPU with 2–4 GB VRAM (e.g., NVIDIA GTX 950/1050+, AMD RX 460/560+, or Intel Iris Xe / Arc). On 2–4 GB VRAM GPUs, enable **Low VRAM profile** in **Settings → System**
- **RAM:** 8 GB minimum (16 GB recommended, as the game allocates ~3.1 GB guest heap plus Vulkan/driver memory)
- **Storage:** ~5 GB free space for extracted game files and shader/pipeline cache

**Recommended (1080p–1440p / High FPS):**
- **CPU:** AMD Ryzen 5 5600 / Intel Core i5-12400 or better (single-thread speed is the main bottleneck for 120–240 FPS)
- **GPU:** NVIDIA RTX 2060 / AMD RX 6600 or better (6+ GB VRAM)
- **RAM:** 16 GB+

**Build Toolchain (building from source only):**
- CMake `>= 3.25` & Ninja
- Clang / LLVM-MinGW (Windows) or Clang (Linux)
- Vulkan SDK (`glslc` / `glslangValidator`)
- Python 3 (`capstone`, `lz4`, `zstandard`, `fontTools`) + .NET SDK (for `spirv_harness`)

---

## How to Install

1. Download the latest release archive from **GitHub Releases** (e.g., `Super3D-v0.7.0-Windows-x64.zip` on Windows, or the Linux release) and extract it to a folder — or install Super3D directly via **RecompLauncher**.
2. Launch `Super3D-launcher.exe` (Windows) or the Linux AppImage.
3. Open the **Game files** tab and select your legal dump of *Super Mario 3D World + Bowser's Fury* (`v1.0.0` or `v1.2.2`, `ExeFS` + `RomFS`) so the launcher can extract and prepare the game data and shaders.
4. Click **Play**.

---

## How to Update

- **Built-in Updater (Recommended):** Open the **Updates** tab in the launcher (or click the update-available notification banner). Super3D downloads the release, verifies its SHA-256 checksum, installs over the existing copy, and restarts automatically while keeping your saves, settings, mods, and game files intact.
- **RecompLauncher:** If you installed Super3D through **RecompLauncher**, let RecompLauncher manage updates automatically.
- **Manual Update:** Download the newer release archive from GitHub Releases and extract it over your existing Super3D folder.

---

## Building from Source

Configure and build with `NX_GAME=super3d`:

```bash
cmake -B build-super3d -G Ninja -DNX_GAME=super3d -DCMAKE_BUILD_TYPE=Release
cmake --build build-super3d -j
```

Then prepare your game data (ExeFS + RomFS) using `tools/setup_game.py` or the built-in launcher UI.

---

## Project Layout

| Path | Description |
| :--- | :--- |
| [`games/super3d/`](games/super3d/) | Game-specific entry point & hooks (`super3d`) |
| [`runtime/`](runtime/) | HLE kernel, OS/SDK services, audio, input, overlay, and Vulkan NVN backend |
| [`recomp/`](recomp/) | Static AArch64-to-C++ recompiler & `nso2bin` |
| [`tools/`](tools/) | Game setup (`setup_game.py`), Maxwell shader extraction/translation, and packaging scripts |
| [`docs/`](docs/) | Technical documentation for the runtime, NVN backend, and shader translator |

---

## License

This project is licensed under the **MIT License** — see [LICENSE](LICENSE) for details.
