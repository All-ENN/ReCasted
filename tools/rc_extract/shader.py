"""Orbis (PSSL/GCN) shader inventory + extraction.

Blob layout (verified on CUSA01073 eboot):
  [BEEB03FF token][u32 N][fetch/header data][body ... s_endpgm][pad][BinaryInfo]
BinaryInfo (28B) sits at token+(N+1)*8 (branch target, AFTER the body);
BinaryInfo.length covers [token, s_endpgm].

llvm-objdump does not know OrbShdr: wrap the blob in a minimal ELF64
(EM_AMDGPU) and disassemble with:
  llvm-objdump -d --triple=amdgcn --mcpu=gfx802 <blob>.elf
NOTE: LLVM 22 has no disassembler for gfx70x (CIK/Liverpool class);
gfx802/gfx810 decode identically here and are fine for reading.
"""

import struct

TOKEN = struct.pack("<I", 0xBEEB03FF)
SIG = b"OrbShdr"


def scan(data: bytes):
    """Yield dicts: off (token), n, info_off, length, typ, uhash."""
    out = []
    i = 0
    while True:
        i = data.find(TOKEN, i)
        if i < 0:
            break
        n = struct.unpack_from("<I", data, i + 4)[0]
        info = i + (n + 1) * 8
        if data[info:info + 7] == SIG:
            bits = struct.unpack_from("<I", data, info + 8)[0]
            out.append({
                "off": i, "n": n, "info_off": info,
                "length": (bits >> 8) & 0xFFFFFF,
                "typ": (bits >> 2) & 0xF,
                "uhash": struct.unpack_from("<Q", data, info + 16)[0],
            })
        i += 4
    return out


def extract(data: bytes, blob: dict) -> bytes:
    span = data[blob["off"]:blob["off"] + blob["length"]]
    assert span[:4] == TOKEN, "token mismatch"
    return span


def wrap_elf(code: bytes) -> bytes:
    """Minimal ELF64-LE, EM_AMDGPU, one .text section (for llvm-objdump -d)."""
    shstr = b"\x00.text\x00.shstrtab\x00"
    hsize, shsize = 64, 64
    text_off = hsize
    shstr_off = text_off + len(code)
    shstr_off += (8 - shstr_off % 8) % 8
    shoff = shstr_off + len(shstr)
    shoff += (8 - shoff % 8) % 8
    eh = struct.pack("<16sHHIQQQIHHHHHH",
                     b"\x7fELF\x02\x01\x01" + b"\x00" * 9,
                     3, 224, 1, 0, 0, shoff, 0,
                     hsize, 0, 0, shsize, 3, 2)
    blob = bytearray(shoff + 3 * shsize)
    blob[0:len(eh)] = eh
    blob[text_off:text_off + len(code)] = code
    blob[shstr_off:shstr_off + len(shstr)] = shstr
    sh = lambda *a: struct.pack("<IIQQQQIIQQ", *a)  # noqa: E731
    blob[shoff:shoff + shsize] = sh(0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
    blob[shoff + shsize:shoff + 2 * shsize] = sh(
        1, 1, 0x6, 0, text_off, len(code), 0, 0, 16, 0)
    blob[shoff + 2 * shsize:shoff + 3 * shsize] = sh(
        7, 3, 0, 0, shstr_off, len(shstr), 0, 0, 1, 0)
    return bytes(blob)


if __name__ == "__main__":
    import collections
    import sys
    data = open(sys.argv[1], "rb").read()
    blobs = scan(data)
    print(f"blobs: {len(blobs)}, unique hashes: {len({b['uhash'] for b in blobs})}")
    print("types:", dict(collections.Counter(b["typ"] for b in blobs)))
    ls = sorted(b["length"] for b in blobs)
    print(f"length min/med/max: {ls[0]} {ls[len(ls)//2]} {ls[-1]}")
