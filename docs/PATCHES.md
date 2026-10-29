# Game Patches & Resolution/FPS Presets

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

ReCasted provides 4 ready-to-use patch variations in the `patches/` folder:

| Preset File | Resolution | Target FPS | Best For |
|---|---|---|---|
| `patches_1080p_60fps.bin` | 1920x1080 | 60 FPS | **Default** — Recommended for most Desktop and Laptop GPUs |
| `patches_1080p_30fps.bin` | 1920x1080 | 30 FPS | Original PS4 frame pacing; ideal for lower-spec CPUs |
| `patches_1440p_60fps.bin` | 2560x1440 | 60 FPS | High-end discrete GPUs (RTX 3070+, RX 6700+, etc.) |
| `patches_1440p_30fps.bin` | 2560x1440 | 30 FPS | High-resolution visual fidelity with relaxed GPU demand |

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
