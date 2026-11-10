#!/usr/bin/env python3
"""Compile binary patches for ReCasted (Ratchet & Clank PS4) into RCPATCH2 format.

Includes:
1. SceneDispatcher event handler NULL guard (protects against crash during rapid transitions)
2. Illusion 60 FPS Unlock (optional, default: 60 FPS)
3. Dynamic Resolution Scaling (1080p, 1440p/2K, 900p, 720p; 4K intentionally disabled)

Usage:
  python3 tools/rc_patch.py [output-path]
  python3 tools/rc_patch.py --res 1440p --fps 60 [output-path]
  python3 tools/rc_patch.py --all [output-directory]
"""
import argparse
import os
from pathlib import Path
import struct
import sys

BASE = 0x400000

# Supported binary resolution presets (width, height).
# NOTE: Resolutions below 1080p MUST NOT be patched into the binary (it breaks in-engine video/cutscenes).
# For 720p/900p performance scaling, use '-framebuffer 720' in commandline.txt instead.
RESOLUTIONS = {
    "1080p": (1920, 1080),
    "1440p": (2560, 1440),
    "2k": (2560, 1440),
    "2560x1080": (2560, 1080),
    "uw_1080p": (2560, 1080),
    "3440x1440": (3440, 1440),
    "uw_1440p": (3440, 1440),
    "3840x1440": (3840, 1440),
    "5120x1440": (5120, 1440),
    "suw_1440p": (5120, 1440),
}


def generate_patch_bytes(res_name="1080p", fps60=False):
    patches = []

    # 1. SceneDispatcher event handler NULL guard
    # Fixes intermittent SIGSEGV at 0x17d9fcd during rapid state transitions.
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

    # 2. 60 FPS Unlock
    # Replaces 30 FPS internal framerate scale with 1.0f (60 FPS).
    if fps60:
        patches.append((0x1723444, bytes.fromhex("4d69fc480100006641c7461e803f")))

    # 3. Resolution Patch
    norm_res = res_name.strip().lower()
    if norm_res in ("720p", "900p", "540p", "480p", "240p"):
        print(f"[INFO] Resolution '{res_name}' is below 1080p and breaks in-game cutscenes if binary patched.")
        print(f"       Use '-framebuffer {norm_res[:-1]}' in commandline.txt instead! Keeping patch at 1080p.")
        norm_res = "1080p"

    if norm_res in RESOLUTIONS:
        w, h = RESOLUTIONS[norm_res]
    elif "x" in norm_res:
        parts = norm_res.split("x")
        w, h = int(parts[0]), int(parts[1])
        if w < 1280 or h < 720:
            print(f"[INFO] Requested resolution {w}x{h} is below 720p. Clamping to 1920x1080.")
            w, h = 1920, 1080
        elif w > 7680 or h > 4320:
            print(f"[WARNING] Requested resolution {w}x{h} exceeds 8K limits! Clamping to 3840x1440.")
            w, h = 3840, 1440
    else:
        w, h = 1920, 1080

    # 0x01c4a9f2 - 0x400000 = 0x184a9f2: NOP the jb branch
    patches.append((0x184a9f2, b"\x90\x90"))
    # 0x01c4a9f4 - 0x400000 = 0x184a9f4: movabs rax, (h << 32) | w
    patches.append((0x184a9f4, b"\x48\xb8" + struct.pack("<II", w, h)))

    # 4. Ultrawide letterbox / pillarbox bypass in FUN_0279b060
    # 0x0279b0ac - 0x1000000 = 0x179b0ac: replace JZ (74 68) with JMP (eb 68)
    # Forces engine to always use the full swapchain width/height without cropping to 16:9 in cutscenes/transitions.
    #
    # 5. Ultrawide gameplay frame aspect clamp bypass in FUN_0279b350
    # 0x0279b6cb - 0x1000000 = 0x179b6cb: replace JA 0x0279b71d (77 50) with JMP 0x0279b71d (eb 50)
    # Bypasses the 16:9 aspect table clamp (DAT_0574f4b0 == 2) in the per-frame loop,
    # preventing it from setting letterbox=true and calculating OFFSET_X = (width - 16_9_w) / 2.
    #
    # 6. Ultrawide G-Buffer resolution unlock in FUN_026ee1c0 (Neo mode override)
    # 0x026ee204 - 0x1000000 = 0x16ee204: replace CMOVNZ RDX, [RAX + 0x10] (48 0f 45 50 10)
    # with MOV RDX, [RAX] + NOP + NOP (48 8b 10 90 90)
    # Forces G-Buffers in RenderBuffers::Init to match full swapchain resolution [RAX]
    # instead of hardcoding 2560x1440 (0x5a000000a00).
    if (w / h) > 1.78:
        patches.append((0x179b0ac, b"\xeb\x68"))
        patches.append((0x179b6cb, b"\xeb\x50"))
        patches.append((0x16ee204, b"\x48\x8b\x10\x90\x90"))

    # Serialize into RCPATCH2 format
    payload = bytearray(b"RCPATCH2")
    payload.extend(struct.pack("<Q", BASE))
    payload.extend(struct.pack("<Q", len(patches)))
    for offset, data in patches:
        payload.extend(struct.pack("<Q", offset))
        payload.extend(struct.pack("<Q", len(data)))
        payload.extend(data)
    return payload, w, h, len(patches)


