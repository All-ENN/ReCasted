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
