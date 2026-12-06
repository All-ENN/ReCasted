#!/usr/bin/env python3
"""Stage complete standalone Linux release directory into out/linux-release."""
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parent.parent
dist = ROOT / "out" / "linux-release"
if dist.exists():
    shutil.rmtree(dist)
dist.mkdir(parents=True)
(dist / "lib").mkdir()
(dist / "patches").mkdir()

# 1. Core binaries
shutil.copy(ROOT / "out" / "rcps4-build" / "rcps4-gpu", dist / "rcps4-gpu")
shutil.copy(ROOT / "out" / "gpu" / "librcgpu.so", dist / "librcgpu.so")

# 2. Dependency libraries
out = subprocess.check_output(["ldd", str(ROOT / "out" / "rcps4-build" / "rcps4-gpu")], text=True)
exclude = {"linux-vdso", "libc.so", "libm.so", "libpthread.so", "libdl.so", "libgcc_s.so", "libstdc++.so", "libX11.so", "libxcb.so", "libXau.so", "libvulkan.so", "ld-linux"}
bundled = []
for line in out.splitlines():
    if "=>" in line:
        parts = line.strip().split("=>")
        name = parts[0].strip()
        path = parts[1].split("(")[0].strip()
        if not path or not os.path.exists(path):
            continue
        if any(ex in name for ex in exclude):
            continue
        if name == "librcgpu.so":
            continue
        dest = dist / "lib" / name
        shutil.copy(path, dest)
        bundled.append(name)

# 3. Scripts and tools
shutil.copy(ROOT / "run.sh", dist / "run.sh")
(dist / "run.sh").chmod(0o755)

# 4. Patches & resources
for p in (ROOT / "patches").glob("*.toml"):
    shutil.copy(p, dist / "patches" / p.name)
if (ROOT / "patches" / "active.txt").exists():
    shutil.copy(ROOT / "patches" / "active.txt", dist / "patches" / "active.txt")
if (ROOT / "resources" / "recasted.rcm").exists():
    shutil.copy(ROOT / "resources" / "recasted.rcm", dist / "recasted.rcm")

# 5. Docs and licenses
shutil.copy(ROOT / "README.md", dist / "README.md")
if (ROOT / "LICENSE").exists():
    shutil.copy(ROOT / "LICENSE", dist / "LICENSE")
shutil.copytree(ROOT / "docs", dist / "docs")

lib_dir = dist / "lib"
print(f"Bundled {len(bundled)} runtime dependencies into {lib_dir}:")
for b in bundled:
    print(f"  - {b}")
print(f"Release staged successfully in {dist}")
