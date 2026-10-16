# Ratchet & Clank (CUSA01073) — Static Shaders and Textures: SPEC + PLAN

> Status: core chain verified end-to-end on samples (slice → LZ4 → DAT1 → deswizzle byte-exact;
> OrbShdr inventory + llvm read path working). Source of truth is `TOC/DAG`; `layout.csv` is cross-check only.
> Sequencing: this static work feeds the END state (install-time cache for the launcher rebuild).
> The live shader recompiler / game runtime is NOT touched until the integration step (§8.7).
> The recompiler itself needs NO validation (proven by a full playthrough on ShadPS4) —
> the main track of this plan is the relinker + the runtime (§8.5–§8.7).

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

## 5. Swizzle — VERIFIED

* Tiling: 8×8 BC-block micro-tiles in raster order, blocks inside in Morton/Z-order (X-major),
  exactly as `external/texture-doc/Texture_Format.md` claims. Proven byte-exact:
  `detile(ratchet_body_c stream mip0)` == `ratchet_BC7_tile8x8_morton.dds` payload (4,194,304B).
* Implementation `tools/rc_extract/deswizzle.py` (`detile`/`retile`, numpy). Hard lessons:
  * direction is scatter — `out[perm] = data`, NOT `data[perm]` (a roundtrip test does NOT catch
    the inversion; only the golden comparison does);
  * detile ONE mip at a time (a `.built` pixel blob is a mip chain + padding, e.g. 1,680B trailing);
  * `texture2ddecoder.decode_bc7` yields bytes in BGR order — swap R↔B for PNG/DDS viewing.

## 6. Shaders — ELF INVENTORY DONE, GRAPH CORPUS NEXT

* Orbis shader magic: `OrbShdr` = `4f 72 62 53 68 64 72` (`gpu/shadps4/video_core/amdgpu/regs_shader.h:16-18`, search `SearchBinaryInfo:224-241`). No Insomniac customization.
* Blob layout (measured): `[BEEB03FF token][u32 N][fetch/header data][body … s_endpgm][pad][BinaryInfo]`.
  `BinaryInfo` (28B) sits at `token+(N+1)*8` (branch target, AFTER the body); `length` covers
  `[token, s_endpgm]`. All 604 `eboot.elf` hits resolve to tokens 1:1.
* `eboot.elf` count: 604 blobs, 598 unique `shader_hash`; types `0:378 / 1:147 / 4:71` (+7 misc);
  lengths 20B–16,040B, median ~280B. Type 4 behaves as pixel (sample: `image_gather4` + 2×
  `image_store` + `s_endpgm`). Stage mapping of `.type` is unresolved (shadPS4 ignores it;
  stage comes from pipeline state) — do not rely on it.
* Reading microcode: `llvm-objdump` knows GCN but not `OrbShdr` — wrap the blob with
  `tools/rc_extract/shader.py::wrap_elf` (minimal ELF64, `EM_AMDGPU`) and run
  `llvm-objdump -d --triple=amdgcn --mcpu=gfx802 <blob>.elf` (skip the first 8B token+N;
  header/fetch dwords decode as noise, the body is clean — 5,180B sample: 962 insns, zero `.long` islands).
  Caveat: LLVM 22 ships NO disassembler for gfx70x (Liverpool/CIK class: 700/701/702/704 all fail,
  `gfx800` is not even a name) — `gfx802`/`gfx810` decode identically here and are fine for reading;
  `gfx900` renders `waitcnt`/atomics differently, avoid it.
* This is only the elf-embedded subset. The archive graph corpus (one-shot scan 2026-10-16):
  739 unique `materialgraph` `.built`s (outer type `0x678EFA27`, same 36B+LZ4 framing),
  7,506 `OrbShdr` blobs, **2,577 unique hashes, ZERO overlap with the elf's 598**
  (combined universe: 3,175). Types `0:4358 / 1:2821 / 3,7,8:109 each` (the 109×3 looks like one
  shared trio); lengths 28B–16,164B, median ~3KB (vs ~280B in elf).
  Method note: raw `BEEB03FF` scan overcounts (11,287 hits, 3,772 point out-of-bounds —
  the token dword occurs inside bodies); only `OrbShdr`-anchored parsing counts.

