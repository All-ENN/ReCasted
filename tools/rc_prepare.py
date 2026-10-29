#!/usr/bin/env python3
"""rcps4 offline image pipeline: prepare (RCPROBE2) + link modules (RCPROBE5).

Self-contained native preparation tool for Ratchet & Clank (PS4, CUSA01073).
Extracts, links system modules (libc.prx, libSceFios2.prx), creates gamecore.so,
content.bin (RCCONT01) and rcps4-link.json init metadata.

Usage:
  python3 tools/rc_prepare.py <game-dir> [out-dir]
"""
import argparse
import base64
import collections
import hashlib
import json
import os
from pathlib import Path
import struct
import sys

# Reference SHA256 of loaded image for Ratchet & Clank PS4 v1.09 (CUSA01073)
REFERENCE_IMAGE_SHA256 = "9de90bfe9a4ea80202325259fb04f62c12bf52acb5b5c4d2c3c3bd8a4cfda958"
DEFAULT_MODULES = ("libc.prx", "libSceFios2.prx")
FS_LOAD = bytes.fromhex("64488b042500000000")  # mov rax, fs:[0]


def span(data, offset, size):
    if offset < 0 or size < 0 or offset + size > len(data):
        raise ValueError(f"out of bounds: {offset:#x}+{size:#x} / {len(data):#x}")
    return data[offset:offset + size]


def unpack(fmt, data, offset):
    return struct.unpack(fmt, span(data, offset, struct.calcsize(fmt)))


def parse_elf(data):
    header = unpack("<16sHHIQQQIHHHHHH", data, 0)
    if header[0][:7] != b"\x7fELF\x02\x01\x01" or header[2] != 62:
        raise ValueError("expected little-endian x86-64 ELF")
    if header[9] != 56 or not 0 < header[10] < 256:
        raise ValueError("unsupported program headers")
    ph = [dict(zip(("type", "flags", "offset", "vaddr", "paddr", "filesz", "memsz", "align"),
                   unpack("<IIQQQQQQ", data, header[5] + i * 56)))
          for i in range(header[10])]
    end = max(header[5] + header[10] * 56, max(p["offset"] + p["filesz"] for p in ph))
    if end > 512 * 1024 * 1024:
        raise ValueError("probe image exceeds 512 MiB limit")
    return bytearray(span(data, 0, end)), header, ph, [], []


def parse_self(data):
    if span(data, 0, 4) == b"\x7fELF":
        return parse_elf(data)
    if span(data, 0, 4) != b"O\x15=\x1d":
        raise ValueError("expected PS4 SELF or ELF (eboot.bin is neither: encrypted or damaged dump?)")
    count, = unpack("<H", data, 24)
    base = 32 + count * 32
    header = unpack("<16sHHIQQQIHHHHHH", data, base)
    if header[0][:7] != b"\x7fELF\x02\x01\x01" or header[2] != 62:
        raise ValueError("expected little-endian x86-64 ELF")
    if header[9] != 56 or not 0 < header[10] < 256:
        raise ValueError("unsupported program headers")
    ph = [dict(zip(("type", "flags", "offset", "vaddr", "paddr", "filesz", "memsz", "align"),
                   unpack("<IIQQQQQQ", data, base + header[5] + i * 56)))
          for i in range(header[10])]
    end = max(p["offset"] + p["filesz"] for p in ph)
    if end > 512 * 1024 * 1024:
        raise ValueError("probe image exceeds 512 MiB limit")
    elf = bytearray(end)
    header_end = header[5] + header[10] * 56
    elf[:header_end] = span(data, base, header_end)
    covered = [(0, header_end)]
    segments = []
    for i in range(count):
        flags, off, size, mem = unpack("<QQQQ", data, 32 + i * 32)
        segments.append(dict(flags=hex(flags), offset=off, size=size))
        if not flags & 0x800:
            continue
        if flags & 10:
            raise ValueError("encrypted/compressed SELF segment is unsupported")
        index = (flags >> 20) & 4095
        if index >= len(ph):
            raise ValueError("invalid segment index")
        p = ph[index]
        if size != p["filesz"] or size != mem:
            raise ValueError("unsupported blocked segment layout")
        elf[p["offset"]:p["offset"] + size] = span(data, off, size)
        covered.append((p["offset"], p["offset"] + size))
    missing = []
    for i, p in enumerate(ph):
        if p["filesz"] and not any(a <= p["offset"] and p["offset"] + p["filesz"] <= z for a, z in covered):
            missing.append(i)
            if p["type"] in (1, 2, 0x61000000, 0x61000010):
                raise ValueError(f"required segment {i} is unavailable")
    return elf, header, ph, segments, missing


