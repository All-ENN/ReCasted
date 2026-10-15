# Ratchet & Clank (CUSA01073) — Static Shaders and Textures: SPEC + PLAN

> Status: implementation draft. Source of truth is `TOC/DAG`; `layout.csv` is cross-check only.
> Donor projects (Rift Apart TOC/DAG/DAT1 + swizzle half-project) will be added to the repo — fill in paths in §7.

## 0. Goal

Remove runtime guessing from the GPU translator (address+hash, `SRT walker`, `CE on CPU`,
`PendingWriteOverlaps`, in-frame compilation) — exactly steps 4-5 of
`external/bloodborne_pc/docs/EMULATION_REMOVAL_PLAN.ru.md`:

* step 4 "Textures as objects": the image is created at load time (`Gnm::Texture::init*`), not guessed by address; assets are linear ahead of time;
* step 5 "Shaders ahead of time": all GCN → SPIR-V at install time, no in-game compilation.

Verified: `external/bloodborne_pc/scripts/prepare.py` is generic.
`BB_SKIP_GAME_CHECK=1 python3 scripts/prepare.py game/CUSA01073` →
`Ratchet & Clank™ | entry=0x1f70fa0 | image=80,017,808 bytes | 574 imports / 572,932 relocs / 40 needed`,
`libc _init_env RET: True` (`/tmp/opencode/rc_prepare/analysis.json`). The FSELF dump is clean, the code is statically sliceable.

## 1. Inputs

* `game/CUSA01073/eboot.bin` 73M, SELF → ELF at `0x160` (`OSABI=9 FreeBSD, machine=62 x86-64`), FSELF dump, 421k `strings`.
* `game/CUSA01073/asset_archive/`: 27G. `g00s000..g13s000` + `a00s003.us..a00s020.tr` (audio, `a00s003.us` is plain `RIFF WAVE`) + `p000035-048` + `toc 2.9M` + `dag 3.3M` + `layout.csv 40M / 247,358 rows` + `chunkmap.txt` + `archive_input.json (Platform: orbis)`.
* `game/CUSA01073/sce_module/`: only 3 prx (`libc, libSceFios2, libSceNpToolkit`). Everything else is statically linked into the eboot, 40 `DT_NEEDED`.
* `layout.csv` columns: `Asset Path, Built Path, Install Bucket, File Size, Asset Type, Built Type, Language, Always Loaded, Key Asset, RefHash, RefCount, Archive File, Segment Offset`.
  Distribution: `wem 124873, texture 42322, material 20710, model 15131, ...` Path duplicates `14838` (PlayGo duplication of one asset across chunks), texture duplicates `5426`.

## 2. Source decision: TOC/DAG primary

* The honest option. `TOC`/`DAG` describe asset strings plus a dedicated type byte — the parser must read that byte, not guess from the extension.
* `layout.csv` is the lazy path, cross-check and debug only: `Archive File + Segment Offset + File Size` must match the `TOC/DAG` parse. Mismatches go to the log with `RefHash` and paths.
* `toc/dag` format (observed): 8-byte header (`toc: af12af77...`, `dag: af771f89...`) + `zlib` stream (`78 da...`), then tables. Take the exact field layout from the Rift project (§7), including the list of fields that break when switching `GDeflate → LZ4`.

## 3. Chunk containers and compression

* Chunks `g*` are a custom container (`g00s000: b74d5e20...`, `g00s001: 4b423266...`). Bulk payload is `LZ4` (on PC the Rift project uses `GDeflate`).
* Decompression: `zlib` for `TOC/DAG`, `LZ4` for `.built/.stream` segments. Detect by block magic + `File Size` from `TOC/DAG` (uncompressed size).
* Record in code which Rift-parser fields break when swapping the decompressor (offsets, `packed size / unpacked size`, flags) — take from the donor, do not invent.

## 4. DAT1 textures: single / double-span

Model from the Rift project, identical for RCPS4 (except BC block type numbering — out of scope, the engine knows it):