def write_patch_file(path: Path, res_name="1080p", fps60=False):
    path.parent.mkdir(parents=True, exist_ok=True)
    payload, w, h, count = generate_patch_bytes(res_name, fps60)
    path.write_bytes(payload)
    fps_str = "60 FPS" if fps60 else "30 FPS"
    print(f"Generated {path} ({w}x{h}, {fps_str}, {count} patches, {len(payload)} bytes)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", nargs="?", default=None, help="Output patch file path or directory")
    parser.add_argument("--res", default=None, help="Resolution preset (1080p, 1440p)")
    parser.add_argument("--fps", type=int, default=None, help="Framerate target (30 or 60)")
    parser.add_argument("--all", action="store_true", help="Generate all standard preset files into target directory")
    args = parser.parse_args()

    # Priority: CLI argument > Environment variable > Default (Stock 1080p 30 FPS)
    res = args.res or os.getenv("RC_RES", "1080p")
    fps_val = args.fps if args.fps is not None else int(os.getenv("RC_60FPS", "0"))
    fps60 = (fps_val == 60 or fps_val == 1)

    if args.all:
        target_dir = Path(args.out) if args.out else Path(".")
        target_dir.mkdir(parents=True, exist_ok=True)
        presets = [
            ("1080p", False, "patches_1080p_30fps.bin"),
            ("1080p", True, "patches_1080p_60fps.bin"),
            ("1440p", False, "patches_1440p_30fps.bin"),
            ("1440p", True, "patches_1440p_60fps.bin"),
            ("2560x1080", False, "patches_2560x1080_30fps.bin"),
            ("2560x1080", True, "patches_2560x1080_60fps.bin"),
            ("3440x1440", False, "patches_3440x1440_30fps.bin"),
            ("3440x1440", True, "patches_3440x1440_60fps.bin"),
            ("3840x1440", False, "patches_3840x1440_30fps.bin"),
            ("3840x1440", True, "patches_3840x1440_60fps.bin"),
        ]
        for p_res, p_fps, filename in presets:
            write_patch_file(target_dir / filename, p_res, p_fps)
        # Default active patches.bin (Stock 1080p 30 FPS)
        write_patch_file(target_dir / "patches.bin", "1080p", False)
        return

    out_path = Path(args.out) if args.out else Path("patches.bin")
    write_patch_file(out_path, res, fps60)


if __name__ == "__main__":
    main()
