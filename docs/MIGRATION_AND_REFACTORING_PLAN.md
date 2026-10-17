# ReCasted GPU Migration & Runtime Emancipation Plan

**Date:** 2026-10-17  
**Scope:** Replacing `bloodborne_pc/gpu` with a standalone `librcgpu` based on `external/shadPS4-GR2fork-EXODUS`, and migrating `runtime_*` HLE modules into `src/runtime/` under `rcps4` ownership.

---

## 1. Executive Summary & Rationale

Profiling of *Ratchet & Clank PS4* (CUSA01073) in-game revealed two major architectural bottlenecks:
1. **40.05% of CPU time wasted in memory copies (`__memmove_evex_unaligned_erms`)**: Caused by `bloodborne_pc` streaming buffer threshold misconfigurations and aggressive buffer re-uploading (500–750 MB per frame, or ~3 GB/s of RAM bandwidth).
2. **2,500+ `mprotect` syscalls per frame**: Causing Linux kernel `mmap_lock` contention, continuous Inter-Processor Interrupts (IPI TLB shootdowns), and freezing the CPU for 150–200 ms per frame.
3. **Severe memory bandwidth starvation on Intel Iris Xe (Single LPDDR4X)**: The host shares 30–40 GB/s bandwidth between CPU and GPU. The 3 GB/s buffer thrashing starves the GPU, keeping it at only 13–30% utilization while the CPU overheats.

`external/bloodborne_pc/gpu` is bloated with FromSoftware-specific hacks:
- Havok small-object pool collisions with GPU fences, solved in `bloodborne_pc` by x86 Trap Flag (`TF`) single-stepping via `SIGTRAP` (`OnStepTrap`).
- Hardcoded eboot hooks for Bloodborne allocators (`0x263b8b0`, `0x26aa860`).
- Multi-threaded `DrawPipe`/`DrawPrep`/`VkRecorder` pipeline that starves a 4-core / 8-thread mobile CPU.

Conversely, `external/shadPS4-GR2fork-EXODUS` contains clean upstream shadPS4 graphics with targeted optimizations for open-world streaming and page tracking:
- `stream_copy_lane` for non-stalling buffer transfers.
- Improved `cached_pages` lookups and range management.
- Proven baseline performance on PC hardware (~11+ FPS, 39% CPU, 71% GPU in R&C).

---

## 2. Phase 1 — HLE Runtime Emancipation (Ditching `bloodborne_pc/src`)

Currently, `src/loader/build.sh` compiles core HLE files directly out of `external/bloodborne_pc/src/`. This couples ReCasted to the Bloodborne port repository.

### 2.1 File Migration Plan
Copy and re-own the following modules from `external/bloodborne_pc/src/` into `src/runtime/`:
* `runtime_kernel.c` & `runtime_kernel.h` (Kernel threading, event queues, process time, TSC)
* `runtime_memory.c` & `runtime_memory.h` (Direct/flexible memory VMA allocator, write watch, low maps)
* `runtime_thread.c` (Guest thread creation, priority, affinity, TLS)
* `runtime_mutex.c` & `runtime_rwlock.c` & `runtime_sema.c` (Fast synchronization primitives)
* `runtime_file.c` & `runtime_content.c` & `runtime_savedata.c` (VFS, App0 mapping, save data)
* `runtime_services.c` & `runtime_rtc.c` & `runtime_time.c` (System services, system parameters)
* `runtime_pad.c` & `runtime_audio.c` & `runtime_ajm.c` (SDL3 input, PipeWire audio, ATRAC9 decode)
* `runtime_net.c` & `runtime.c` & `runtime.h` (Networking stubs, general runtime initialization)

### 2.2 Rebranding & Refactoring Tasks
1. **Namespace & Identifier Rebranding**:
   - Rename C functions/prefixes from `runtime_*` / `bb_*` to `rcps4_*` where appropriate, or preserve internal `runtime_*` prefix while encapsulating C++ wrappers under `namespace rcps4::runtime`.
2. **Remove Bloodborne-Specific Runtime Intrusions**:
   - Strip FromSoftware hook points in `runtime_memory.c` (e.g., hardcoded direct memory type hooks and `runtime_memory_set_note_write_hook`).
   - Clean up loader's `src/loader/probe.c`: replace `bbgpu_*` calls with clean `rcgpu_*` interfaces.
3. **Build Script Decoupling**:
   - Update `src/loader/build.sh`: point all compilation sources to `$ROOT/src/runtime/*.c` and `$ROOT/src/runtime/*.cpp`.
   - Ensure `bash src/loader/build.sh cpu` builds cleanly without referencing `external/bloodborne_pc`.

---

## 3. Phase 2 — Standalone GPU Library from `shadPS4-GR2fork-EXODUS` (`librcgpu.so`)

### 3.1 Architectural Decomposition
`shadPS4-GR2fork-EXODUS` contains:
- `src/video_core/` (Vulkan rasterizer, buffer cache, texture cache, scheduler, memory tracker, stream copy lane)
- `src/shader_recompiler/` (Liverpool GCN bytecode translation into SPIR-V via Sirit)
- `src/core/libraries/gnmdriver/` (Guest GNM command buffer submission, queue management)
- `src/core/libraries/videoout/` (Display buffer flip, VBlank synchronization)
- `src/core/libraries/kernel/equeue.cpp` (GPU event synchronization)

