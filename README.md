# ReCasted
---

**Target:** *Ratchet & Clank (PS4)* — **CUSA01073 v1.09**

ReCasted is a minimal, lightweight High-Level Emulation (HLE) runtime environment designed to execute *Ratchet & Clank (PS4)* game code natively on host x86-64 systems without virtualization, full-system emulation, or LLE operating system overhead.

By bridging Sony Orbis OS system calls and the GNM/Liverpool graphics pipeline directly to Win32/Linux POSIX APIs and Vulkan 1.3, ReCasted allows the unmodified game binary to execute as a native host process.

## Key Features

- **Zero Emulator Stuttering:** Eliminates CPU-bound scheduler hiccups and virtual machine context switches through true zero-copy direct memory mapping and asynchronous synchronization.
- **Stable 60 FPS Target\*:** Built-in frame interval unlocks and delta-time scaling for smooth 60 FPS gameplay.
  - *\*Note:* Ongoing verification; end-to-end stability across the full campaign is actively being tested.
- **Seamless Level Streaming & Hyperspace Transitions:** Stabilizes planet-to-planet transitions and real-time asset streaming by synchronizing host virtual memory management directly with the GPU submission queue, paired with hardware-style fault recovery for dynamic command buffer operations.
- **Comprehensive Intel GPU / iGPU Compatibility:** Fully compliant Vulkan 1.3 pipeline, robust compressed texture format fallbacks, synchronous linear readback paths, and complete elimination of vendor-exclusive (AMD-only) extension dependencies.

> **See the [Visual Comparison Gallery (shadPS4 vs ReCasted)](docs/GALLERY.md)** for side-by-side rendering comparisons and compatibility analysis on Desktop RTX and Intel Iris Xe GPUs.

## Hardware Benchmarks

| Platform / Specifications | Target Resolution & FPS | Observed Performance |
|---|---|---|
| **Desktop:** AMD Ryzen 5 5600, 32 GB DDR4-3600 MHz, NVIDIA GeForce RTX 3070 | 1080p @ 60 FPS | Steady 60 FPS across combat and level transitions |
| **Handheld:** Steam Deck OLED (AMD Van Gogh APU, 15W TDP) | 720p @ 30 FPS | Rock-solid 30 FPS, smooth frame pacing throughout |
| **Mobile / iGPU:** Intel Core i5-1145G7, 16 GB LPDDR4X-4266 MHz, Intel Iris Xe G7 (96 EU) | 540p @ 26–30 FPS | Playable handheld/iGPU testing baseline |

## How to Run

> [!IMPORTANT]
> **Default Framerate & Resolution:** Out of the box, ReCasted runs at stock **1080p @ 30 FPS** for baseline stability and frame-pacing (especially on Steam Deck and mid-range hardware).
> 
> **Want 60 FPS (as shown in the gameplay preview)?**  
> Simply copy `patches/patches_1080p_60fps.bin` over `patches.bin` (or set `set RC_60FPS=1` in `run.bat` / `RC_60FPS=1 ./run.sh`). See the **[Patches & Presets Guide](docs/PATCHES.md)** for details.

### Requirements
- 64-bit Windows 10 (1903+) or Windows 11 / 64-bit Linux.
- A Vulkan 1.3 capable GPU with up-to-date drivers.
- Python 3.8+ (for initial offline boot image preparation).
- A legally obtained dump of *Ratchet & Clank (PS4)* (**CUSA01073 v1.09**).

### Quick Start (Windows)
1. Download the latest release from the Releases section.
2. Extract the archive into a folder of your choice.
3. Drag and drop your `CUSA01073` game folder directly onto `run.bat` (or run `run.bat` and enter the folder path when prompted).
   - **First Launch (Automatic Preparation):** If `gamecore.so` is not yet present, `run.bat` will automatically invoke `rc_prepare.py` to extract and link `libc.prx` and `libSceFios2.prx` directly from your dump into the native probe image.

### Quick Start (Linux)
1. Extract the release archive:
   ```bash
   tar -xzf recasted-linux-x86_64.tar.gz
   cd recasted-linux-x86_64
   ```
2. Run the launch script with the path to your dump:
   ```bash
   ./run.sh /path/to/CUSA01073
   ```
   *(First-time preparation runs automatically if `gamecore.so` is missing).*