def sfo(data):
    magic, version, keys, values, count = unpack("<4sIIII", data, 0)
    if magic != b"\0PSF":
        raise ValueError("bad SFO signature")
    result = {}
    for i in range(count):
        key, fmt, size, capacity, off = unpack("<HHIII", data, 20 + i * 16)
        k = data[keys + key:data.index(0, keys + key)].decode()
        v = span(data, values + off, size)
        result[k] = struct.unpack("<I", v)[0] if fmt == 0x404 else v.rstrip(b"\0").decode("utf8", "replace")
    return result


def nid(name):
    salt = bytes.fromhex("518d64a635ded8c1e6b039b1c3e55230")
    digest = hashlib.sha1(name.encode("ascii") + salt).digest()[:8][::-1]
    return base64.b64encode(digest).decode().rstrip("=").replace("/", "-")


def encode_id(value):
    alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-"
    result = alphabet[value & 63]
    value >>= 6
    while value:
        result = alphabet[value & 63] + result
        value >>= 6
    return result


def inspect_libc(path):
    source = path.read_bytes()
    elf, header, ph, _, missing = parse_self(source)
    dynamic = next(p for p in ph if p["type"] == 2)
    tags = dict(unpack("<QQ", elf, pos) for pos in
                range(dynamic["offset"], dynamic["offset"] + dynamic["filesz"], 16))
    lib = next(p for p in ph if p["type"] == 0x61000000)
    blob = span(elf, lib["offset"], lib["filesz"])
    strings = span(blob, tags[0x61000035], tags[0x61000037])
    syms = span(blob, tags[0x61000039], tags[0x6100003f])
    evidence = {"sha256": hashlib.sha256(source).hexdigest(), "init_env_is_ret": False}
    for pos in range(0, len(syms), 24):
        name, info, other, section, value, size = unpack("<IBBHQQ", syms, pos)
        span(strings, name, 1)
        symbol = strings[name:strings.index(0, name)].decode("ascii")
        key = symbol.split("#")[0]
        if key not in (nid("_init_env"), nid("_ZNSt8ios_base4InitC1Ev")) or not section or info & 15 != 2:
            continue
        p = next(p for p in ph if p["type"] == 1 and p["flags"] & 1 and p["vaddr"] <= value < p["vaddr"] + p["filesz"])
        code = span(elf, p["offset"] + value - p["vaddr"], size)
        if key == nid("_init_env"):
            evidence.update(symbol=symbol, address=hex(value), size=size, bytes=code.hex(),
                            init_env_is_ret=code == b"\xc3")
        else:
            evidence["ios_base_init"] = dict(symbol=symbol, address=hex(value), size=size,
                                             code_sha256=hashlib.sha256(code).hexdigest(),
                                             name="_ZNSt8ios_base4InitC1Ev")
    return evidence


def module(path):
    source = path.read_bytes()
    elf, header, ph, _, missing = parse_self(source)
    dp = next(p for p in ph if p["type"] == 2)
    dynamic = []
    for pos in range(dp["offset"], dp["offset"] + dp["filesz"], 16):
        tag, value = unpack("<QQ", elf, pos)
        if not tag:
            break
        dynamic.append((tag, value))
    tags = dict(dynamic)
    lp = next(p for p in ph if p["type"] == 0x61000000)
    blob = span(elf, lp["offset"], lp["filesz"])
    strings = span(blob, tags[0x61000035], tags[0x61000037])

    def string(offset):
        span(strings, offset, 1)
        return strings[offset:strings.index(0, offset)].decode("ascii")

    libraries, modules = {}, {}
    for tag, value in dynamic:
        if tag in (0x61000013, 0x61000015, 0x6100000d, 0x6100000f):
            table = libraries if tag in (0x61000013, 0x61000015) else modules
            key = encode_id(value >> 48)
            identity = (string(value & 0xffffffff), (value >> 32) & 65535)
            if key in table and table[key] != identity:
                raise ValueError("conflicting module/library IDs")
            table[key] = identity

    def identity(name):
        parts = name.split("#")
        if len(parts) != 3:
            return None
        n, lib, mod = parts
        return (n, libraries[lib], modules[mod])

    symbols = []
    table = span(blob, tags[0x61000039], tags[0x6100003f])
    for pos in range(0, len(table), 24):
        n, info, other, section, value, size = unpack("<IBBHQQ", table, pos)
        name = string(n)
        symbols.append(dict(name=name, type=info & 15, binding=info >> 4, section=section,
                            value=value, size=size, identity=identity(name) if name else None))

    relocations = []
    for ot, st in ((0x61000029, 0x6100002d), (0x6100002f, 0x61000031)):
        table = span(blob, tags[ot], tags[st])
        for pos in range(0, len(table), 24):
            target, info, addend = unpack("<QQq", table, pos)
            relocations.append((target, info & 0xffffffff, info >> 32, addend))

    return dict(elf=elf, header=header, ph=ph, tags=tags, symbols=symbols, relocs=relocations,
                identity=identity, libraries=libraries, modules=modules,
                sha256=hashlib.sha256(source).hexdigest(), missing=missing)


