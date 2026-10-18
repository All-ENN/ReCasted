#!/usr/bin/env python3
"""Compile patches for ReCasted (Ratchet & Clank PS4) into BBPATCH2 format.

Includes:
1. Waiter fix (load-bearing progress waiter at RVA 0x175D994: je -> jne)
2. Illusion 60 FPS Unlock (eboot RVA 0x1723444: 4d69fc48010000 6641c7461e803f)
   Replaces the 30 FPS internal framerate scale with 1.0f (60 FPS).
"""
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BASE = 0x400000

import os

patches = []
if os.getenv("RC_60FPS", "0") == "1":
    # Illusion 60 FPS Unlock (0x01b23444 in XML - 0x400000 BASE = 0x1723444)
    patches.append((0x1723444, bytes.fromhex("4d69fc480100006641c7461e803f")))

res_env = os.getenv("RC_RES", "").strip().lower()
if res_env:
    presets = {
        "540p": (960, 540),
        "720p": (1280, 720),
        "900p": (1600, 900),
        "1080p": (1920, 1080),
        "1440p": (2560, 1440),
        "2k": (2560, 1440),
    }
    if res_env in presets:
        w, h = presets[res_env]
    elif "x" in res_env:
        parts = res_env.split("x")
        w, h = int(parts[0]), int(parts[1])
    else:
        w, h = 1280, 720
    print(f"Applying resolution patch: {w}x{h}")
    # 0x01c4a9f2 - 0x400000 = 0x184a9f2: NOP the jb branch
    patches.append((0x184a9f2, b"\x90\x90"))
    # 0x01c4a9f4 - 0x400000 = 0x184a9f4: movabs rax, (h << 32) | w
    patches.append((0x184a9f4, b"\x48\xb8" + struct.pack("<II", w, h)))


out = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "out" / "rcps4-build" / "patches.bin"
out.parent.mkdir(parents=True, exist_ok=True)

with open(out, "wb") as f:
    f.write(b"BBPATCH2")
    f.write(struct.pack("<Q", BASE))
    f.write(struct.pack("<Q", len(patches)))
    for offset, data in patches:
        f.write(struct.pack("<Q", offset))
        f.write(struct.pack("<Q", len(data)))
        f.write(data)

print(f"Generated {out}: {len(patches)} patches, {out.stat().st_size} bytes")