## 7. Open items (donors partly superseded)

* Rift `TOC`/`DAG`/`DAT1` field layout: measured directly (§2) — donor parser no longer needed
  (kept only as a second opinion on `dag` related-path links `0xBC91D1CC`/`0xF958372E`).
* Swizzle golden (`ratchet_BC7_tile8x8_morton.dds`, user-provided, kept out of the repo):
  chain proven byte-exact — closed.
* Still missing: texture `FormatID`s beyond 13 (BC7) — normals/gloss/etc. unknown, do not bulk-extract;
* Still missing: `p000035-048` index (0 rows in `layout.csv`; likely `TOC`/`DAG` deltas).
* Host now has: `lz4` 4.4.5, `texture2ddecoder` 1.0.6 (BGR order!), `numpy`, `llvm-objdump` 22.1.8 + `llvm-mc`.

## 8. Plan (static first, runtime last)

Done: 1 (inventory: `prepare.py`, 604 elf shaders, beacons, `toc` unpack + `layout.csv` diff),
2 (measured `TOC`/`DAG` directly instead of porting), 3 (DAT1 slicer logic proven on samples),
4 (deswizzle byte-exact on BC7). Loader boots the game (2026-10-16, `src/loader/probe.c` +
`src/runtime` + stock objects + real `libbbgpu.so` built on this host after installing
glslang/magic_enum/VMA/Zydis-shim/Khronos headers): libc/Fios2 init return 0 (incl. the
`DT_INIT_ARRAY`/`PREINIT` support added for Sony's newer libc), entry runs, 8 job threads +
Render Thread live, ~3GB direct memory, game files read, GPU inits on Iris Xe, first clean
Gnm/VideoOut calls (`MapComputeQueue=1`, `VideoOutOpen=1`, `RegisterBuffers=0`, traced via
`RC_TRACE_GPU`). Death is inside render init, before the first submit, in two alternating
modes (see below); valgrind/ASan are unusable here (both break the <1TiB low-memory layout). Remaining:

5. **Graph shader corpus:** DONE (one-shot: 7,506 blobs / 2,577 unique, no elf overlap).
6. **Import-coverage gap: MEASURED (2026-10-16).** All 574 eboot imports (+87 linked-PRX
   extras, 661 total) resolved to names (`src/runtime/nid_table.txt`, via ShadPS4 `aerolib.inl`
   + ELF dynamic tables; `#suffixes` are packed lib/module IDs, not names).
   Final distribution (`gen_imports.py` + `import_table.inc`): **Forward 467** (394 stock
   bbport tables via Bloodborne spellings + bbgpu registry as-is — zero changes),
   **Stub 119**, **Copy 64** (20 already native, 32 routed bodies, 4 symbol-forwarded
   (stock-by-NID: Ajm/AudioOut/SaveData — Bloodborne never imports them),
   3 thread-create wrappers (`scePthreadCreate`, `pthread_create`,
   `pthread_create_name_np` — TCB-attach race, see frontier), 1 release-mode
   debug-raise nop, plus PRX-extra trivia), **Research 5** (PlayGo, done),
   **Pending 6** (deliberate traps: Fios FH helpers, unwind/segment-info, gmtime_s).
   Layering rule (no rewrites): bbport `runtime_*.c` are compiled VERBATIM as the base layer;
   `rcps4_resolve` handles only the delta below and everything else falls through to
   bbport's `runtime_resolve` (same chaining pattern as `runtime.c` → … → `bbgpu_resolve`).
   Only Bloodborne hardcodes that break Ratchet are OVERRIDDEN here (user name, `CUSA01073`
   save dirs, content profile, heap sizes, `gpu/games/ratchet.cpp`) — an explicit small list,
   never a fork.
   * COPY as-is: `libc` 43 (host libm/libc: `_FExp/asin/isfinite…` — same pattern as existing
     `memcpy/strlen`; precision risk noted, tonemap-class precedent), `libSceFios2` 4
     (`DHCloseSync/DirectoryCreate/OpDelete/OpGetActualCount` — native PRX already linked,
     just extend `import_names.inc`), `scePadClose`, `sceAudioOutOutputs`,
     `sceUserServiceGetUserName`, `sceAjmBatch*` (2, variants of covered API),
     `sceSaveDataInitialize3/Mount2` (versioned variants), `sceSystemServiceReceiveEvent`.
   * STUB (offline console: harmless failures, no PSN): `libSceNpToolkit` 84 (all C++ ctors/
     allocators/`Future`s for lobby cards — trivial bodies, futures never complete),
     sockets `libkernel`/`libSceNet` (~20: accept/bind/connect/recv… → fail closed),
     `NpTus/NpManager/NpWebApi` (signed-out), `ErrorDialog/SaveDataDialog` (auto-OK, bbport pattern),
     `GameLiveStreaming/VideoRecording` (init-OK/do-nothing). 11 `needed` modules import nothing.
   * ADAPT: collapsed to Forward 2026-10-16 — all 50 Gnm/VideoOut names are registered
     in bbport's vendored shadPS4 with identical NIDs (`NID = f(name)`), so `bbgpu_resolve()`
     takes Ratchet keys as-is (24 matched single-line scan, remaining 26 only looked missing:
     multiline `LIB_FUNCTION`s fooled the first grep). Zero new GPU code; the tier stays empty
     for genuinely new entry points.
     Bloodborne hardcodes → Ratchet values (user name, `CUSA01073` save dirs, content profile,
     heap sizes from `pkg_settings.set`, new `gpu/games/ratchet.cpp` profile).
   * RESEARCH then implement: `PlayGo` 5 — DONE 2026-10-16 (`src/runtime/playgo.h/.cpp`):
     stateless fully-installed semantics (progress 1/1, ETA 0, prefetch OK), chunk ids
     validated against `playgo-chunk.dat` count (71), full ShadPS4 error codes; Ratchet imports
     no Init/Open so no lifecycle state. ShadPS4's fuller version needs its init state and
     does not apply as-is.
7. **Relinker for Ratchet:** `prepare.py` already generic (80MB image OK); link verified 2026-10-16
   (`libc.prx@0x4c50000 + libSceFios2.prx@0x4d50000`, 168 native bindings, main TLS 16/56,
   `fs->gs` patched 2154, no TLS-id overflow — mechanics transfer unchanged).
   Left: Ratchet allow-list in `game_check`, Ratchet patch hooks
   (`patches.py` addresses are Bloodborne-only — FPS/resolution need fresh research, no reuse;
   and `patches.py` takes literal writes only, no mask patches). Per user correction, patch hooks
   here ≈ the standard cosmetic set (offline console just spams HTTP harmlessly); functional routing
   goes through runtime stubs (§8.6 STUB), not patches.
8. **Runtime delta:** implement the §8.6 gap (PlayGo chunk streaming first — the engine streams zones
   from `g*` chunks, not from a monolith), stub the lobby/commerce/social fluff.
9. **bbport-model integration (LAST):** textures as objects (`Texture::init*`), shaders ahead of time
   (cache filled by the proven recompiler, no recompiler changes); only then measure
   camera-movement drops (baseline: `V#` misses / 100KB CE-ring overwrite,
   `ObtainBuffer ~0.57µs`). The live recompiler stays untouched throughout.

## 9. Acceptance criteria

* The `TOC/DAG` parser covers the 247k `layout.csv` rows with no `File Size/Offset` mismatches (PlayGo duplicates count as normal).
* `DAT1 single + double` assemble and deswizzle on BC7 samples; golden test is green
  (`detile` byte-exact vs `ratchet_BC7_tile8x8_morton.dds`).
  Bulk extraction of all textures is explicitly out of scope (formats unknown, no photo album).
* All `OrbShdr` blobs from the elf inventory convert to readable GCN via the `wrap_elf` + `llvm-objdump`
  path; archive graph corpus counted (§8.5), offline SPIR-V batching deferred to the launcher
  rebuild (§8.7: recompiler proven by playthrough, no validation needed).
  The runtime compiles nothing in-frame only after §8.9 — until then the live recompiler is untouched.
* Net fluff (`Np*/Http/Ssl/...`) is stubbed or covered by FSELF sprx — separate track, not an asset blocker.
* Boot frontier (2026-10-16): loader runs the game to render init (see §8 head); death alternates
  between a nil-struct write (`movl $0,0x6224(NULL)` at eboot `0x16ee3aa`, reader `0x16ee3a0`
  ← `0x16f8f39`, writer `0x16ee1c0` ← `0x16f9032` in flag-gated B `0x16f8fb0`) and a later
  host-heap abort. Proven by watcher timeline (`process_vm_readv`, no perturbation): shared u16
  ready-flag `0x4bfcd10` flips `00→01 01` ~0.8s in from another thread; store value `0x804746430`
  observed when the run proceeds. Single CPU biases to SEGV. Check #1 (`0x16f3f50`) identified
  2026-10-16 (ordered gdb tracing, single-CPU deterministic): it inits a render pool with two
  ~0x40000 arena allocs from the RenderAlloc arena (obj `0x48aee80`; name table at `0x2a99ee0`:
  `RenderGateway`, `Render Allocator Overflow`, …) + `memset` + tail chain (`0x1700fb0`,
  returns al). Arena memory = direct allocation type 0 (400MB @ offset 0; obj fields
  `+0x10=0x7fc00000` virtual / `+0x18=0x19000000` committed). Arena created by P1's gate check
  `0x179c5b0` (`AssetHeap`/`DDLHeap`/`DynamicHeap` setup) via `0xe4a6c0`. AUDIT 2026-10-16
  (`runtime_memory.c`, `runtime_mutex.c`, `runtime_thread.c` attr/affinity): HLE memory+sync
  EXONERATED (see above). ROOT-CAUSED + FIXED 2026-10-16 evening: the SEGV was a thread-startup
  race in bbport's `create()` (`runtime_thread.c`): the GuestThread handle is published and
  `create()` returns while the child still has to run `attach()` (which stores `t->tcb`, the
  FIRST word of the handle). Ratchet's render-pool create (eboot `0xe9bd00`, reached from tail
  gate G5 at `0x17010da`) reads handle[0] synchronously and treats NULL as failure → check #1
  fails → B's fail slot (`0x16f9144`) calls A → nil SEGV at `0x16ee3aa`. Proven by 1-byte
  flip-bisect (only the G5 flip converts SEGV→good) and by the fix. FIX (our layer, bbport
  untouched): `scePthreadCreate`/`pthread_create`/`pthread_create_name_np` are now COPY with
  wrappers (`resolve_copy.cpp: create_await_attach`) that yield until the child's TCB lands
  (2s timeout falls back to stock behavior — never a regression). Result: 6/6 SEGV unperturbed
  before → 3/3 past render-init after. Bloodborne never tripped because its engine never reads
  the handle synchronously. New frontier: the host-heap abort right after (sysmodule loads +
  50MB map, pre-first-submit). Evening run (all fixed, all verified): stub_free→NOP (host free() on game pointers via NpToolkit `deallocate`), NpToolkit `Interface::init`→0 (was -1 → boot bailed to exit(0)), release-mode debug-raise nop (Sony libc abort path), AppContent profile (`tools/rc_prepare.py` now writes `content.bin`), 4 symbol-forwarded stock APIs (+4 NID rows in bbport's `import_names.inc`, then `runtime_symbol()` matches), GPU hook queue 64→4096 (bulk first-frame maps), RecordChunk 128K→1M (legit big draws), EXT dispatch refill+poller (`dispatch_refill.cpp`: boot init NULLs EXT slots on ANV). New frontier (2026-10-16 night): FIRST FRAME. Render Thread runs `ClearColorMapArea`/`ClearShadowMapArea` → helper `0x16ec800` faults writing clear values (`vmovss` at `0x16ec8c0`, rax=`0x1083d71590`); unperturbed runs die instead in host heap (`free(): invalid pointer` at Bink spawn, varies). Prime suspect: GPU-trapped page write declined by the trap handler (verify mapped/trapped/protected at the fault) or a stale pool pointer.
