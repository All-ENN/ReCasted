#!/usr/bin/env python3
"""rcps4 offline image pipeline: prepare (BBPROBE2) + link libc/Fios2 (BBPROBE5).

Thin wrapper over bbport's generic scripts with the Ratchet allow-list baked in
(CUSA01073, image hash). Fails closed on any other game instead of relying on
BB_SKIP_GAME_CHECK=1 alone.

Usage: python3 tools/rc_prepare.py <game-dir> <out-dir>
"""
import hashlib
import json
import os
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
BB = ROOT / "external" / "bloodborne_pc"

# Ratchet & Clank PS4, FSELF dump (game_check.image_sha256 over load segments).
ALLOW = {
    "CUSA01073": "9de90bfe9a4ea80202325259fb04f62c12bf52acb5b5c4d2c3c3bd8a4cfda958",
}

# Modules linked by link_modules.py (its DEFAULT_MODULES unless overridden).
LINK_MODULES = ["libc.prx", "libSceFios2.prx"]

sys.path.insert(0, str(BB / "scripts"))


def main():
    game, out = Path(sys.argv[1]), Path(sys.argv[2])
    from prepare import parse_self, span, sfo  # noqa

    info = sfo((game / "sce_sys" / "param.sfo").read_bytes())
    title, image_hash = info.get("TITLE_ID"), None
    if title in ALLOW:
        elf, header, ph, _, _ = parse_self((game / "eboot.bin").read_bytes())
        loads = [p for p in ph if p["type"] in (1, 0x61000010)]
        image = bytearray(max(p["vaddr"] + p["memsz"] for p in loads))
        for p in loads:
            image[p["vaddr"]:p["vaddr"] + p["filesz"]] = span(elf, p["offset"], p["filesz"])
        image_hash = hashlib.sha256(image).hexdigest()
    if ALLOW.get(title) != image_hash:
        sys.exit(f"refusing: {title} image {image_hash} not in allow-list")
    env = dict(os.environ, BB_SKIP_GAME_CHECK="1")
    subprocess.run([sys.executable, str(BB / "scripts" / "prepare.py"), str(game),
                    "--out", str(out)], env=env, check=True)
    subprocess.run([sys.executable, str(BB / "scripts" / "link_modules.py"), str(game),
                    "--out", str(out)], env=env, check=True)
    # rcps4-link.json: per-module init arrays for the probe (the stock BBPROBE5
    # carries no dynamic info, and module images hold no ELF header, so the
    # probe cannot find them at runtime on its own). Both pairs are recorded:
    # DT_PREINIT_ARRAY/SZ (32/33 — Sony uses it for module init) and
    # DT_INIT_ARRAY/SZ (25/27).
    from prepare import parse_self, unpack  # noqa
    meta = []
    for filename in LINK_MODULES:
        entry = {"file": filename, "preinit": 0, "preinit_count": 0,
                 "init_array": 0, "init_count": 0}
        try:
            elf, header, ph, _, _ = parse_self((game / "sce_module" / filename).read_bytes())
            dp = next(p for p in ph if p["type"] == 2)
            for pos in range(dp["offset"], dp["offset"] + dp["filesz"], 16):
                tag, value = unpack("<QQ", elf, pos)
                if tag == 0:
                    break
                if tag == 25:
                    entry["init_array"] = value
                elif tag == 27:
                    entry["init_count"] = value
                elif tag == 32:
                    entry["preinit"] = value
                elif tag == 33:
                    entry["preinit_count"] = value
        except (ValueError, OSError, StopIteration):
            pass
        meta.append(entry)
    (out / "rcps4-link.json").write_text(json.dumps(meta, indent=2) + "\n")
    # content.bin: offline AppContent profile (BBCONT01 + sku + sfo user params).
    # Ratchet loads system module 0xb4 (AppContent) mid-boot; without the file
    # the provider refuses and boot stops. SKU full=3, like bbport's default.
    params = [info.get(f"USER_DEFINED_PARAM_{i}", 0) for i in range(1, 5)]
    (out / "content.bin").write_bytes(struct.pack("<8s5I", b"BBCONT01", 3, *params))
    print(f"OK: {title} image {image_hash[:12]}... -> {out}/boot-linked.bin")


if __name__ == "__main__":
    main()
