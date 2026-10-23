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

# TLSF coalesce unlink crash guard (fixes intermittent SIGSEGV at 0xe4d409 during scene transitions)
# If next_block->prev_free or next_free is NULL, abort coalescing cleanly and return current_block.
cave_addr = 0x2c5a410
hook_addr = 0xe4d409
resume_addr = 0xe4d411
disp_resume = resume_addr - (cave_addr + 23)
stub_bytes = (
    b"\x48\x85\xc9" +                   # test rcx, rcx
    b"\x74\x12" +                       # jz abort
    b"\x48\x85\xdb" +                   # test rbx, rbx
    b"\x74\x0d" +                       # jz abort
    b"\x48\x89\x59\x18" +               # mov [rcx + 0x18], rbx
    b"\x48\x89\x4b\x10" +               # mov [rbx + 0x10], rcx
    b"\xe9" + struct.pack("<i", disp_resume) +  # jmp resume_addr (0xe4d411)
    b"\x5b" +                           # abort: pop rbx
    b"\x48\x89\xf0" +                   # mov rax, rsi
    b"\xc3"                             # ret
)
disp_cave = cave_addr - (hook_addr + 5)
hook_bytes = b"\xe9" + struct.pack("<i", disp_cave) + b"\x90\x90\x90"
patches.append((cave_addr, stub_bytes))
patches.append((hook_addr, hook_bytes))

# SceneDispatcher event handler NULL guard (fixes intermittent SIGSEGV at 0x17d9fcd during rapid state transitions)
# If rdi (scene handler object) is NULL, branch to the default fallback handler (0x17d9fdf) instead of crashing on [rdi]->vtable.
cave2_addr = 0x2c5a430
hook2_addr = 0x17d9fcd
return2_addr = 0x17da013
fallback2_addr = 0x17d9fdf
disp_ret2 = return2_addr - (cave2_addr + 22)
disp_fb2 = fallback2_addr - (cave2_addr + 27)
stub2_bytes = (
    b"\x48\x85\xff" +                   # test rdi, rdi
    b"\x74\x11" +                       # jz fallback (to offset 22)
    b"\x48\x8b\x07" +                   # mov rax, [rdi]
    b"\x89\x14\x24" +                   # mov [rsp], edx
    b"\x4c\x89\xd2" +                   # mov rdx, r10
    b"\xff\x50\x38" +                   # call [rax + 0x38]
    b"\xe9" + struct.pack("<i", disp_ret2) +  # jmp return2_addr (0x17da013)
    b"\xe9" + struct.pack("<i", disp_fb2)     # fallback: jmp fallback2_addr (0x17d9fdf)
)
disp_cave2 = cave2_addr - (hook2_addr + 5)
hook2_bytes = b"\xe9" + struct.pack("<i", disp_cave2) + b"\x90" * 9
patches.append((cave2_addr, stub2_bytes))
patches.append((hook2_addr, hook2_bytes))

# 4. Illusion 60 FPS Unlock (eboot RVA 0x1723444: 4d69fc48010000 6641c7461e803f)
# Replaces 30 FPS internal framerate scale with 1.0f (60 FPS). Defaults to enabled (1).
if os.getenv("RC_60FPS", "1") == "1":
    patches.append((0x1723444, bytes.fromhex("4d69fc480100006641c7461e803f")))

# 5. Resolution Patch (default: 1080p)
res_env = os.getenv("RC_RES", "1080p").strip().lower()
if res_env and res_env != "native":
    presets = {
        "540p": (960, 540),
        "720p": (1280, 720),
        "900p": (1600, 900),
        "1080p": (1920, 1080),
        "1440p": (2560, 1440),
        "2k": (2560, 1440),
        "4k": (3840, 2160),
        "2160p": (3840, 2160),
    }
    if res_env in presets:
        w, h = presets[res_env]
    elif "x" in res_env:
        parts = res_env.split("x")
        w, h = int(parts[0]), int(parts[1])
    else:
        w, h = 1920, 1080
    print(f"Applying resolution patch: {w}x{h}")
    # 0x01c4a9f2 - 0x400000 = 0x184a9f2: NOP the jb branch
    patches.append((0x184a9f2, b"\x90\x90"))
    # 0x01c4a9f4 - 0x400000 = 0x184a9f4: movabs rax, (h << 32) | w
    patches.append((0x184a9f4, b"\x48\xb8" + struct.pack("<II", w, h)))

# 6. Camera Collision Solver Optimization (EXPERIMENTAL / INACTIVE)
# a) Bisection solver (eboot RVA 0x1c72a7: 41bf40000000 -> 41bf08000000):
#    Reduces bisection iterations to 8 (2cm precision, eliminates up to 56 BVH queries per call).
# b) Predictive cone sweep loop (eboot RVA 0x1ca728: 0f8602fdffff -> 909090909090):
#    NOPs the loop back-jump so the cone sweep executes exactly 1 direct sightline raycast
#    instead of repeating 8-16 predictive angular sweeps with 4 swept spheres per step.
# NOTE: Inactive by default. Narrowing the cone impairs world interaction/targeting detection
# (causes sniper-rifle-like narrow focal cone). Kept here formally for reference.
if os.getenv("RC_CAMERA_OPT", "0") == "1":
    iters = int(os.getenv("RC_CAMERA_ITERS", "8"))
    print(f"Applying camera collision patches: {iters} bisection iters + single-pass cone sweep")
    patches.append((0x1c72a7, b"\x41\xbf" + struct.pack("<I", iters)))
    patches.append((0x1ca728, b"\x90" * 6))



out_paths = [Path(sys.argv[1])] if len(sys.argv) > 1 else [
    ROOT / "out" / "rcps4-build" / "patches.bin",
    ROOT / "out" / "windows" / "bin" / "patches.bin",
    ROOT / "out" / "dist" / "recasted-win64" / "patches.bin",
]

for out in out_paths:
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