### 3.2 Clean Isolation Shim (`src/gpu/shim/`)
Rather than copying the bloated `bloodborne_pc/gpu/shim`, create a minimalist shim providing only what `video_core` requires from the emulator environment:
1. **`core/memory.h`**:
   - Proxy `MemoryManager::CopySparseMemory`, `MemoryManager::ReadBacking`, `MemoryManager::TryWriteBacking` directly to `rcps4_memory_*`.
   - Proxy `AddressSpace::Protect` to `rcps4_memory_gpu_protect` or host `mprotect`.
2. **`core/emulator_settings.h`**:
   - Minimal configuration struct reading environment variables or JSON defaults:
     * `ReadbacksMode = Relaxed` (1)
     * `ReadbackLinearImages = true`
     * `CopyGpuBuffers = false`
     * `Userfaultfd = false`
     * `InternalWidth = 1280`, `InternalHeight = 720`
3. **`core/signals.h`**:
   - `Core::Signals` singleton for dispatching access violations from `src/loader/probe.c` (`rcgpu_handle_fault`).
4. **`sdl_window.h` & `window.cpp`**:
   - Lightweight SDL3 window runner thread for Vulkan presentation.
5. **`rcgpu.cpp` & `rcgpu.h` (C API)**:
   - `int rcgpu_init(const RcGpuConfig* config)`
   - `uintptr_t rcgpu_resolve(const char* scoped_nid)`
   - `int rcgpu_handle_fault(void* ucontext, void* fault_address)`
   - `void rcgpu_register_kernel(void)`

### 3.3 R&C Graphics Quirks & Requirements
1. **Fast/Relaxed Readbacks (`readbacks_mode: 1`)**:
   - R&C uses CPU-side reads of GPU-generated query and buffer results.
   - Precise readback (`readbacks_mode: 2`) causes catastrophic GPU-CPU lockstep stalls. Relaxed mode using `stream_copy_lane` avoids stalling the main rendering thread while delivering data.
2. **Linear Image Readbacks (`readback_linear_images_enabled: true`)**:
   - Required for Scaleform UI textures and dynamic LUT color grading generated by the game engine.
3. **Strict 16 KB Stream Threshold**:
   - Enforce `STREAM_THRESHOLD = 16_KB` so static and large dynamic geometry buffers remain in Vulkan VRAM arenas and are not repeatedly copied over the bus.
4. **No Alien Traps**:
   - Completely omit `bbport_free_check` (Havok TF trap single-stepping) and `buffer_cache_layer` (Bloodborne VRAM mirror hacks).

---

## 4. Phase 3 — Step-by-Step Implementation Roadmap

| Step | Action | Deliverable |
| :--- | :--- | :--- |
| **1.1** | Copy all `external/bloodborne_pc/src/runtime_*.c` and headers into `src/runtime/` | Self-contained `src/runtime/` tree |
| **1.2** | Refactor `src/loader/build.sh` to compile solely from `src/runtime/` | CPU target builds without `bloodborne_pc` |
| **1.3** | Verify `rcps4-probe` boot to GPU gate | Regression check passed |
| **2.1** | Create `src/gpu/CMakeLists.txt` targeting `external/shadPS4-GR2fork-EXODUS` sources | Isolated CMake build definition |
| **2.2** | Write minimal `src/gpu/shim/` (memory, settings, signals, SDL window, C entry points) | Clean interface without Bloodborne code |
| **2.3** | Compile and link `librcgpu.so` | Independent shared library built |
| **2.4** | Wire `src/loader/probe.c` and `build.sh gpu` to link against `librcgpu.so` | `rcps4-gpu` unified binary |
| **3.1** | Smoke test: window initialization and Vulkan handshake | Window pops up, device created |
| **3.2** | Boot test: Scaleform menu, audio, video output | UI and shaders verified |
| **3.3** | In-game perf benchmark with MangoHud | Compare against 11 FPS / 39% CPU baseline |

---

## 5. Open Technical Questions & Investigation Backlog

### Issue 1: GPU Readbacks into Host RAM Causing Frame Drops
- **Context:** Even with optimized page tracking in GR2fork, whenever the CPU reads memory that was written by the GPU before the Vulkan host transfer completes, it either trips a protection fault (`SIGSEGV`) or forces a fence wait.
- **Problem:** On unified memory (Intel Iris Xe), the physical memory is already host-visible. Copying data through staging buffers back to RAM is redundant and wastes bandwidth.
- **Investigation:** Can we introduce an Iris Xe / unified memory fast-path where GPU writes go to host-coherent memory directly, bypassing traditional PCIe readback download passes?

### Issue 2: LPDDR4X Memory Bandwidth Budgeting
- **Context:** Single-channel LPDDR4X provides only ~30–40 GB/s peak bandwidth shared by 4 CPU cores and 96 GPU EUs.
- **Problem:** If buffer + image uploads exceed ~100–150 MB/s, memory contention creates severe frametime spikes.
- **Investigation:** Add a real-time bandwidth counter to `librcgpu` tracking `MB/s upload` and `MB/s download` to detect any regressions before they trigger stalls.

### Issue 3: Scaleform Flash UI CPU-GPU Invalidation Frequency
- **Context:** R&C renders its HUD and menus on CPU into guest RAM bitmaps.
- **Problem:** In `bloodborne_pc`, this caused 86 MB of texture uploads per frame.
- **Investigation:** Validate how GR2fork's `TextureCache::RefreshImage` hashes and tracks partial bitmap updates, ensuring unchanged UI elements do not trigger full mipmap re-uploads.
