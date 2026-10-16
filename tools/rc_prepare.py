#!/usr/bin/env python3
"""rcps4 offline image pipeline: prepare (BBPROBE2) + link libc/Fios2 (BBPROBE5).

Thin wrapper over bbport's generic scripts with the Ratchet allow-list baked in
(CUSA01073, image hash). Fails closed on any other game instead of relying on
BB_SKIP_GAME_CHECK=1 alone.

Usage: python3 tools/rc_prepare.py <game-dir> <out-dir>
"""
import hashlib
import os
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
    print(f"OK: {title} image {image_hash[:12]}... -> {out}/boot-linked.bin")


if __name__ == "__main__":
    main()
