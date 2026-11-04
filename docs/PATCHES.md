# Game Patches & Resolution/FPS Presets (Legacy)

> [!WARNING]
> **LEGACY ARCHITECTURE — ADVANCED / MANUAL USE ONLY**
> As of ReCasted **v0.2.0+**, the project has transitioned away from binary patch files (`patches.bin`) in favor of native engine configuration (`pkg_settings.set`, `commandline.txt`) managed directly through the **ReCasted Launcher**.
> 
> When using the launcher, presets (30 FPS, 60 FPS, Steam Deck 720p, PS4 Pro 1440p) configure the engine natively without modifying binary code. This document is maintained solely for legacy environments, manual CLI testing, and binary patch reverse engineering.

---

ReCasted applies binary patches at startup from `patches.bin` (`RCPATCH2` format) to enhance the game beyond retail PlayStation 4 limits:
- **60 FPS Unlock:** Scales the engine delta-timer from 30 FPS lock to full 60 FPS gameplay.
- **Internal Resolution Scaling:** Enables higher native rendering (1440p / 2K) for modern PC displays.
- **State Transition Crash Guard:** Fixes race conditions during rapid scene loading.

---

## Why Only 1080p and 1440p?

- **Why no < 1080p patch?**  
  Hard-patching the game binary to resolutions below 1080p (e.g. 720p) breaks in-engine video playback and cutscenes. If you want lower rendering resolutions for performance on handhelds or iGPUs, **do not binary patch it** — use the engine's built-in `-framebuffer 720` flag in `commandline.txt` instead! See **[Engine Settings Guide](ENGINE_SETTINGS.md)**.
- **Why no 4K patch?**  
  4K resolution exceeds internal guest memory heap buffers allocated for Liverpool surfaces, causing out-of-memory allocation panics.

---

## Available Patch Presets

The `patches/` folder contains 4 ready-to-use presets:

| Preset File | Resolution | Target FPS |
|---|---|---|
| `patches_1080p_30fps.bin` | 1920x1080 | 30 FPS *(Default)* |
| `patches_1080p_60fps.bin` | 1920x1080 | 60 FPS |
| `patches_1440p_30fps.bin` | 2560x1440 | 30 FPS |
| `patches_1440p_60fps.bin` | 2560x1440 | 60 FPS |

---

## How to Switch Presets (Without a Launcher)

### Method 1: Direct File Copy (Simplest, no Python required)
Whenever ReCasted launches, it loads `patches.bin`. Simply copy your preferred preset over `patches.bin`:

**Windows:**
```cmd
copy patches\patches_1440p_60fps.bin patches.bin
```

**Linux:**
```bash
cp patches/patches_1440p_60fps.bin patches.bin
```

### Method 2: Via Environment Variables (in `run.bat` or `run.sh`)
You can specify the target resolution and framerate directly before launching:

**Windows (`run.bat`):**
```cmd
set RC_RES=1440p
set RC_60FPS=1
run.bat
```

**Linux (`run.sh`):**
```bash
RC_RES=1440p RC_60FPS=1 ./run.sh
```

### Method 3: Regenerate Manually via CLI
If you have Python installed, you can generate a custom patch file anytime:

```bash
# Generate 1440p @ 60 FPS:
python3 tools/rc_patch.py --res 1440p --fps 60 patches.bin

# Generate all 4 presets into a folder:
python3 tools/rc_patch.py --all patches/
```
