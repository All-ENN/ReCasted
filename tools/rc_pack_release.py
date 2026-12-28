#!/usr/bin/env python3
"""Strict Whitelist-Only Release Packager for ReCasted.

Guarantees ZERO game assets, decrypted ELFs, PRXs, or user data ever enter release archives.
Includes content-level magic inspections (rejects RCPROBE/BBPROBE/RCCONT images).

Usage:
  python3 tools/rc_pack_release.py --platform [linux|windows|all] [--out-dir out/dist]
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import sys
import tarfile
import zipfile
import zlib

ROOT = Path(__file__).resolve().parent.parent

# FORBIDDEN PATTERNS: Instant abort if any candidate matches these names or paths
FORBIDDEN_NAME_PATTERNS = [
    re.compile(p, re.IGNORECASE) for p in [
        r"eboot",
        r"\.elf$",
        r"gamecore\.so",
        r"content\.bin",
        r"rcps4-link\.json",
        r"\.prx$",
        r"\.pkg$",
        r"\.sfo$",
        r"user",
        r"savedata",
        r"vk_pipeline",
        r"cache",
        r"asset_archive",
        r"dump",
        r"\.log$",
        r"boot-linked\.bin",
        r"boot\.bin",
        r"(^|/)upscalers/",
        r"rc_upscaler_fetch",
    ]
]

# FORBIDDEN BINARY SIGNATURES: Content-level inspection to prevent smuggled game bytes
FORBIDDEN_MAGIC_SIGNATURES = [
    b"RCPROBE",
    b"BBPROBE",
    b"RCCONT01",
    b"BBCONT01",
]


def audit_file(path: Path, archive_relpath: str) -> None:
    """Rigorous security check: reject forbidden names, paths, or binary payloads."""
    rel = archive_relpath.replace("\\", "/")

    # 1. Path/Name check
    for pat in FORBIDDEN_NAME_PATTERNS:
        if pat.search(rel):
            raise RuntimeError(
                f"[SECURITY VIOLATION] File '{rel}' matched forbidden pattern '{pat.pattern}'! Packaging ABORTED."
            )

    # 2. Content signature check
    try:
        with open(path, "rb") as f:
            header = f.read(64)
            for magic in FORBIDDEN_MAGIC_SIGNATURES:
                if magic in header:
                    raise RuntimeError(
                        f"[SECURITY VIOLATION] File '{rel}' contains forbidden signature '{magic.decode()}'! "
                        f"Game-derived images must NEVER be packaged. Packaging ABORTED."
                    )
            if path.suffix == ".rcm":
                if header[:8] != b"RCMN0001":
                    raise RuntimeError(f"[SECURITY VIOLATION] Manifest '{rel}' has invalid header! ABORTED.")
                uncomp_sz, comp_sz = struct.unpack_from("<II", header, 48)
                f.seek(64)
                payload = zlib.decompress(f.read(comp_sz))
                if len(payload) != uncomp_sz:
                    raise RuntimeError(f"[SECURITY VIOLATION] Manifest '{rel}' size mismatch! ABORTED.")
                for bad in (b"OrbShdr", b"\x7fELF", b"O\x15=\x1d", b"RCPROBE", b"BBPROBE"):
                    if bad in payload:
                        raise RuntimeError(
                            f"[SECURITY VIOLATION] Manifest '{rel}' payload contains forbidden bytes! ABORTED."
                        )
    except OSError as e:
        raise RuntimeError(f"Failed to read candidate file {path}: {e}")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while chunk := f.read(65536):
            h.update(chunk)
    return h.hexdigest()


def build_linux_release(out_dir: Path) -> Path:
    print("\n=== Building Linux Release Package (tar.gz) ===")
    archive_name = "recasted-linux-x86_64.tar.gz"
    archive_path = out_dir / archive_name
    prefix = "recasted-linux-x86_64"

    # Ensure staged dependencies exist and are fresh
    staged_lib = ROOT / "out" / "linux-release" / "lib"
    print("Staging fresh Linux release dependencies...")
    import subprocess
    subprocess.check_call([sys.executable, str(ROOT / "tools" / "rc_package_linux.py")])

    # Strict whitelist of files to include: (source_path, archive_relative_path)
    whitelist = []

    # 1. Core binaries
    whitelist.append((ROOT / "out" / "rcps4-build" / "rcps4-gpu", f"{prefix}/rcps4-gpu"))
    whitelist.append((ROOT / "out" / "gpu" / "librcgpu.so", f"{prefix}/librcgpu.so"))
    launcher_linux = ROOT / "out" / "launcher" / "recasted-launcher"
    if launcher_linux.exists():
        whitelist.append((launcher_linux, f"{prefix}/recasted-launcher"))
    rc_prepare_linux = ROOT / "out" / "tools" / "rc_prepare"
    if rc_prepare_linux.exists():
        whitelist.append((rc_prepare_linux, f"{prefix}/rc_prepare"))

    # 1b. Optional upscaler bridge plugins (placed in root; vendor models NEVER bundled)
    for name in ("dlss", "fsr4", "xess", "xefg"):
        plugin = ROOT / "out" / "gpu" / f"upscaler_{name}" / f"librc_upscaler_{name}.so"
        if plugin.exists():
            whitelist.append((plugin, f"{prefix}/librc_upscaler_{name}.so"))

    # 2. Bundled shared libraries in lib/
    for lib in sorted(staged_lib.glob("*.so*")):
        whitelist.append((lib, f"{prefix}/lib/{lib.name}"))

    # 3. Runners & scripts
    whitelist.append((ROOT / "run.sh", f"{prefix}/run.sh"))

    # 4. Preset patches (modern TOML) & resources
    for p in sorted((ROOT / "patches").glob("*.toml")):
        whitelist.append((p, f"{prefix}/patches/{p.name}"))
    if (ROOT / "patches" / "active.txt").exists():
        whitelist.append((ROOT / "patches" / "active.txt", f"{prefix}/patches/active.txt"))
    recasted_rcm = ROOT / "resources" / "recasted.rcm"
    if recasted_rcm.exists():
        whitelist.append((recasted_rcm, f"{prefix}/recasted.rcm"))

    # 5. Documentation & License
    whitelist.append((ROOT / "README.md", f"{prefix}/README.md"))
    if (ROOT / "LICENSE").exists():
        whitelist.append((ROOT / "LICENSE", f"{prefix}/LICENSE"))

    for doc in sorted((ROOT / "docs").glob("**/*")):
        if doc.is_file():
            rel_doc = doc.relative_to(ROOT / "docs")
            whitelist.append((doc, f"{prefix}/docs/{rel_doc}"))

    # Security Audit & Packaging
    print(f"Auditing {len(whitelist)} whitelisted candidate files for Linux...")
    manifest = []
    for src, arc_name in whitelist:
        if not src.exists():
            raise FileNotFoundError(f"Required whitelisted file missing: {src}")
        audit_file(src, arc_name)
        manifest.append((src, arc_name, src.stat().st_size, sha256_file(src)))

    out_dir.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive_path, "w:gz") as tar:
        for src, arc_name, size, digest in manifest:
            tarinfo = tar.gettarinfo(str(src), arcname=arc_name)
            # Standardize permissions
            if arc_name.endswith(".sh") or arc_name.endswith("rcps4-gpu") or arc_name.endswith("recasted-launcher") or arc_name.endswith("rc_prepare"):
                tarinfo.mode = 0o755
            else:
                tarinfo.mode = 0o644
            tarinfo.uid = 1000
            tarinfo.gid = 1000
            tarinfo.uname = "recasted"
            tarinfo.gname = "recasted"
            with open(src, "rb") as f:
                tar.addfile(tarinfo, f)

    print(f"[OK] Linux package created: {archive_path} ({archive_path.stat().st_size:,} bytes)")
    return archive_path


def build_windows_release(out_dir: Path) -> Path | None:
    print("\n=== Building Windows Release Package (zip) ===")
    archive_name = "recasted-windows-x86_64.zip"
    archive_path = out_dir / archive_name
    prefix = "recasted-windows-x86_64"

    win_bin = ROOT / "out" / "windows" / "bin"
    exe_path = win_bin / "rcps4-probe.exe"
    if not exe_path.exists():
        print(f"[NOTE] Windows binary {exe_path} not built yet.")
        print("To build Windows binaries, run:")
        print("  cmake -S src/gpu -B out/windows/gpu -GNinja -DCMAKE_TOOLCHAIN_FILE=tools/toolchain-clang-mingw.cmake && ninja -C out/windows/gpu rcgpu")
        print("  bash src/loader/build_win.sh")
        return None

    whitelist = []

    # 1. Core Windows executable
    whitelist.append((exe_path, f"{prefix}/rcps4-probe.exe"))
    launcher_win = win_bin / "recasted-launcher.exe"
    if launcher_win.exists():
        whitelist.append((launcher_win, f"{prefix}/recasted-launcher.exe"))
    rc_prepare_win = ROOT / "out" / "tools" / "rc_prepare.exe"
    if rc_prepare_win.exists():
        whitelist.append((rc_prepare_win, f"{prefix}/rc_prepare.exe"))

    # 1b. Optional upscaler bridge plugins (placed in root; vendor models NEVER bundled)
    for name in ("dlss", "fsr4", "xess", "xefg"):
        plugin = ROOT / "out" / "windows" / "gpu" / f"upscaler_{name}" / f"librc_upscaler_{name}.dll"
        if plugin.exists():
            whitelist.append((plugin, f"{prefix}/librc_upscaler_{name}.dll"))

    # 2. Bundled MinGW/SDL3 runtime DLLs
    for dll in sorted(win_bin.glob("*.dll")):
        whitelist.append((dll, f"{prefix}/{dll.name}"))

    # 3. Runners & scripts
    whitelist.append((ROOT / "run.bat", f"{prefix}/run.bat"))

    # 4. Preset patches (modern TOML) & resources
    for p in sorted((ROOT / "patches").glob("*.toml")):
        whitelist.append((p, f"{prefix}/patches/{p.name}"))
    if (ROOT / "patches" / "active.txt").exists():
        whitelist.append((ROOT / "patches" / "active.txt", f"{prefix}/patches/active.txt"))
    recasted_rcm = ROOT / "resources" / "recasted.rcm"
    if recasted_rcm.exists():
        whitelist.append((recasted_rcm, f"{prefix}/recasted.rcm"))

    # 5. Documentation & License
    whitelist.append((ROOT / "README.md", f"{prefix}/README.md"))
    if (ROOT / "LICENSE").exists():
        whitelist.append((ROOT / "LICENSE", f"{prefix}/LICENSE"))

    for doc in sorted((ROOT / "docs").glob("**/*")):
        if doc.is_file():
            rel_doc = doc.relative_to(ROOT / "docs")
            whitelist.append((doc, f"{prefix}/docs/{rel_doc}"))

    print(f"Auditing {len(whitelist)} whitelisted candidate files for Windows...")
    for src, arc_name in whitelist:
        if not src.exists():
            raise FileNotFoundError(f"Required whitelisted file missing: {src}")
        audit_file(src, arc_name)

    out_dir.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(archive_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for src, arc_name in whitelist:
            zf.write(src, arcname=arc_name)

    print(f"[OK] Windows package created: {archive_path} ({archive_path.stat().st_size:,} bytes)")
    return archive_path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--platform", choices=["linux", "windows", "all"], default="linux", help="Platform to package")
    parser.add_argument("--out-dir", type=Path, default=ROOT / "out" / "dist", help="Output directory")
    args = parser.parse_args()

    out_dir = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)

    created = []
    if args.platform in ("linux", "all"):
        created.append(build_linux_release(out_dir))
    if args.platform in ("windows", "all"):
        pkg = build_windows_release(out_dir)
        if pkg:
            created.append(pkg)

    print("\n=== Release Packaging Summary ===")
    for c in created:
        print(f"Archive: {c.name} ({c.stat().st_size:,} bytes, SHA256: {sha256_file(c)})")
    print("\n[VERIFIED] All archives strictly audited against whitelist and content-level filters.")


if __name__ == "__main__":
    main()
