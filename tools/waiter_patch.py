#!/usr/bin/env python3
"""Regenerate waiter_only.bin: the standard 1-byte rcps4 patch.

Flips the new-game progress-waiter je->jne at eboot RVA 0x175d994
(spin while slot==const becomes exit-when-equal = don't wait for the
late/missing job-slot write). Bisected 2026-10-17: the 6 vault-loader NOPs
of flip7.bin are vestigial for this path; this byte alone is load-bearing
(proven 3x: file patch + 2 live in-place patches of hung processes).
Root: dispatch/reset-vs-wait race on the slot arena under our thread timing;
see docs/HANDOFF.md (waiter debt). Usage:
  python3 tools/waiter_patch.py [/tmp/opencode/waiter_only.bin]
Format: BBPATCH2 (see apply_patches in src/loader/probe.c).
"""
import struct
import sys

BASE = 0x400000
WAITER_JE_RVA = 0x175D994
JNE = 0x75  # je (0x74) -> jne

out = sys.argv[1] if len(sys.argv) > 1 else "/tmp/opencode/waiter_only.bin"
with open(out, "wb") as f:
    f.write(b"BBPATCH2")
    f.write(struct.pack("<Q", BASE))
    f.write(struct.pack("<Q", 1))
    f.write(struct.pack("<Q", WAITER_JE_RVA))
    f.write(struct.pack("<Q", 1))
    f.write(bytes([JNE]))
print("wrote", out)
