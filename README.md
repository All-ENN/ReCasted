# ReCasted
---

ReCasted is a minimal, lightweight High-Level Emulation (HLE) compatibility layer and native PC loader designed to execute *Ratchet & Clank (PS4)* directly on host x86-64 hardware without full-system emulation or virtualization overhead.

By bridging Sony Orbis OS system calls and the Liverpool GNM graphics pipeline directly into Win32/Linux POSIX APIs and Vulkan 1.3, ReCasted allows the unmodified game binary to execute as a native host process.

**Target:** *Ratchet & Clank (PS4)*
- **CUSA01073 v1.09 (EU)** — Status: Fully Playable
- **CUSA01047 v1.09 (USA)** — Status: Supported
- **CUSA01928 v1.09 (UK)** — Status: Supported
- **CUSA02020 v1.09 (Asia)** — Status: Maybe?

> [!WARNING]
> **Official Sources & Release Notice:**  
> - **Source Code:** Maintained and actively developed on [GitLab](https://gitlab.com/AndyALRLabs/ReCasted), with a read-only mirror on [GitHub](https://github.com/All-ENN/ReCasted).  
> - **Official Releases:** Distributed via [GitLab Releases](https://gitlab.com/AndyALRLabs/ReCasted/-/releases) and [GitHub Releases](https://github.com/All-ENN/ReCasted/releases).  
> 
> Any other third-party launchers, repack sites, or external mirrors are unverified and untracked. Download and use them at your own risk.

## Key Features

- **Graphical Launcher & Presets:** Built-in launcher with one-click presets (`1080p 60 FPS`, `1440p 60 FPS`, `4K Pro 60 FPS`, and `Steam Deck 800p`), full display and window mode management (Fullscreen, Borderless, `Mailbox` / `Fifo` / `Immediate` present modes, Multi-monitor), dedicated **Patches**, **Controls**, and **Trophies** tabs, interactive copyable log console, and `--playnow` instant launch mode for Steam shortcuts.
- **Zero Emulator Stuttering:** Eliminates CPU-bound scheduler hiccups and virtual machine context switches through true zero-copy direct memory mapping, asynchronous synchronization, and parallel shader precompilation / WarmUp.
- **Up to 8K & Ultrawide Support:** Play in native `16:9` (up to `4K` and experimental `8K`), `16:10` handheld/laptop ratios (including Steam Deck `1280×800`), or `21:9` / `32:9` Hor+ ultrawide (up to `5K2K` and `Dual 4K`), with optional cutscene black-bar removal.
- **AMD FSR 3.1.4 Upscaling & Frame Generation:** Built-in FSR 3.1.4 upscaler with adjustable sharpness and optional Frame Generation (Optical Flow + Frame Interpolation with HUD-less capture and EMA frame pacing).
- **10-bit HDR:** Native HDR output with preserved 10-bit precision through post-processing and the swapchain.
- **High Framerate Support (60–240 FPS):** Engine `60 FPS` mode plus modular TOML framerate unlock patches and delta-time scaling for smooth high-refresh gameplay without simulation speedup.
- **Xbox & Keyboard/Mouse Button Glyphs:** In-memory prompt replacement allowing seamless switching between PlayStation, Xbox, and Keyboard & Mouse button icons (including tutorials and stick prompts).
- **Trophies & Notifications:** Local trophy tracking (46 base + Platinum) with in-game unlock popups and a browsable **Trophies** tab in the launcher.
- **Comprehensive Intel GPU / iGPU Compatibility:** Fully compliant Vulkan 1.3 pipeline, robust compressed texture format fallbacks, synchronous linear readback paths, and complete elimination of vendor-exclusive (AMD-only) extension dependencies.

## Hardware Benchmarks

| Platform / Specifications | Target Resolution & Mode | Observed Performance |
|---|---|---|
| **Desktop:** AMD Ryzen 5 5600, 32 GB DDR4-3600 MHz, NVIDIA GeForce RTX 3070 | `1080p` (native engine TAA) | **110–160 FPS** |
| **Desktop:** AMD Ryzen 5 5600, 32 GB DDR4-3600 MHz, NVIDIA GeForce RTX 3070 | `1440p` (native engine TAA) | **100–120 FPS** |
| **Desktop:** AMD Ryzen 5 5600, 32 GB DDR4-3600 MHz, NVIDIA GeForce RTX 3070 | `720p → 1080p` (FSR 3.1.4 + FG\*) | **220–320 FPS** |
| **Handheld:** Steam Deck OLED (AMD Van Gogh APU, 15W TDP) | `720p @ 30 FPS`† | Rock-solid 30 FPS, smooth frame pacing throughout |
| **Mobile / iGPU:** Intel Core i5-1145G7, 16 GB LPDDR4X-4266 MHz, Intel Iris Xe G7 (96 EU) | `720×452 → 1440×900` (FSR 3.1.4) | **~35 FPS** |

*\* Mostly for fun.*  
*† Last benchmarked on **v0.5.0**.*

## How to Run

### Requirements
- 64-bit Windows 10 (1903+) or Windows 11 / 64-bit Linux / [![macOS (proof of concept)](https://img.shields.io/badge/macOS-proof%20of%20concept-informational?style=flat-square&logo=apple&logoColor=white)](https://gitlab.com/pederadoT/ReCasted) *(unofficial community fork)*.
- An **x86-64-v3** CPU (`AVX2`, `BMI1/2`, `FMA`, `F16C`, `MOVBE`, `LZCNT`, `POPCNT`, `SSE4.2` — Intel Haswell / 4th gen Core or newer, AMD Ryzen / Excavator+).
- A Vulkan 1.3 capable GPU with up-to-date drivers.
- A legally obtained dump of *Ratchet & Clank (PS4)* (**CUSA01073**, **CUSA01047**, **CUSA01928**, or **CUSA02020**, v1.09).

### Quick Start (GUI Launcher — Recommended)

#### Windows
1. Download and extract `recasted-windows-x86_64.zip` from the [Releases](https://gitlab.com/AndyALRLabs/ReCasted/-/releases) section.
2. Double-click **`recasted-launcher.exe`**.
3. In the **Game Setup** tab, point to your `CUSA01073` game folder (or let the launcher auto-detect it).
4. Choose your preferred preset on the main screen (**1080p 60 FPS**, **1440p 60 FPS**, **4K Pro 60 FPS**, or **Steam Deck 800p**) and click **Launch Game**!  
   *(Initial preparation runs automatically in the background on your first launch).*

#### Linux & Steam Deck
1. Extract the release archive:
   ```bash
   tar -xzf recasted-linux-x86_64.tar.gz
   cd recasted-linux-x86_64
   ./recasted-launcher
   ```
2. Select your game folder in the Setup tab and launch.

> [!TIP]
> **Steam & Steam Deck Integration (`--playnow`)**  
> You can add `recasted-launcher` directly as a non-Steam game. Set the launch options to `--playnow` (optionally with `--close-on-exit`, or enable **Close Launcher on Game Exit** in **Settings**) to skip the launcher UI, boot straight into the game with your saved preset and display settings, and automatically close the launcher when the game exits!

### Command-Line & Headless Execution (Optional)
If you prefer running via terminal or batch scripts:
- **Windows:** Run `run.bat C:\path\to\CUSA01073` (or drag and drop the folder onto `run.bat`).
- **Linux:** Run `./run.sh /path/to/CUSA01073`.

### Settings & Customization
- **Display & Graphics:** Configure Fullscreen, Borderless, `Mailbox` / `Fifo` / `Immediate` present modes, custom resolutions up to **8K** / ultrawide, HDR, AMD FSR 3.1.4 upscaling & Frame Generation, shader precompilation, and multi-monitor output in the launcher's **Settings** tab.
- **Controls & Glyphs:** Adjust mouse look, sensitivity, audio volume, and switch button prompts between **PlayStation**, **Xbox**, and **Keyboard & Mouse** in the **Controls** tab.
- **Game Patches:** See the **[Game Patches Guide](docs/PATCHES.md)** for modular TOML + AOB patch presets (`patches/*.toml`, managed from the **Patches** tab).
- **In-Engine Config Details:** See the **[Engine Settings Guide](docs/ENGINE_SETTINGS.md)** for native `commandline.txt` and `pkg_settings.set` overrides.

## Building from Source

### 1. Clone with Submodules
```bash
git clone --recurse-submodules --shallow-submodules https://gitlab.com/AndyALRLabs/ReCasted.git
cd ReCasted
```

### 2. Build for Linux
```bash
# 1. Compile the GPU backend library
cmake -B out/gpu -S src/gpu -GNinja -DCMAKE_BUILD_TYPE=RelWithDebInfo
ninja -C out/gpu rcgpu

# 2. Compile the native loader and runtime
bash src/loader/build.sh all

# 3. Compile the native preparation tool
bash src/tools/rc_prepare/build.sh linux

# 4. Compile the GUI launcher
bash src/launcher/build.sh
```

### 3. Build for Windows (Cross-compilation via MinGW / Clang)
```bash
# 1. Compile the Windows GPU static library
cmake -B out/windows/gpu -S src/gpu -GNinja \
    -DCMAKE_TOOLCHAIN_FILE=tools/toolchain-clang-mingw.cmake \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo
ninja -C out/windows/gpu rcgpu

# 2. Compile the Windows loader
bash src/loader/build_win.sh

# 3. Compile the Windows native preparation tool
bash src/tools/rc_prepare/build.sh windows

# 4. Compile the Windows GUI launcher
bash src/launcher/build_win.sh
```

## Community Ports

- **macOS (Proof of Concept, Unofficial Fork):** [pederadoT/ReCasted](https://gitlab.com/pederadoT/ReCasted) — a community-maintained macOS fork of ReCasted. *(Maintained independently; please report macOS-specific issues directly on that fork's repository.)*

## Special Thanks & Acknowledgements

ReCasted is built upon the groundbreaking work of the open-source PlayStation 4 preservation community:

- **[shadPS4](https://github.com/shadps4-emu/shadPS4):** The foundational base of the PS4 translation architecture, shader recompiler, and Vulkan video core.
- **[bloodborne_pc](https://github.com/deadinside28/bloodborne_pc):** The pioneering implementation of the standalone HLE runtime and lightweight ELF loader.
- **[bloodborne_pc-windows](https://github.com/Supermedo/bloodborne_pc):** Toolchain ideas, Windows PE linkage mechanisms, and MinGW cross-compilation infrastructure.
- **[GR2Fork-ShadPS4](https://github.com/junminlee2004/GR2fork):** High-speed memory page manager, dynamic residency tracking, and advanced GPU optimizations.

## Legal Disclaimer

- ReCasted is an independent, non-commercial research and preservation project and is not affiliated with, endorsed by, or associated with Sony Interactive Entertainment, Insomniac Games, or any of their subsidiaries.
- This software contains **no proprietary code, game assets, decrypted firmware, or Sony encryption keys**.
- To use ReCasted, you must provide your own legally obtained copy of *Ratchet & Clank (PS4)* (**CUSA01073**, **CUSA01047**, **CUSA01928**, or **CUSA02020**, v1.09) dumped from your own PlayStation 4 console.

## License

This project is licensed under the GNU General Public License v2.0 or later — see the [LICENSE](LICENSE) file for details.