### Manual Preparation (Optional)
If you prefer to generate the boot images manually ahead of time:
```bash
python3 tools/rc_prepare.py /path/to/CUSA01073 [output-directory]
```
This generates `gamecore.so`, `content.bin` (AppContent profile), and `rcps4-link.json` (module init arrays) without touching or modifying your original game files. ReCasted does not distribute any proprietary Sony or game binary code.

### Performance, Patches & Engine Tweaks
- **Resolution & 60 FPS Presets (1080p / 1440p @ 30/60 FPS):** Switch between pre-compiled binary patches in the `patches/` folder or via environment variables (`RC_RES=1440p`, `RC_60FPS=1`). See the **[Patches & Presets Guide](docs/PATCHES.md)** for instructions on how to switch them without a launcher.
- **In-Engine Resolution Scaling & Post-Processing:** For handhelds (Steam Deck) or iGPUs, scale 3D rendering natively to 720p/900p without breaking cutscenes, or disable motion blur and bloom. See the **[Engine Settings Guide](docs/ENGINE_SETTINGS.md)**.

### Language Selection
To change the game language, set `RC_LANGUAGE` in `run.bat` or in your environment prior to launching:

```cmd
set RC_LANGUAGE=8
run.bat
```

| ID | Language | ID | Language |
|---|---|---|---|
| `1` | English (United States) | `13`| Swedish (Svenska) |
| `2` | French (Français) | `14`| Danish (Dansk) |
| `3` | Spanish (Español) | `15`| Norwegian (Norsk) |
| `4` | German (Deutsch) | `16`| Polish (Polski) |
| `5` | Italian (Italiano) | `18`| English (United Kingdom) |
| `6` | Dutch (Nederlands) | `19`| Turkish (Türkçe) |
| `7` | Portuguese (Português) | `21`| Arabic (العربية) |
| `8` | Russian (Русский) | | |
| `12`| Finnish (Suomi) | | |

## Building from Source

### 1. Clone with Submodules
```bash
git clone --recurse-submodules --shallow-submodules https://gitlab.com/AndyALRLabs/ReCasted.git
cd ReCasted
```
*If already cloned without submodules:*
```bash
git submodule update --init --recursive --depth 1
```

### 2. Build for Windows (MinGW-w64 / MSYS2)
```bash
# 1. Compile the GPU backend library
cmake -S src/gpu -B out/windows/gpu -GNinja -DCMAKE_TOOLCHAIN_FILE=tools/toolchain-clang-mingw.cmake
ninja -C out/windows/gpu rcgpu

# 2. Compile and link the native loader
bash src/loader/build_win.sh
```

### 3. Build for Linux
```bash
# 1. Compile the GPU backend
cmake -S src/gpu -B out/gpu -GNinja
ninja -C out/gpu rcgpu

# 2. Compile and link probe binaries
bash src/loader/build.sh all
```

## Special Thanks & Acknowledgements

ReCasted is built upon the groundbreaking work of the open-source PlayStation 4 preservation community:

- **[shadPS4](https://github.com/shadps4-emu/shadPS4):** The foundational base of the PS4 translation architecture, shader recompiler, and Vulkan video core.
- **[bloodborne_pc](https://github.com/deadinside28/bloodborne_pc):** The pioneering implementation of the standalone HLE runtime and lightweight ELF loader.
- **[bloodborne_pc-windows](https://github.com/Supermedo/bloodborne_pc):** Toolchain ideas, Windows PE linkage mechanisms, and MinGW cross-compilation infrastructure.
- **[GR2Fork-ShadPS4](https://github.com/junminlee2004/GR2fork):** High-speed memory page manager, dynamic residency tracking, and advanced GPU optimizations.

## Legal Disclaimer

- ReCasted is an independent, non-commercial research and preservation project and is not affiliated with, endorsed by, or associated with Sony Interactive Entertainment, Insomniac Games, or any of their subsidiaries.
- This software contains **no proprietary code, game assets, decrypted firmware, or Sony encryption keys**.
- To use ReCasted, you must provide your own legally obtained copy of *Ratchet & Clank (PS4)* (**CUSA01073 v1.09**) dumped from your own PlayStation 4 console.

## License

This project is licensed under the GNU General Public License v2.0 or later — see the [LICENSE](LICENSE) file for details.
