# rcps4 runtime

Delta-HLE for Ratchet & Clank PS4 (`RCPS4`, CUSA01073), layered on the
bbport runtime model: the game's x86-64 code runs natively, this runtime
replaces the PS4 system libraries it imports.

Layout is Shad-style: each module is a colocated `name.h` + `name.cpp`
pair, C++20, `#pragma once`, namespace `rcps4::runtime`.

* `rcps4_resolve.h` / `.cpp` — dispatcher skeleton: exact-NID routing per module.
* `import_table.inc` — GENERATED, do not hand-edit. Regenerate with
  `python3 gen_imports.py` (reads the local game dump + ShadPS4 aerolib lists,
  both gitignored). It pins all 574 Ratchet imports with a verdict per symbol:
  `COPY` (take as-is / host libc), `STUB` (offline-console stub),
  `ADAPT` (needs Ratchet-specific behavior), `RESEARCH` (needs real semantics).
* `gpu/` and `launcher/` will sit next to `runtime/` later.
