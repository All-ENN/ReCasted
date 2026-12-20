# Game Patches System (TOML & AOB Patterns)

ReCasted features a modular, safe, human-readable patch engine powered by **TOML configuration files** (`patches/*.toml`) and **AOB (Array of Bytes) pattern scanning**.

Patches can be toggled and configured dynamically from the **Patches** tab in the **ReCasted Launcher**, or managed via `patches/active.txt`.

---

## Architecture Overview

Each patch is defined in a standalone `.toml` file inside `patches/`.

### 1. Structure of a TOML Patch

```toml
[meta]
title = "Framerate Target"
author = "ALR Labs"
description = "Unlocks internal framerate scale to achieve 60, 90, 120, 144, or 240 FPS."
version = "1.0.0"
builds = ["CUSA01073", "CUSA01047"]
requires = []                # Settings required to activate this patch
incompatible = []            # Settings or patches that block this patch

[param.fps]
type = "preset"
label = "Framerate"
default = "60 FPS"
value = "60 FPS"

[param.fps.options."90 FPS"]
label = "90 FPS"
constants = { scale = "0x3fc0" }

[param.fps.options."120 FPS"]
label = "120 FPS"
constants = { scale = "0x4000" }

[[patch]]
name = "framerate_scale_hook"
address = 0x1723444
pattern = "8B 46 24 4D 69 FC 48 01 00 00 41 89 46 1C"
offset = 0
expect = "8B 46 24 4D 69 FC 48 01 00 00 41 89 46 1C"
write = { hex = "4D 69 FC 48 01 00 00 66 41 C7 46 1E", u16 = "{scale}" }
```

### 2. Targeting: AOB Scanning & Direct Addresses

A rule can find its target using either:
* **AOB Pattern Scan (`pattern = "..."`)**: Scans guest `.text` executable segments. Supports `??` or `?` wildcards. An optional `offset` shifts the match location.
* **Direct Address (`address = 0x...` or `offset = 0x...`)**: Directly targets a guest image offset without scanning. If both are specified, pattern scanning is preferred across builds with direct address serving as a fallback.

### 3. Safety Verification (`expect = "..."`)

Before any bytes are modified in RAM, the patch engine verifies that existing memory matches the `expect` hex byte sequence. If the memory doesn't match (e.g. an incompatible binary revision or overlapping hook), the patch engine safely aborts the rule without crashing the game.

### 4. Expression & Constant Evaluation

Patch payloads support variable substitution from parameters and arithmetic evaluation:
* Numeric types: `u8`, `u16`, `u32`, `u64`, `f32`, `f64`.
* Compound pairs: `u32_pair = ["{width}", "{height}"]` for 64-bit combined values.
* Hex payloads: `hex = "90 90 48 B8"` with optional numeric suffixes.
* Expressions: supports `+`, `-`, `*`, `/`, `%`, `<<`, `>>`, `&`, `|`, `^`.

---

## Included Patch Presets

| Patch File | Description | Options & Requirements |
|---|---|---|
| `patches/fps_target.toml` | Framerate scale unlock (native 60 FPS is configured in Settings) | 90 FPS, 120 FPS, 144 FPS, 240 FPS.<br>**Requires:** Disable VBLANK (`disable_vblank`). |
| `patches/aspect_16_10.toml` | 16:10 handheld and laptop support with pillarbox/letterbox bypass, aspect clamp bypass, G-Buffer/swapchain dimensions (including `< 1080p` Steam Deck 800p), cinema cutscene resolution preservation, and proportional Bink scaling with top/bottom letterbox bars | 1280x800, 1440x900, 1680x1050, 1920x1200, 2560x1600.<br>**Requires:** Unlock Allocation Limits (`unlock_alloc_limits`).<br>**Incompatible with:** `resolution.toml`, `ultrawide.toml`, PS4 Pro / Neo Mode (`neo_mode`), `-framebuffer` presets (`900p`/`720p`/`480p`/`240p`). |
| `patches/ultrawide.toml` | 21:9 / 32:9 ultrawide with pillarbox/letterbox bypass, aspect ratio clamp bypass, G-Buffer resolution unlock, Hor+ camera/aim projection, LOD/culling distance scaling, and fit-to-screen Bink cutscene centering | 2560x1080, 3440x1440, 5120x2160 (5K2K), 3840x1440, 3840x1600, 3840x1080, 5120x1440, 7680x2160 (Dual 4K).<br>**Requires:** Unlock Allocation Limits (`unlock_alloc_limits`).<br>**Incompatible with:** `resolution.toml`, `aspect_16_10.toml`, PS4 Pro / Neo Mode (`neo_mode`). |
| `patches/resolution.toml` | Custom swapchain resolution override for 1440p, 4K, and 8K displays (native 1080p is default game resolution) | 1440p (2K), 4K, 8K (7680x4320, experimental).<br>**Requires:** Unlock Allocation Limits (`unlock_alloc_limits`).<br>**Incompatible with:** `ultrawide.toml`, `aspect_16_10.toml`, PS4 Pro / Neo Mode (`neo_mode`). |
| `patches/no_cutscene_bars.toml` | Disables horizontal cinema black bars in real-time cutscenes, scripted letterboxed moments, and Scaleform flyby overlays (`Overlay.gfx` `ShowLetterbox`) while preserving full resolution (prevents 1920x800 downgrade, Neo/16:10 overlay bars, and 16:9 Scaleform stubs) | Works across all aspect ratios (16:9, 16:10, ultrawide) and presets (CUSA01073 & CUSA01047). Compatible with `resolution.toml`, `aspect_16_10.toml`, `ultrawide.toml`, and `neo_mode`. |
| `patches/dlc_bouncer.toml` | Bypasses PSN entitlement checks to unlock the pre-order bonus weapon "The Bouncer" in the Gadgetron vendor | Works across all regions (CUSA01073 & CUSA01047). |
| `patches/debug_menu.toml` | Enables the internal developer debug menu | By Lance McDonald (manfightdragon). Works on CUSA01073 & CUSA01047. |
| `patches/skinning_redzone_fix.toml` | Allocates stack frames in Luna Engine CPU skinning functions (modes 0–3) to prevent vertex explosions on Intel 11th+ Gen CPUs under Windows | CUSA01073 & CUSA01047.<br>**Incompatible with:** `skinning_redzone_fix_v2.toml`. |
| `patches/skinning_redzone_fix_v2.toml` | Alternative to `skinning_redzone_fix.toml` with broader Red Zone protection on Intel 11th+ Gen CPUs under Windows 10 | CUSA01073 & CUSA01047.<br>**Incompatible with:** `skinning_redzone_fix.toml`. |

---

## Managing Active Patches

### Method 1: ReCasted Launcher (Recommended)
1. Open the **Patches** tab (between Settings and Controls).
2. Check the master switch **Enable Game Patches**.
3. Toggle any desired patches and configure their dropdown options. Changes are saved instantly.

### Method 2: `patches/active.txt` (CLI / Headless)
The loader and launcher communicate through `patches/active.txt`. Simply list the active `.toml` filenames:
```text
fps_target.toml
ultrawide.toml
```

---

## Legacy Binary Format (`RCPATCH2`)

For backward compatibility, ReCasted still accepts binary `.bin` patch files generated by `tools/rc_patch.py`. If a path to an `RCPATCH2` file is passed via CLI (`--patches patches/patches.bin`), it will be applied after any active TOML patches.
