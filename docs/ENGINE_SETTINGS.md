# Engine Settings & Performance Tweaks

The Insomniac engine used in *Ratchet & Clank (PS4)* supports native command-line parameters and configuration overrides directly through plain-text files located in your game dump. 

These tweaks allow adjusting the internal rendering resolution, disabling heavy post-processing effects, and boosting performance on handhelds (such as the Steam Deck) or lower-powered iGPUs without causing texture glitches or breaking in-game cutscenes.

---

## 1. Internal Render Resolution Scaling (`-framebuffer`)

The engine provides a built-in framebuffer scaler that scales 3D scene rendering while keeping 2D HUD elements, menus, and pre-rendered cinematics sharp and intact.

### How to apply:
Open `commandline.txt` in the root of your `CUSA01073` game folder and add the `-framebuffer` flag on a new line:

```text
-archive asset_archive/toc
-warn review
-no_callstacks
-lobby
-pkg
-no_callstacks
-awards
-legal
-scaleformspam
-sku eu
-framebuffer 720
```

### Supported Values:
The engine strictly validates resolution heights against its internal table:
- `-framebuffer 1080` — Native (1920x1080)
- `-framebuffer 900` — 1600x900 (Great balance for mid-range systems)
- `-framebuffer 720` — 1280x720 (Recommended for Steam Deck and iGPUs)
- `-framebuffer 480` — 854x480 (Low-power testing)
- `-framebuffer 240` — 426x240 (Ultra low)

> *Note: Arbitrary values (like 540) will trigger `Ignoring unsupported resolution` in the engine log and default to 1080p.*

---

## 2. Disabling Bloom (`-no_bloom`)

To reduce GPU post-processing load or eliminate intense bloom glow:

### How to apply:
Add `-no_bloom` to `commandline.txt` on its own line:

```text
-no_bloom
```

---

## 3. Disabling Motion Blur (`MotionBlurEnable`)

Motion blur can be toggled off directly via the engine's package settings file.

### How to apply:
1. Open `pkg_settings.set` in the root of your `CUSA01073` game folder in a text editor.
2. Locate the main game `Render` block (around line 550, labeled with `WindowTitle = "RCPS4"`):

```hocon
  Render {
    WindowTitle = "RCPS4"
  }
```

3. Add `MotionBlurEnable = false` inside the block:

```hocon
  Render {
    MotionBlurEnable = false
    WindowTitle = "RCPS4"
  }
```

4. Save the file. Camera panning will now be crisp without motion blur artifacts.

---

## 4. Disabling Texture Streaming (`-disable_texture_streaming`)

Disables streaming of mip levels 0 and 1. The maximum loaded texture resolution becomes Mip 2 (for example, a regular 2048x2048 texture is capped at 512x512).

### How to apply:
Add `-disable_texture_streaming` to `commandline.txt` on its own line:

```text
-disable_texture_streaming
```

---

## 5. Forcing 60 FPS (`Game.Force60FPS`)

The engine includes an internal frame rate target override that unlocks 60 FPS simulation and rendering without requiring binary patches.

### How to apply:
Append `Game.Force60FPS = true` at the very end of `pkg_settings.set`:

```hocon
Game.Force60FPS = true
```

*(Note: The ReCasted Launcher toggles this automatically when selecting 60 FPS presets or the "Force 60 FPS" setting).*


