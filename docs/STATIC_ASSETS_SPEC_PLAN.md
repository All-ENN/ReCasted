# Ratchet & Clank (CUSA01073) — Static Shaders and Textures: SPEC + PLAN

> Status: implementation draft. Source of truth is `TOC/DAG`; `layout.csv` is cross-check only.
> Donor projects (Rift Apart TOC/DAG/DAT1 + swizzle half-project) will be added to the repo — fill in paths in §7.

## 0. Goal

Remove runtime guessing from the GPU translator (address+hash, `SRT walker`, `CE on CPU`,
`PendingWriteOverlaps`, in-frame compilation) — exactly steps 4-5 of
`external/bloodborne_pc/docs/EMULATION_REMOVAL_PLAN.ru.md`:

* step 4 "Textures as objects": the image is created at load time (`Gnm::Texture::init*`), not guessed by address; assets are linear ahead of time;
* step 5 "Shaders ahead of time": all GCN → SPIR-V at install time, no in-game compilation.

The consumer is the local launcher at rebuild time: bytes are twisted directly during
`elf`/shader rebuild (game copies are expendable). No bulk dump of all ~42k textures —
most formats are still unknown (only BC7/`_c` confirmed); the pipeline is an on-demand
library (given `Asset Path` → linear bytes + descriptor), verified on samples.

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
* Containers (verified 2026-10-16, not from the Rift donor):
  * `toc`: 8-byte header (`magic 0x77AF12AF` LE, `u32` uncompressed size), payload from +8.
    `dag`: 12-byte header (`magic 0x891F77AF` LE, `u32` uncompressed size, `u32` compressed size = filesize−12).
  * Payloads are sync-flushed `zlib` (valid `78 da` header, but end with a non-final empty stored
    block and no Adler32) — one-shot `zlib.decompress` fails; use streaming inflate and verify
    `len(out) == u32 at +4`, or `zlib.decompress(raw[off+2:] + b'\x01\x00\x00\xff\xff', -15)`.
  * Decompressed payloads are `DAT1`: `toc` = `ArchiveTOC`, 6 sections (spans `0xEDE8ADA9` 144×8B;
    ids `0x506D7B8A` 194,434×u64; meta `0x65BCF461` 194,434×12B `[flags,size,dupeIdx]`;
    dupe `0xDCD720B5` 244,663×8B `[archiveId,offset]` — NOT 1:1, indirect via `meta[i][2]`;
    filemeta `0x398ABFF0` 49×24B `[u32,u32,name8,extra8]` matching `chunkmap.txt`;
    unknown `0x6D921D7B` 214 u32). `dag` = `DependencyDag`, 5 sections (ids `0x933C0D32` 127,774×u64;
    names `0xD101A6CC` absolute blob offsets; types `0x7A0266BC` u8, top `19→lightgrid`,
    `10→texture`; plus extras `0xBC91D1CC` and `0xF958372E` for related-path links).
  * `dag` stores *source* paths (`*.texture`); `*.built` paths exist only in `layout.csv`.
* Diffs vs ReMoon's parser (`toc_parser.cpp:87-104`, `dag_parser.cpp`): tolerant inflate required;
  TOC dupe table needs indirection; filemeta entries are 24B, not 72/66; DAG has 5 sections, not 3.

## 3. Chunk containers and compression

* Chunks have NO header — byte 0 is the first asset's first byte (tiny `.zone` manifests at offset 0
  look like a header but aren't; `layout.csv` rows chain exactly, e.g. `0+123=123`). No `DSAR` magic
  anywhere (one false positive inside compressed payload); ReMoon's DSAR branch never fires and its
  raw fallback is coincidentally the correct op: `slice = seek(Archive File, Segment Offset); read(File Size)`.
  Assets are back-to-back, no padding. `a00s*.us` audio needs no de-chunking (plain `RIFF WAVE`).
* Per-asset compression: `zlib` for `TOC/DAG` (see §2), `LZ4` (`lz4.block`, explicit uncompressed size)
  for `.built` (`blob[0x24:]`, size `header[0x04]+header[0x08]`) and `.stream` (whole file, no header).
  Verified on beacon `qrt_arch_clank_trims_02_n.texture`: `g00s000+11810539/19125` → type `0x8C4B013D`,
  `h04=84 + h08=89088` → 89,172B: `DAT1(84B, sec 0x4EDE3593)` + pixels; descriptor `full 1024×1024`,
  `built 256×256`, `fmt 13 (BC7)`; `g00s002+827722527/93888` → 1,310,720B = mip0+mip1 (1024²+512²).
* Caveat: patch overlays `p000035-048` have 0 rows in `layout.csv` — indexed elsewhere (likely `TOC`/`DAG`
  deltas). Do not trust patch offsets until that index is resolved.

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
4. **Deswizzle:** `swizzle.py` + donor golden test; verify on BC7 samples only
  (`ratchet_body_c` chain already reproduces `Texture_Format.md` byte-exact:
  built px 351,232, stream 5,242,880). No bulk runs — other formats are unknown.
5. **Shaders:** `OrbShdr` extractor → batch into `sirit`/shadPS4 → SPIR-V cache; metric is 0 in-frame compilations on the test scene.
6. **bbport-model integration:** textures as objects (`Texture::init*`), shaders ahead of time; measure drops on camera movement (before: `V#` misses / 100KB CE-ring overwrite, `ObtainBuffer ~0.57µs`).
7. **Cleanup:** drop the `layout.csv` dependency from the prod pipeline, keep it for tests only.

## 9. Acceptance criteria

* The `TOC/DAG` parser covers the 247k `layout.csv` rows with no `File Size/Offset` mismatches (PlayGo duplicates count as normal).
* `DAT1 single + double` assemble and deswizzle on BC7 samples; golden test is green.
  Bulk extraction of all textures is explicitly out of scope (formats unknown, no photo album).
* All `OrbShdr` blobs from chunks + elf convert to SPIR-V offline; the runtime compiles nothing in-frame.
* Net fluff (`Np*/Http/Ssl/...`) is stubbed or covered by FSELF sprx — separate track, not an asset blocker.