def patch_fs_loads(image, ph, base):
    patched = 0
    for p in ph:
        if p["type"] != 1 or not p["flags"] & 1:
            continue
        start, end = base + p["vaddr"], base + p["vaddr"] + p["filesz"]
        at = image.find(FS_LOAD, start, end)
        while at >= 0:
            image[at] = 0x65
            patched += 1
            at = image.find(FS_LOAD, at + len(FS_LOAD), end)
    return patched


def prepare_base(game: Path, out: Path):
    source = (game / "eboot.bin").read_bytes()
    elf, header, ph, segments, missing = parse_self(source)
    loads = [p for p in ph if p["type"] in (1, 0x61000010)]

    def mapped(addr, size=8):
        return any(p["vaddr"] <= addr and addr + size <= p["vaddr"] + p["memsz"] for p in loads)

    size = max(p["vaddr"] + p["memsz"] for p in loads)
    if size > 512 * 1024 * 1024 or not mapped(header[4], 1):
        raise ValueError("invalid memory image")
    image = bytearray(size)
    for p in loads:
        if p["filesz"] > p["memsz"]:
            raise ValueError("segment file size exceeds memory size")
        image[p["vaddr"]:p["vaddr"] + p["filesz"]] = span(elf, p["offset"], p["filesz"])

    dp = next(p for p in ph if p["type"] == 2)
    dyn = []
    for pos in range(dp["offset"], dp["offset"] + dp["filesz"], 16):
        tag, value = unpack("<QQ", elf, pos)
        if tag == 0:
            break
        dyn.append((tag, value))
    tags = dict(dyn)
    lib = next(p for p in ph if p["type"] == 0x61000000)
    blob = span(elf, lib["offset"], lib["filesz"])
    strings = span(blob, tags[0x61000035], tags[0x61000037])

    def string(off):
        span(strings, off, 1)
        return strings[off:strings.index(0, off)].decode("ascii")

    syms = span(blob, tags[0x61000039], tags[0x6100003f])
    if len(syms) % 24:
        raise ValueError("bad symbol table size")
    symbols = []
    for pos in range(0, len(syms), 24):
        name, info, other, shndx, value, sz = unpack("<IBBHQQ", syms, pos)
        symbols.append(dict(name=string(name), type=info & 15, section=shndx, value=value, size=sz))

    relocs, counts, imports = [], collections.Counter(), {}
    for offset_tag, size_tag in ((0x61000029, 0x6100002d), (0x6100002f, 0x61000031)):
        table = span(blob, tags[offset_tag], tags[size_tag])
        if len(table) % 24:
            raise ValueError("bad relocation table size")
        for pos in range(0, len(table), 24):
            target, info, addend = unpack("<QQq", table, pos)
            kind, sym = info & 0xffffffff, info >> 32
            counts[kind] += 1
            if not mapped(target):
                raise ValueError(f"relocation outside mapped segments: {target:#x}")
            if kind == 8:
                relocs.append((target, 0, addend, 0))
            elif kind in (1, 6, 7):
                symbol = symbols[sym]
                if symbol["section"]:
                    if symbol["section"] == 0xfff1:
                        struct.pack_into("<Q", image, target, symbol["value"] + addend)
                    else:
                        relocs.append((target, 0, symbol["value"] + addend, 0))
                else:
                    if sym not in imports:
                        imports[sym] = len(imports)
                    kind = 2 if symbol["type"] == 1 else 1
                    if (kind == 1 and addend) or not 0 <= addend < 4096:
                        raise ValueError("unsupported import addend")
                    relocs.append((target, kind, imports[sym], addend))
            else:
                raise ValueError(f"unsupported relocation {kind}")

    names = [symbols[i]["name"] for i in imports]
    libc_path = game / "sce_module" / "libc.prx"
    libc_evidence = inspect_libc(libc_path) if libc_path.exists() else {"init_env_is_ret": True}

    out.mkdir(parents=True, exist_ok=True)
    with (out / "boot.bin").open("wb") as f:
        f.write(struct.pack("<8sQQQQQQ", b"RCPROBE2", size, header[4], len(loads), len(relocs), len(names),
                            int(libc_evidence["init_env_is_ret"])))
        for p in loads:
            f.write(struct.pack("<QQQ", p["vaddr"], p["memsz"], p["flags"]))
        for name in names:
            encoded = name.encode()
            if len(encoded) >= 128:
                raise ValueError("import name too long")
            f.write(encoded.ljust(128, b"\0"))
        for relocation in relocs:
            f.write(struct.pack("<QQqq", *relocation))
        f.write(image)

    report = dict(source_sha256=hashlib.sha256(source).hexdigest(), source_bytes=len(source),
                  entry=hex(header[4]), image_bytes=size, program_headers=ph, self_segments=segments,
                  unavailable_metadata_headers=missing, needed=[string(v) for t, v in dyn if t == 1],
                  relocation_counts=dict(counts), import_count=len(names), imports=names,
                  libc_evidence=libc_evidence)
    (out / "analysis.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    return size, header[4], len(names), sum(counts.values())


def link_probe(game: Path, out: Path, module_names=DEFAULT_MODULES):
    main = module(game / "eboot.bin")
    raw = (out / "boot.bin").read_bytes()
    magic, size, entry, ns, nr, ni, flags = unpack("<8s6Q", raw, 0)
    if magic not in (b"RCPROBE2", b"BBPROBE2"):
        raise ValueError("linker expects freshly prepared RCPROBE2/BBPROBE2")
    pos = 56
    segments = [unpack("<3Q", raw, pos + i * 24) for i in range(ns)]
    pos += ns * 24
    names = [span(raw, pos + i * 128, 128).split(b"\0", 1)[0].decode() for i in range(ni)]
    pos += ni * 128
    relocs = [unpack("<QQqq", raw, pos + i * 32) for i in range(nr)]
    pos += nr * 32
    image = bytearray(span(raw, pos, size))
    if pos + size != len(raw):
        raise ValueError("unexpected boot trailer")

    identities = {main["identity"](name): i for i, name in enumerate(names)}
    main_libraries = {identity: key for key, identity in main["libraries"].items()}
    main_modules = {identity: key for key, identity in main["modules"].items()}

    def imported(symbol):
        key = symbol["identity"]
        if key not in identities:
            n, lib, mod = key
            name = (f"{n}#{main_libraries[lib]}#{main_modules[mod]}"
                    if lib in main_libraries and mod in main_modules else f"{n}#{lib[0]}")
            identities[key] = len(names)
            names.append(name)
        return identities[key]

    exports, by_nid = {}, collections.defaultdict(list)
    table = []
    base = (size + 65535) & ~65535
    fs_patched = patch_fs_loads(image, main["ph"], 0)
    tls_module = 2

    for filename in module_names:
        m = module(game / "sce_module" / filename)
        loads = [p for p in m["ph"] if p["type"] in (1, 0x61000010)]
        modsize = max(p["vaddr"] + p["memsz"] for p in loads)
        if base + modsize > 512 * 1024 * 1024:
            raise ValueError("linked image exceeds probe limit")
        image.extend(bytes(base + modsize - len(image)))

        def mapped(address, length=8, loads=loads):
            return any(p["vaddr"] <= address and address + length <= p["vaddr"] + p["memsz"] for p in loads)

        for p in loads:
            if p["filesz"] > p["memsz"]:
                raise ValueError(f"{filename}: invalid segment size")
            image[base + p["vaddr"]:base + p["vaddr"] + p["filesz"]] = span(m["elf"], p["offset"], p["filesz"])
            segments.append((base + p["vaddr"], p["memsz"], p["flags"]))

        tls = next((p for p in m["ph"] if p["type"] == 7), None)
        module_id = 0
        if tls:
            if tls["filesz"] > tls["memsz"] or not mapped(tls["vaddr"], tls["memsz"]):
                raise ValueError(f"{filename}: unsupported TLS layout")
            module_id = tls_module
            tls_module += 1

        tls_relocations = 0
        for target, kind, symid, addend in m["relocs"]:
            if not mapped(target):
                raise ValueError(f"{filename}: relocation outside image {target:#x}")
            target += base
            if kind == 8:
                relocs.append((target, 0, base + addend, 0))
            elif kind == 16:
                symbol = m["symbols"][symid]
                if symbol["name"] or symbol["type"] != 3 or addend or not module_id:
                    raise ValueError(f"{filename}: unsupported external TLS relocation")
                struct.pack_into("<Q", image, target, module_id)
                tls_relocations += 1
            elif kind in (1, 6, 7):
                symbol = m["symbols"][symid]
                if symbol["section"]:
                    if symbol["section"] == 0xfff1:
                        struct.pack_into("<Q", image, target, symbol["value"] + addend)
                    else:
                        relocs.append((target, 0, base + symbol["value"] + addend, 0))
                elif not symbol["identity"] and symbol["binding"] == 2:
                    struct.pack_into("<Q", image, target, 0)
                else:
                    rk = 2 if symbol["type"] == 1 else 1
                    if (rk == 1 and addend) or not 0 <= addend < 4096:
                        raise ValueError(f"{filename}: unsupported import addend")
                    relocs.append((target, rk, imported(symbol), addend))
            else:
                raise ValueError(f"{filename}: unsupported relocation type {kind}")

        count = 0
        for s in m["symbols"]:
            if s["section"] and s["binding"] in (1, 2) and s["identity"] and s["type"] in (1, 2):
                if not mapped(s["value"], max(1, s["size"])):
                    raise ValueError(f"{filename}: export outside load segments")
                if s["identity"] in exports:
                    raise ValueError(f"{filename}: ambiguous export")
                entry_value = (base + s["value"], 2 if s["type"] == 1 else 1, filename)
                exports[s["identity"]] = entry_value
                by_nid[(s["identity"][0], s["identity"][1][0])].append(entry_value)
                count += 1

        fs_patched += patch_fs_loads(image, m["ph"], base)
        table.append(dict(file=filename, base=base, size=modsize, init=base + m["tags"].get(12, 0),
                          tls_address=base + tls["vaddr"] if tls else 0, tls_memsz=tls["memsz"] if tls else 0,
                          tls_filesz=tls["filesz"] if tls else 0, tls_module=module_id,
                          tls_relocations=tls_relocations, exports=count, sha256=m["sha256"]))
        base = (base + modsize + 65535) & ~65535

    bindings, unresolved = [], []
    for identity, index in identities.items():
        found = exports.get(identity)
        if not found and identity and identity[1][0] == "libSceLibcInternal":
            candidates = by_nid.get((identity[0], "libc"), [])
            found = candidates[0] if len(candidates) == 1 else None
        if found:
            bindings.append((index, found[0], found[1]))
        else:
            unresolved.append(names[index])

    main_tls = next((p for p in main["ph"] if p["type"] == 7), None)
    main_tls_values = (main_tls["vaddr"], main_tls["filesz"], main_tls["memsz"], main_tls["align"]) if main_tls else (0, 0, 0, 0)
    if main_tls and (main_tls["filesz"] > main_tls["memsz"] or main_tls["memsz"] > 1024 * 1024
                     or main_tls["vaddr"] + main_tls["filesz"] > size):
        raise ValueError("unsupported eboot TLS layout")
    procparam = next(p for p in main["ph"] if p["type"] == 0x61000001)

    with (out / "gamecore.so").open("wb") as f:
        f.write(struct.pack("<8s6Q", b"RCPROBE5", len(image), entry, len(segments), len(relocs), len(names), flags))
        f.write(struct.pack("<Q", procparam["vaddr"]))
        f.write(struct.pack("<4Q", *main_tls_values))
        f.write(struct.pack("<Q", len(table)))
        for t in table:
            f.write(struct.pack("<7Q", t["base"], t["size"], t["init"], t["tls_address"], t["tls_memsz"],
                                t["tls_filesz"], t["tls_module"]))
        f.write(struct.pack("<Q", len(bindings)))
        for binding in bindings:
            f.write(struct.pack("<3Q", *binding))
        for segment in segments:
            f.write(struct.pack("<3Q", *segment))
        for name in names:
            if len(name.encode()) >= 128:
                raise ValueError("name too long")
            f.write(name.encode().ljust(128, b"\0"))
        for relocation in relocs:
            f.write(struct.pack("<QQqq", *relocation))
        f.write(image)

    report = dict(modules=[{k: (hex(v) if k in ("base", "init", "tls_address") else v) for k, v in t.items()} for t in table],
                  bindings=len(bindings), imports=len(names), fs_loads_patched=fs_patched,
                  main_tls=dict(zip(("vaddr", "filesz", "memsz", "align"), main_tls_values)),
                  unresolved_imports=unresolved)
    (out / "link.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return table, len(bindings), len(unresolved), fs_patched


def write_rcps4_meta(game: Path, out: Path, module_names=DEFAULT_MODULES):
    meta = []
    for filename in module_names:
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


def write_content_bin(game: Path, out: Path, info: dict):
    # content.bin: AppContent profile (RCCONT01 + sku 3 + sfo user params)
    params = [info.get(f"USER_DEFINED_PARAM_{i}", 0) for i in range(1, 5)]
    (out / "content.bin").write_bytes(struct.pack("<8s5I", b"RCCONT01", 3, *params))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game", type=Path, help="Path to decrypted CUSA01073 game directory")
    parser.add_argument("out", type=Path, nargs="?", default=Path("."), help="Output directory (default: current directory)")
    args = parser.parse_args()

    game = args.game.resolve()
    out = args.out.resolve()

    if not (game / "eboot.bin").is_file():
        sys.exit(f"[ERROR] eboot.bin not found in {game}")

    sfo_path = game / "sce_sys" / "param.sfo"
    info = sfo(sfo_path.read_bytes()) if sfo_path.is_file() else {}
    title = info.get("TITLE_ID", "UNKNOWN")
    title_name = info.get("TITLE", "Ratchet & Clank")

    print(f"=== ReCasted Offline Preparation ===")
    print(f"Target: {title_name} [{title}]")

    # Informative check: do not exit on non-standard dumps
    if title != "CUSA01073":
        print(f"[NOTICE] Title ID '{title}' differs from expected 'CUSA01073'. Proceeding anyway.")

    # Image hash check
    elf, header, ph, _, _ = parse_self((game / "eboot.bin").read_bytes())
    loads = [p for p in ph if p["type"] in (1, 0x61000010)]
    image = bytearray(max(p["vaddr"] + p["memsz"] for p in loads))
    for p in loads:
        image[p["vaddr"]:p["vaddr"] + p["filesz"]] = span(elf, p["offset"], p["filesz"])
    image_hash = hashlib.sha256(image).hexdigest()

    if image_hash == REFERENCE_IMAGE_SHA256:
        print(f"[OK] Verified reference CUSA01073 v1.09 image (SHA256: {image_hash[:12]}...)")
    else:
        print(f"[INFO] Image SHA256: {image_hash[:12]}... (custom or modified dump; proceeding)")

    # 1. Base boot.bin preparation (RCPROBE2)
    print("Preparing base boot image (RCPROBE2)...")
    size, entry, num_imports, num_relocs = prepare_base(game, out)
    print(f"  Entry: {entry:#x} | Size: {size:,} bytes | Imports: {num_imports} | Relocations: {num_relocs:,}")

    # 2. Module linking (RCPROBE5)
    print("Linking system modules (RCPROBE5)...")
    table, num_bindings, num_unresolved, fs_patched = link_probe(game, out)
    summary = ", ".join(f"{t['file']}@{t['base']:#x}" for t in table)
    print(f"  Linked modules: {summary}")
    print(f"  Native bindings: {num_bindings} | Host imports: {num_unresolved} | fs->gs patched: {fs_patched}")

    # 3. rcps4-link.json init arrays
    write_rcps4_meta(game, out)

    # 4. content.bin AppContent profile
    write_content_bin(game, out, info)

    print(f"\n[SUCCESS] Successfully generated boot assets in {out}:")
    print(f"  - {out / 'gamecore.so'}")
    print(f"  - {out / 'content.bin'}")
    print(f"  - {out / 'rcps4-link.json'}")


if __name__ == "__main__":
    main()
