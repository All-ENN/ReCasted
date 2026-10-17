# HANDOFF — rcps4 session state (2026-10-16)

Read `AGENTS.md` first, then `docs/STATIC_ASSETS_SPEC_PLAN.md` (§8 head + §8.5–§8.9).
This file is the volatile part: where the live debugging stands.

## Address bases (read this before comparing notes!)

* Our numbers are eboot RVAs as-is (`PH0 vaddr 0x4000`, entry `0x1f70fa0`).
  A Ghidra project loaded via OrbisLoader shows everything slid by **+0x1000000**
  (entry `0x2f70fa0`); file offsets are identical, so translate by the delta.
* Image base at runtime: `0x800000000`. Module bases in-image: `libc 0x4c50000`,
  `Fios2 0x4d50000` (their internal vaddrs are module-relative).
* Game check: CUSA01073, `APP_VER 01.09`, image hash `9de90bfe…cfda958`.

## Key addresses (OUR base; +0x1000000 for the Ghidra view)

* B checklist (flag gate + store call): `0x16f8fb0`; store call `0x16f9032` →
  `0x16ee1c0`; flag (u16 ready-bits): eboot BSS `0x4bfcd10`.
* A orchestrator (fault call): `0x16f8ec0`; fault call `0x16f8f39` →
  `0x16ee3a0`; fault insn `+0xA`: `movl $0,0x6224(%rdi)`.
* Shared object global: eboot BSS `0x4746420` (reader `0x16ee3a0`, writer
  `0x16ee1c0+0x4E`, value `0x804746430` when stored).
* Fail blocks: `0x16f9144…0x16f917d` (`xor eax; ret`); first fail slot retries A.
* Check #1 (heap/array init): `0x16f3f50`; other named inits: `0x16eded0`
  RenderAlloc, `0x17053d0` SkinningBuffer, `0x17c0e40` ShadowMap,
  `0x16fb070` RenderState, `0x17ab720` GPULightEnv, `0x16f9820` RenderQuery,
  `0x170e210/0x170a550/0x1709950/0x1709f90/0x1708540` shader systems,
  `0x1706cb0` Luminance LUT, `0x1724160` font.

## Proven facts