* `single`: one segment, universal `DAT1` (local data header) + payload.
* `double`: same hash (`RefHash`), split by `span` level:
  * `span 0`: header + lower mips (`.built`, small, e.g. `19125` for `qrt_arch_clank_trims_02_n.texture`);
  * `span 1`: upper mips without header, raw payload (`.stream`, large, e.g. `93888` for the same asset).
* Beacon example: `textures\environment\quartu\...\qrt_arch_clank_trims_02_n.texture → orbis/0xb3/0x883c24d8885717b3.built ×18 + .stream ×1`.
* This spec only fixes `span0+span1 → full DAT1 → deswizzle → linear image`. No BC type remapping.

## 5. Swizzle

* Formula plus one assembled-texture example come from the half-project (§7). This spec defines only the interface:
  `deswizzle(tiled GCN, width, height, format, tileMode) → linear`.
* GCN tiling is standard (thin/thick, micro/macro). Confirm the exact RCPS4 `tileMode` against the donor example; implement a separate `swizzle.py` with one golden test ("assemble example → byte-exact").
* Output is linear images for bbport step 4 (create at load time, no address guessing).

## 6. Shaders: all GCN

* Orbis shader magic: `OrbShdr` = `4f 72 62 53 68 64 72` (`gpu/shadps4/video_core/amdgpu/regs_shader.h:16-18`, search `SearchBinaryInfo:224-241`). No Insomniac customization.
* Locations: material graphs (`materialgraph`, `material`) + models (`.built`) + `eboot.elf` (embedded). Take all `vertex/pixel/compute` stages.
* Chain: `TOC/DAG` slice → `LZ4/zlib` → scan for `OrbShdr` → cut by `length:24` from `BinaryInfo:26` + `shader_hash:34` → feed shadPS4 recompiler (`sirit` → SPIR-V) offline → install-time cache.
* First step is inventory: count `OrbShdr` occurrences in chunks and in `eboot.elf`, compare against the runtime PM4 shader count.

## 7. To bring (placeholders)

* `.../rift_toc_dag_dat1/` — Rift Apart project: `TOC/DAG/DAT1` parser, fields, list of fields that break under `LZ4`. Fill in the real path.
* `.../swizzle/` — swizzle formula + 1 assembled texture example (`tiled` input + `linear` output + params). Fill in the real path.
* After that, fill in: exact `TOC/DAG` offsets, `DAT1` header, `tileMode`, `LZ4` variant (block/frame).

## 8. Plan

1. **Inventory (0.5–1 day):** `prepare.py` already ran; count `OrbShdr` in `eboot.elf` and 2–3 chunks; pick 2–3 `double` beacon textures via `layout.csv`; unpack `toc` (skip 8 bytes → `zlib`) and diff 20 rows against `layout.csv`.
2. **TOC/DAG parser:** port the Rift parser, swap `GDeflate → LZ4`, fix broken fields, check the `type byte` + cross-check with `layout.csv` (100% `Archive File/Offset/Size` match on a 10k sample).
3. **DAT1 slicer:** `single` and `span0+span1` assembly, hash validation, `.dat1.raw` output.
4. **Deswizzle:** `swizzle.py` + donor golden test; run over 100 textures, eyes + hash.
5. **Shaders:** `OrbShdr` extractor → batch into `sirit`/shadPS4 → SPIR-V cache; metric is 0 in-frame compilations on the test scene.
6. **bbport-model integration:** textures as objects (`Texture::init*`), shaders ahead of time; measure drops on camera movement (before: `V#` misses / 100KB CE-ring overwrite, `ObtainBuffer ~0.57µs`).
7. **Cleanup:** drop the `layout.csv` dependency from the prod pipeline, keep it for tests only.

## 9. Acceptance criteria

* The `TOC/DAG` parser covers the 247k `layout.csv` rows with no `File Size/Offset` mismatches (PlayGo duplicates count as normal).
* `DAT1 single + double` assemble and deswizzle; golden test is green.
* All `OrbShdr` blobs from chunks + elf convert to SPIR-V offline; the runtime compiles nothing in-frame.
* Net fluff (`Np*/Http/Ssl/...`) is stubbed or covered by FSELF sprx — separate track, not an asset blocker.