* Boot works to render init: PRX inits return 0 (incl. our `DT_INIT_ARRAY`/
  `PREINIT` support — Sony's newer libc needs it), entry runs, 8 job threads +
  Render Thread, ~3GB direct memory, game files read, Vulkan init on Iris Xe,
  first Gnm/VideoOut calls clean (`MapComputeQueue=1`, `VideoOutOpen=1`,
  `RegisterBuffers=0`). Death is pre-first-submit.
* Init order dependency: B-store must precede A-use of global `0x4746420`.
  Watcher timeline (`process_vm_readv`, zero perturbation): flag flips
  `00→01 01` ~0.8s in from another thread; store value observed in good runs.
  Forcing the flag via a 6-byte spin-patch did NOT help.
* Failure alternates: nil-struct SEGV at `0x16ee3aa` vs later host-heap abort.
  Single CPU biases to SEGV. An unrelated flake (SDL joystick → libusb →
  libudev fortify abort during GPU init) is suppressed with
  `SDL_JOYSTICK_HIDAPI=0` — always export it for runs here.
* HLE resolves everything; all 661 imports have verdicts
  (Forward 471 / Stub 119 / Copy 60 / Research 5 / Pending 6).
  Recompiler needs no validation (proven by playthrough).

## User observations (recorded, open)

* `pthread_self` is called near B (`0x17f8fb0` in Ghidra base): B may assert or
  record its calling thread (main-thread check? owner pattern?). Relevant to
  the ordering question — check when mapping B's callers.
* `__stack_chk_fail` traps are everywhere (hardened build). Our
  `__stack_chk_guard` forwarding works; no guard-related crash ever observed.

## Environment notes (ThinkPad X13, i5-1145G7, Iris Xe, Mesa ANV)

* Build: `bash src/loader/build.sh [cpu|gpu|all]` (default `out/`); GPU lib via
  bbport `build.sh` with `CMAKE_PREFIX_PATH=/usr/local`; deps via
  `libs/setup-deps.sh`. Full env rebuild ≈ `setup-deps` + bbport build + our build.
* Run: `out/rcps4-build/rcps4-gpu <boot-linked.bin> --app0 game/CUSA01073
  --user /tmp/... --timeout 120` with `SDL_JOYSTICK_HIDAPI=0`.
  Regenerate images: `tools/rc_prepare.py game/CUSA01073 /tmp/.../x`.
* Debug flags: `RC_TRACE_GPU=1` (GPU call log), `RC_TRACE_RESOLVE=1`,
  `BB_FILE_TRACE / BB_SAVE_TRACE / BB_MOD_TRACE / BB_AUDIO_TRACE`,
  `RC_ABORT_ON_FAULT=1` (core dump instead of exit).
* Quotas: `/tmp` is tmpfs with a 6.2G user quota — a single core dump is 5.9G!
  Default to `ulimit -c 0`; delete cores immediately after reading.
  valgrind/ASan are unusable (break the <1TiB low-memory layout).
  gdb/valgrind/PT observation perturbs thread timing and can flip the failure
  mode; post-mortem cores and `process_vm_readv` watching do not.
* Intel PT traces but the guest image needs care (filtered runs came back
  empty; unfiltered 89MB decoded to 4GB+ — watch quota).

## Open questions → options

1. Which thread sets flag `0x4bfcd10`, and what SHOULD order B vs the writer
   (missing/blocked sync in our HLE vs design timing)? Attribute via per-thread
   CPU sampling at flip time, or audit OUR evf/sem/cond paths once more.
   UPDATE 2026-10-16 evening: largely answered — the SEGV needed no flag writer at
   all (thread-startup race, see SPEC frontier). Flag attribution still open but
   no longer load-bearing for the SEGV.
2. DONE 2026-10-16 — what pool check #1 (`0x16f3f50`) prepares: a render pool,
   two ~0x40000 allocs from the RenderAlloc arena (`0x48aee80`, names at
   `0x2a99ee0`), memory = direct type-0 400MB chunk, arena created by P1's
   `0x179c5b0` via `0xe4a6c0`. Ordered single-CPU trace:
   `B → check1(idx=16384) → alloc1 → alloc2 → tail-OK → store-call` (good run,
   ends in heap abort) vs `check1 → … → TAIL-FAIL → fault` (bad run).
   UPDATE: SUPERSEDED — the failing leaf was G5 (`0xe97380` thread-pool create),
   root-caused to the TCB-attach race and FIXED (create wrappers). The
   direct-memory/commit path was exonerated along the way. Stub inventory
   (RC_TRACE_STUB=1, zero perturbation): exactly one stub fires pre-render —
   `sceGameLiveStreamingInitialize`→0 from P1, benign.
3. Heap abort (second mode) is uninvestigated; our interposer (`tools/hostdbg`)
   found nothing of ours — suspect bbport/SDL/VMA side or fallout of (1).
   UPDATE 2026-10-16 night: SEGV fixed; abort ROOT-CAUSED to our own
   `stub_free` (host free() on game pointers via NpToolkit `deallocate` from
   guest `0x1765d38`) → NOP'd. Then: toolkit `Interface::init` -1 → boot bailed
   to exit(0) → now returns 0; release-mode debug-raise → nop (Sony libc abort
   path); AppContent profile (`content.bin` via `tools/rc_prepare.py`);
   4 symbol-forwarded APIs (+4 NID rows in bbport `import_names.inc`); GPU hook
   queue 64→4096; RecordChunk 128K→1M; EXT dispatch refill+poller
   (`dispatch_refill.cpp`). RESOLVED 2026-10-16 night: the host abort was OUR
   `sem_destroy` freeing a FOREIGN semaphore (Sony-native/static object from
   guest `0x1fa65c0`, slot in libc BSS) — proven by a full 11G post-mortem core
   (core_pattern redirected to /home to bypass the /tmp quota). Fix: ownership
   set in `sync_extra.cpp`, foreign destroys ignored. Result: boot runs through
   Bink/video into the TITLE MENU ("PRESS ANY BUTTON" over a 3D planet +
   metallic logo = real vertices with lighting, plus Scaleform text).
   INGAME 2026-10-16 night: R&C garage scene renders fully (Ratchet+wrench,
   vendor, dropship, "Head to the fairgrounds", correct lighting/materials)
   at ~3fps on Iris Xe; Bink/post facility rewritten (side table + Sony magic
   mimic + FreeBSD errno stored — the ud2 death was stale errno after
   timeouts). OPEN: fullscreen speckle/dither (FSR 3.1 suspect — try
   BB_UPSCALER=Off), fps (cold pipeline cache each run?), pad touchpad.

## Local bbport deltas (external/, gitignored — re-apply after fresh checkouts)

Three minimal local-only changes in `external/bloodborne_pc` (all marked in
place, none committed — external/ is gitignored by design):

1. `src/import_names.inc` (+4 rows at end): Ratchet NID spellings for stock APIs
   Bloodborne never imports — `w3PdaSTSwGE#p#k`/sceAudioOutOutputs,
   `7jdAXK+2fMo#r#m`/sceAjmBatchJobRunSplitBufferRa,
   `TywrFKCoLGY#K#L`/sceSaveDataInitialize3,
   `0z45PIH+SNI#K#L`/sceSaveDataMount2. Lets `runtime_symbol()` match so our
   symbol-forward in `resolve_copy.cpp` reaches the stock bodies.
2. `src/runtime_memory.c`: `pending[64]` → `pending[4096]` (GPU hook queue;
   Ratchet's bulk first-frame maps overflow 64).
3. `gpu/shadps4/video_core/renderer_vulkan/vk_scheduler.h`:
   `RecordChunk::Capacity` 128K → 8M (885K→1180K legit descriptor sets seen,
   growing; Bloodborne never exceeds 128K). Oversize logging added for
   diagnosis, then REMOVED (per-draw spam); the leftover execinfo/unistd
   includes are harmless. Cond-call logging in `src/runtime_mutex.c` added
   for the hang hunt, then REVERTED once the hang was understood.
4. `gpu/shadps4/shader_recompiler/backend/spirv/emit_spirv_warp.cpp` +
   `emit_spirv_instructions.h`: real GCN v_writelane lowering (was: literal
   zero — black dashed grid in Ratchet's fullscreen resolve, the only
   fragment shader using lane ops). Uniform straight-line scan over
   [0, subgroup_size): ballot writers per target, matching lane shuffles in,
   rest keep old. Exact within a subgroup; needs GroupNonUniformShuffle cap
   (added at emission). Signature `u32 lane` → `Id lane` (dynamic lanes!).
   UPSTREAM-WORTHY (all backends, was silently wrong everywhere). No disk
   shader cache exists — fresh compile picks it up next run.
5. `gpu/shadps4/video_core/renderer_vulkan/vk_rasterizer.cpp`:
   RC_TRACE_SMALLTEX=1 logs binds of textures ≤256px (guest addr + WxH +
   fmt + pgm hash, consecutive repeats collapse) — hunting a per-frame
   grain/noise texture for the speckle. Placed inside debug_native lambda
   before its BB_SCENE_DEBUG guard (guard behavior untouched).
   VISUAL TEST 2026-10-17: grid changed character (black→whiter, 'stitches
   through objects') but persists — the shuffle delivers wrong data
   (cross-subgroup traffic dominates and/or mbcnt_hi=0 collapses upper-half
   ids). Added BB_WRITELANE_MODE switch (0 ballot-scan / 1 keep-old /
   2 own-value / else zero) so variants compare without rebuilds; mode 1
   costs nothing (no subgroup traffic). No SPIR-V/validation complaints in
   log — emission is valid.
   TRANSITION CRASH 2026-10-17: street→garage dies in pipeline creation
   (ErrorUnknown, exit 23) — same family as upstream issue #3603 (R&C 1.09 level
   transitions; Xcedf Tessellation workaround; fixed upstream by PR #3926).
   VERIFIED our tree already contains #3926 (walker + attribute.cpp naming),
   so this is a different tess/driver failure (ours: driver rejects pipeline,
   theirs: hull_shader assert). HI-   bisect: play25/26 (HI=1) crashed; play27
   (no HI) will tell HI-caused vs pre-existing. Note: R&C transition crashes
   are common on shadPS4 0.12.0-era builds incl. Intel-specific flicker.
   RESULT 2026-10-17: play27 clean on the same transition — but transitions
   are roulette (user note), so 2 HI crashes vs 0 non-HI is suggestive, not
   conclusive. HI verdict on the GRID never arrived (both HI runs died at
   the transition). Next: HI=1 WITHOUT transitioning (Veldin vista only)
   — stability + grid verdict in one run.
   RESULT 2026-10-17: play28 (HI=1, same config) SURVIVED transitions —
   roulette confirmed, HI exonerated (no SPIR-V/validation complaints in any
   log). Grid verdict with HI still open (awaiting screenshot).
   HI RESULT 2026-10-17: grid IDENTICAL with HI=1 — exec-divergence theory
   DEAD. Combined with identical modes 0/1/2: the grid is INDEPENDENT of all
   lane-op lowering (writelane value, exec-hi fabrication all no-ops).
   PIVOT: 8px-period pattern points at SHADER-COMPUTED ordered dither/stipple
   (uv-based Bayer, animated) in a fullscreen post shader, not lane ops.
   Discriminator: resolution test (1280x720 output + restart + vista shot)
   — pitch scales with res => target-space shader pattern; fixed 8px screen
   UPDATE: window-scale experiment (user) — dashes scale with content down to
   1-2px, never vanish => in-frame (target-space). 720p restart skipped.
   Eliminated since: denorm caps (ANV preserves) AND denorm emission (mode is
   game-driven from shader regs); TAA-history (no convergence when still);
   writelane value (modes 0/1/2 identical); exec-hi (HI=1 identical).
   Inventory: 5/71 pixel shaders read time (000002/5/43/44/56); 000056 is the
   only lane-op one. Open: volumetric 8x8-interleaved slices NaN-ing on Intel
   (unifies hologram-ray NaN + grid; NaN mechanism unknown), or shader Bayer
   stipple with broken amplitude. Discriminator: grid on LOADING screens
   (no 3D) => output-side; clean => scene-side.
   SYNC-SUBMIT TEST 2026-10-17: NEGATIVE — BB_ASYNC_SUBMIT=0, grid identical.
   Async-scheduler race theory dead. Screenshot facility: REMOVED in bbport
   (vk_presenter.cpp:126, bbgpu.cpp stubs) — no frame dumps available.
   Open: skybox test (camera up: dashes on pure sky => post/composite layer;
   clean sky => surface-level fog/SSAO/lighting), SSAO/shadow angle,
   compute lane-op lowering coverage.
   GRID PAUSED 2026-10-17: ~12 theories eliminated (FSR, output dither,
   MSAA, A2C-dir, denorm caps+emission, TAA-history, writelane 0/1/2, exec-hi,
   resolve kill (pixel+compute, patch applied+verified), async-submit race,
   uninit memory (zero_phys), noise.texture (path byte-exact; colorful
   offline decode was a wrong-fmt guess — BC5 gives R=0/G=noise, game-declared
   fmt rules at runtime anyway), output-space (scales with content)).
   Standing: memtime-shader kills (000002/5/43/44, 4 driven runs), resolve+
   pyramid dataflow trace, validation layers (not installed), smalltex infra
   (vk_rasterizer RC_TRACE_SMALLTEX) banked for reuse. Pyramid builders
   (cd7e7fc9/65d43c4f) inspected clean (plain sample/load/store, no lane ops).
   Game fully playable; grid cosmetic. Resume on demand.
   KILL-RESOLVE TEST 2026-10-17: NEGATIVE — resolve shader neutralized
   in-memory (body[0]=s_endpgm via kill_resolve.bin: waiter flip + 0x2acbfa8),
   grid PERSISTS unchanged. Resolve shader innocent; all lane-op theories
   dead with it. Per user: lower-level problem. Established grid facts:
   3D-scene-only (loading/Bink/UI/splash clean), fullscreen, pre-UI,
   shimmering, black dashes ~8px rows, never converges when still,
   scales with frame content, independent of FSR/upscaler/writelane/HI.
   => output-space. Side note (user): no compile stutter vs ShadPS4 here —
   our async pipeline path outpaces it on this title. Note: no disk
   shader cache — every run recompiles all pipelines from scratch (cold
   cache), which is also why run timing (and the roulette) varies.
   (no HI) will tell HI-caused vs pre-existing. Note: R&C transition crashes
   are common on shadPS4 0.12.0-era builds incl. Intel-specific flicker.

## Patch-hack status (flip7.bin, /tmp only — BISECTED 2026-10-17)

`flip7.bin` = 6× NOP over vault-loader `je` skips (0x1B5D943/96c/995/9f7/a20/a4e,
ShadPS4's original targeted the 0x1B5D995 one for the new-game black screen)
+ 1× je→jne at the 0x175d994 progress waiter. A/B 2026-10-17: `nop6.bin`
(vault only, play17) HANGS before the level-loading screen; `waiter_only.bin`
(waiter flip only, play18) reaches ingame — full Veldin renders, not just the
garage. So the waiter flip is the load-bearing one; the 6 vault NOPs are
VESTIGIAL for the new-game path (kept in flip7.bin until the waiter root cause
is fixed, then drop them).

## Debts & next suspects (2026-10-16 night)

- waiter flip at 0x175d994 IS LOAD-BEARING (bisected 2026-10-17: nop6-only
  hangs pre-loading-screen, waiter-only reaches full Veldin ingame); the 6
  vault-loader NOPs (0x1B5D943/96c/995/9f7/a20/a4e) are VESTIGIAL for this path.
  Root cause of the waiter spin still unknown: slot `0x1105d22efc` reads +0.0
  vs const -1.0 yet ZF=1 after single-stepped vucomiss (CPU micro-test sane —
  open anomaly). Do NOT drop the waiter flip until that is root-caused; DO
  drop the vault NOPs once the waiter has a proper fix (shrink flip7.bin to
  the 1-byte flip first).
  UPDATE 2026-10-17 (live hung process, no patches, RC_SCHED_IDLE=0): NO CPU
  anomaly — const is -1.0 (0xbf800000), xmm0 is -1.0, spinning slot
  R13+RBX*4 = 0x1105d4af00+0x1dfff*4 = 0x1105dc2efc reads genuinely -1.0, so
  ZF=1 is CORRECT. The old fixed watch (0x1105d22efc=+0.0) was simply NOT the
  spinning index. Real findings: (1) the progress page maps `r--s`
  (1105d4a000-1105dc3000, bb-guest-memory, NO write perm — write-trapped);
  (2) a live 0.0 write to the slot was REVERTED to -1.0 within seconds, so a
  tracker restores stale bytes over producer writes (suspect: buffer-cache
  readback/aliasing — GPU buffer over the same direct-memory range, stale
  snapshot clobbers CPU jobs); (3) all 8 Job Threads + Havok/asset workers
  parked in cond-wait (queue empty), Render Thread spins on a flag at
  0x1700bc5 (consequence of main's stall), 2 Wwise audio threads burn CPU in
  mutex trylock-spins (secondary). SCHED_IDLE acquitted (hang identical
  without it). Next: find who binds/uploads/readbacks 0x1105d4a000-0x1105dc3000
  in buffer_cache (env-gated bind logging + one loading run); then exclude job
  memory from tracking or fix the aliasing. Meanwhile waiter_only.bin (1 byte)
  is the standard patch — vault NOPs dropped.
  CONFIRMED LIVE 2026-10-17: the exact hung play19 process (no patches) was
  unblocked by writing 0x75 over 0x175d994 via gdb (je→jne in place) — it went
  on to loading + ingame rendering (insertq hot loop) with sound. The waiter
  flip is sufficient AND necessary, applied even post-hoc.
  KICK PATH MAPPED 2026-10-17 (static): 0x80179cd80-family are thin wrappers
  (queue obj 0x8048b0320/358) over lock-free ring push 0x800e4b8b0/0x800e4ba30
  (pure atomics, pow2 masking). Only 2 calls in path: 0x800e9b080 =
  sceKernelMunmap trim-helper (checked, logs on 0x80020016) and 0x800e9ae10 =
  arena reserve via sceKernelAllocateDirectMemory/MapDirectMemory. NO Sony
  sync wakeup in the push path — workers park in OUR cond_wait, so the signal
  comes from elsewhere (or never). Next: env-gated cond wait/signal logging
  (handle + guest RA) + one loading run to see which cond the 8 Job Threads
  sleep on and whether it is ever signaled.
  MOTION-PROOF 2026-10-17 (live play22 after in-place flip + 50s): struct
  0x804a61d20 tail +0/+8 advanced 527744→1401291 (main's post-gate kicks),
  head +4 advanced 2567741→2785280 (workers drained ~217K). Workers/queues/
  conds are HEALTHY — pre-flip the queue was EMPTY (not 559K-full; cumulative
  counters misread as pending), workers correctly parked. The 0x80179cd80
  ring (A/B) stayed frozen throughout: decoy for this phase. trapwr stayed 0
  even while draining: NOBODY writes the arena — not even post-flip — so the
  awaited slot's producer is NOT a queue worker; done-marks come from the
  dispatch path itself (reset -1 loop 0x80175d0d8 vs per-job done marks).
  Refined root: dispatch/reset-vs-wait race on the slot arena under our
  thread timing (reset wipes or dispatch skips index 122879/0x1dfff; ShadPS4
  timing never hits it). GPU-restore theory DEAD (reverts were main's own
  retry resets, caught by watchpoint). 1-byte flip necessary+sufficient 3x
  (play18 file, play19-live, play22-live). TRUE-fix next: timestamped trace
  of reset calls vs wait entries with slot index (one more instrumented run),
  or accept the 1-byte hack (full level playable, no side effects seen).
  DECIDED 2026-10-17: keep the byte (regenerate via tools/waiter_patch.py;
  output identical to waiter_only.bin). Invisible in practice, true fix
  deferred behind render work.
- dispatch refill poller (`dispatch_refill.cpp`): works around NULL EXT

- dispatch refill poller (`dispatch_refill.cpp`): works around NULL EXT
  dispatch slots, but the TRUE root (why boot-time init stores NULL on ANV
  despite valid queries) is unsolved; mixed-Hpp-layout theory documented in
  SPEC. Revisit when touching libbbgpu builds.
- libbbgpu built against /usr/include v341 while /usr/local has v365
  (CMakeCache pins system FindVulkan); harmless today, fragile tomorrow.
- SCHED_IDLE demotion of main (probe.c): experiment, never A/B tested;
  may delay main past time-bounded events (suspect in one hang variant).
  Revisit with a flag.
- Cutscene auto-skips without user input (Tab not pressed): suspect our
  auto-OK dialogs (errdlg FINISHED) or Bink-decoder fast path; save exists so
  game continues. Low priority.
- SSE4a emulator trap rate is low (<10M/run, only insertq #1 logged) — no
  perf emergency; EXTRQ path never observed yet (edge semantics unverified).
- If BB_UPSCALER=Off does NOT clear the fullscreen speckle: suspects are
  (1) swapchain/output format + dither, (2) BC7/format decode of level
  textures (menu/logo textures were correct), (3) missing mips (shimmer),
  (4) TAA jitter without history, (5) INSERTQ edge semantics for non-L64/I48
  sites corrupting vertex colors.
- SPECKLE SOLVED 2026-10-17 (TRUE ROOT CAUSE & FIX):
  Visual artifact: horizontal black dashed 8px speckles covering sky and 3D scene.
  Investigation via RenderDoc capture identified exact point of entry:
  - Compute Pass #23 (EID 8196, shader 0x1fbf981c, 960x540 buffer cs_img3): initial 8px defects.
  - Colour Pass #51 (EID 8215, shader 0x4595ddd5, 1920x1080 buffer cs_img8): upsamples/composites to full 1080p, multiplying defects across the entire screen.
  Root cause: On PS4 GCN, compute workgroup of 64 threads runs in 1 wavefront of 64 threads in lockstep; GCN shaders never emit `s_barrier` for LDS (shared memory). On Intel Iris Xe (Mesa ANV), hardware subgroup size is 32 (or 16); the 64-thread workgroup is split into two independent subgroups. In `vk_pipeline_cache.cpp`, `.needs_lds_barriers` was hardcoded only for `eNvidiaProprietary` and `eMesaKosmickrisp`, completely omitting Intel (`eIntelOpenSourceMESA`). Consequently, `SharedMemoryBarrierPass` emitted only `OpMemoryBarrier(Subgroup)` instead of `OpControlBarrier(Workgroup)`. Subgroup 0 and Subgroup 1 raced when reading/writing LDS, causing 8-pixel wide missing data and dynamic shimmering.
  Fix: In `src/gpu/video_core/renderer_vulkan/vk_pipeline_cache.cpp`, enabled `needs_lds_barriers` whenever `!instance.IsSubgroupSize64Supported() || instance.SubgroupSize() < 64` and specifically for Intel driver IDs. Now SPIR-V correctly emits `OpControlBarrier(Workgroup, Workgroup, AcquireRelease | WorkgroupMemory)`. Result: 100% clean, pristine 1080p rendering without a single speckle.

Three minimal local-only changes in `external/bloodborne_pc` (all marked in
place, none committed — external/ is gitignored by design):

1. `src/import_names.inc` (+4 rows at end): Ratchet NID spellings for stock APIs
   Bloodborne never imports — `w3PdaSTSwGE#p#k`/sceAudioOutOutputs,
   `7jdAXK+2fMo#r#m`/sceAjmBatchJobRunSplitBufferRa,
   `TywrFKCoLGY#K#L`/sceSaveDataInitialize3,
   `0z45PIH+SNI#K#L`/sceSaveDataMount2. Lets `runtime_symbol()` match so our
   symbol-forward in `resolve_copy.cpp` reaches the stock bodies.
2. `src/runtime_memory.c`: `pending[64]` → `pending[4096]` (GPU hook queue;
   Ratchet's bulk first-frame maps overflow 64).
3. `gpu/shadps4/video_core/renderer_vulkan/vk_scheduler.h`:
   `RecordChunk::Capacity` 128K → 1M (Ratchet's first draws legitimately need
   more than 128K of RecordData; Bloodborne never exceeds it).

- GPU PAGE TRACKING & MAPPED RANGE CLAMPING (FIXED 2026-10-17):
  Issue: Hundreds of `RC GPU <Warning> page_manager.cpp: UpdatePageWatchers: Tracking memory region <addr> - <addr> which is not fully GPU mapped` warnings per frame.
  Mechanism: Streaming textures (e.g. 1024x1024 BC7) placed at the end of direct memory allocations had theoretical mip-pyramid sizes (0x156000) overshooting the end of the GPU allocation by up to 0x36000 bytes (54 pages). PageManager previously write-protected (`mprotect(PROT_READ)`) those unmapped pages. When CPU streaming threads wrote into the adjacent guest buffers, ~2,800 SIGSEGV page faults per second occurred, generating false `CpuDirty` marks that forced re-uploading 85.5 MB of textures every single frame. On discrete GPUs across PCIe, this saturated the bus and caused severe stuttering.
  Fix:
  1. `src/gpu/video_core/page_manager.cpp`:
     - In `SignalImpl::Protect`, write-protection (`PROT_READ`) is strictly restricted to pages intersecting `mapped_ranges` via `rasterizer->ForEachMappedRangeInRange`. Memory outside GPU-mapped ranges is never write-protected.
     - In `PageState::Update`, watcher counts on `Untrack` safely saturate at 0 instead of asserting or underflowing.
     - In `UpdatePageWatchers`, page iteration is kept strictly symmetric between `Track` and `Untrack`.
  2. `src/gpu/video_core/texture_cache/`:
     - In `image.cpp` / `image.h`, images clamp to `mapped_size` via `Core::Memory::Instance()->ClampRangeSize`.
     - In `texture_cache.cpp`, `TrackImage`, `UntrackImageTail`, `RegisterImage`, `UnregisterImage`, hashing, and `Overlaps` check `mapped_size ? mapped_size : info.guest_size`, preventing false CPU invalidations and out-of-bounds hashing.
  Result: Zero unmapped tracking warnings, zero spurious page faults, zero false dirty texture re-uploads, smooth execution.

- FRAMETIME SMOOTHING & CACHE OPTIMIZATIONS (2026-10-18):
  1. Flip Rate Smoothing & 60 FPS Engine Tick:
     - `src/gpu/shim/core/emulator_settings.h`: Added `GetForceFlipRate()` (`RC_FORCE_FLIP_RATE`, `BB_FORCE_FLIP_RATE`, default 0).
     - `src/gpu/core/libraries/videoout/driver.cpp`: PresentThread now checks `effective_rate = (forced_rate >= 0) ? forced_rate : main_port.flip_rate;`. Eliminates 15 FPS / 67.4ms flip rate collapse.
     - `tools/rc_patch.py`: Created patch generator in `BBPATCH2` format implementing the 60 FPS scale factor unlock (RVA `0x1723444`). Passed automatically via `run.sh --patches`.
  2. Texture Cache & Invalidation Overhaul:
     - `src/gpu/video_core/texture_cache/texture_cache.h`: Removed redundant `image.gpu_hash = 0;` from `TouchImage()`. Prevents infinite XXH3 rehashing loop across active frames.
     - `src/gpu/video_core/texture_cache/texture_cache.cpp`:
       - `MarkAsMaybeGpuDirty`: Added early exit `if (size != 0 && !CoverAny(addr, size)) return;` using residency bitmask, avoiding page-table walks for non-texture buffers.
       - `InvalidateMemory` & `RefreshImage`: Invalidate `image.gpu_hash = 0` only when CPU memory genuinely changes.
       - Throttled device memory usage polling in `GarbageCollectImages` to 1 in 64 ticks.
  3. Pipeline & Staging Tuning:
     - `src/gpu/shim/core/emulator_settings.h`: Enabled `IsSpecMruPermProbe()` by default (`RC_SPEC_MRU_PERM_PROBE=true`) for O(1) MRU shader permutation matching.
     - `src/gpu/video_core/renderer_vulkan/vk_staging_buffer_pool.cpp`: Relaxed ring & large buffer reclamation thresholds to reduce allocation pressure, and preserved at least one ring block in `TrimRing`.
     - `src/gpu/shader_recompiler/`: Added fast paths for vector conversions and pure component swizzle.
