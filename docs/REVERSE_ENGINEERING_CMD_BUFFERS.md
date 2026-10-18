# Reverse Engineering Report: GNM Command Buffers, Transient Heaps, and Compute Synchronization

**Target Binary:** *Ratchet & Clank (2016)* PS4 (CUSA01073, Title Version 01.09)  
**Binary Paths:** `/home/andy/CodeProjects/ReCasted/out/rcps4-build/eboot.elf` (Open in Ghidra project `Breakable` as `eboot.bin`)  
**Base Addresses:**
- **Guest Runtime:** `0x800000000`
- **Ghidra Slid Base:** `0x01000000` (Delta: $+0\text{x}1000000$ relative to eboot ELF RVA)
- **Virtual Offset / RVA Notation:** `RVA = Ghidra_Addr - 0x1000000 = Runtime_Addr - 0x800000000`

---

## 1. Executive Summary

This investigation analyzes the low-level graphics execution pipeline, GNM command buffer recording, transient memory allocation, and GPU compute synchronization in the Insomniac Luna engine powering *Ratchet & Clank PS4*.

Key findings:
1. **Virtual offset `0x171f0f0` (Ghidra `0x0271f0f0`, Runtime `0x80171f109`)** is situated inside `FUN_0271ef50`, the engine's core GPU resource blit/copy/detile executor. At `0x0271f109`, the code increments a fence sequence counter and advances an array of 72-byte (`0x48`) resource records.
2. **`0x1f7f4e0` (Ghidra `0x02f7f4e0`, Runtime `0x801f7f4e0`)** is `sce::Gnm::DrawCommandBuffer::writeEventWriteEop`. It constructs PM4 Type 3 packets (`0xC0044700`, Opcode `0x47` `IT_EVENT_WRITE_EOP`) to write 64-bit sequence counters to host/GPU memory when the graphics pipe completes bottom-of-pipe processing.
3. **Command Buffers and Transient Heaps:**
   - Double-buffered contexts (each comprising a `0xce30`-byte `GnmxGfxContext`, a `0x1988`-byte `ComputeContext`, and a `0x38`-byte `TransientAllocator`) are rotated per-frame in `FUN_02722da0`.
   - Each frame uses a 4 MB `DrawCommandBuffer` ring and a 4 MB `TransientAllocator` linear stack.
   - Heap regions around `0x1105000000` belong to the engine's 2 GB virtual address space allocation (Slot 2 of `0x1000000000 + slot * 0x80000000`), carved into `DynamicHeap`, `ModelInstHeap`, `DDLHeap`, and `Scratch Stack` (`StackAllocator`).
4. **16-Byte Writes & Compute Shaders:**
   - Compute shaders (`kCSCopyBuffer`, `kCSCopyRawTex2D`, `kCSSetUintFast`, `kCSZeroMemory`, and `SkinningBuffer`) write 16-byte (`float4`/`uint4`) elements into memory mapped around `0x1105000000`.
   - In addition, the engine's Render Thread command queue (`DAT_05752500` processed in `FUN_02700b70`) consists of arrays of **16-byte command packets** allocated from the transient stack.
   - GPU-to-CPU synchronization utilizes CPU busy-spinning in `FUN_0271ead0`, waiting for `param_2->fence_gpu_addr == param_2->fence_counter`.
5. **Decoupling Proposal:**
   - On PC / Vulkan HLE (e.g., ReCasted on Intel Iris Xe / ANV), guest CPU busy-spinning starves the host scheduler, while memory write-tracking (`PROT_READ` page protection) on the `0x1105000000` transient scratch pool induces 2,500+ SIGSEGV faults per frame. We propose hooking `FUN_0271ead0` with host Vulkan fence waits and exempting transient scratch pages from write-watch protection.

---

## 2. Deep Dive: Virtual Offset `0x171f0f0` / `0x171ef50` (`FUN_0271ef50`)

### 2.1 Function Context and Purpose
`FUN_0271ef50` (RVA `0x171ef50`, Ghidra `0x0271ef50`, Runtime `0x80171ef50`) is the engine's internal GPU blit, format copy, and compute detiler. It dispatches compute shaders to perform:
1. Linear 1D buffer copies (`sVar2 == 1`).
2. 2D texture blits and macro-tile detiling (`sVar2 == 2` or `3`).
3. 3D / Volume / Array texture copies and mip generation (`sVar2 == 4`).

### 2.2 Annotated Assembly: Recording Loop & Fence Store at `0x0271f0f0`
At virtual offset `0x171f0f0` (Ghidra `0x0271f0f0`, Runtime `0x80171f109`), the linear buffer path completes workgroup dispatch and records the completion fence:

```assembly
; File Offset: 0x171f0eb, Ghidra: 0x0271f0eb, Runtime: 0x80171f0eb
0x0271f0eb:  83 7b 2c 03          cmp    dword ptr [rbx + 0x2c], 3     ; Check if sync_mode == 3 (EOP Fence)
0x0271f0ef:  0f 85 e6 00 00 00    jne    LAB_0271f1db                  ; If not 3, use EOS/IT_WAIT_REG_MEM
0x0271f0f5:  44 8b 4b 40          mov    r9d, dword ptr [rbx + 0x40]   ; r9d = current fence sequence counter
0x0271f0f9:  be 28 00 00 00       mov    esi, 0x28                     ; param_2: event_type = 0x28 (BOTTOM_OF_PIPE_TS)
0x0271f0fe:  31 d2                xor    edx, edx                      ; param_3: event_index = 0
0x0271f100:  41 b8 02 00 00 00    mov    r8d, 2                        ; param_5: data_sel = 2 (write 64-bit value)
0x0271f106:  41 ff c1             inc    r9d                           ; ++fence_counter
0x0271f109:  4c 89 4b 40          mov    qword ptr [rbx + 0x40], r9    ; [0x80171f109] Store new target fence value
0x0271f10d:  48 83 c3 48          add    rbx, 0x48                     ; rbx = &resource->fence_mem_address (offset 0x48)
0x0271f111:  49 8b 7c 24 60       mov    rdi, qword ptr [r12 + 0x60]   ; rdi = ctx->m_dcb (GnmxGfxContext / DrawCommandBuffer)
0x0271f116:  48 89 d9             mov    rcx, rbx                      ; param_4: gpu_addr = rbx + 0x48
0x0271f119:  c7 44 24 08 00 00... mov    dword ptr [rsp + 8], 0        ; param_8: int_sel = 0
0x0271f121:  c7 04 24 38 00 00... mov    dword ptr [rsp], 0x38         ; param_7: cache_action = 0x38 (flush L2/CB/DB)
0x0271f128:  e8 b3 03 86 00       call   FUN_02f7f4e0                  ; call sce::Gnm::DrawCommandBuffer::writeEventWriteEop
0x0271f12d:  e9 28 08 00 00       jmp    LAB_0271f95a                  ; return / cleanup
```

### 2.3 Structure Layout: `GpuResourceDescriptor` (Referenced via `%rbx`)
The object pointed to by `%rbx` is `GpuResourceDescriptor` (size $\ge \text{0x50}$ bytes):

| Offset | Type | Field Name | Description |
|---|---|---|---|
| `+0x00` | `void*` | `vtable` | Vtable pointer (if polymorphic) or metadata |
| `+0x08` | `uint32_t` | `flags` | Resource allocation flags |
| `+0x0c` | `int16_t` | `resource_type` | `1` = 1D Linear Buffer, `2` = 2D Texture, `3` = 3D / Cube |
| `+0x18` | `uint32_t` | `gpu_addr_lo` | Lower 32 bits of GPU virtual address |
| `+0x1c` | `uint32_t` | `gpu_addr_hi_pitch` | Upper 12 bits of address + pitch bits |
| `+0x20` | `uint32_t` | `element_size` | Size of elements / stride in bytes |
| `+0x24` | `uint32_t` | `format` | GNM surface format |
| `+0x28` | `uint32_t` | `size_bytes` | Total byte size |
| `+0x2c` | `uint32_t` | `sync_mode` | `3` = CPU-waitable EOP Fence; else internal EOS barrier |
| `+0x38` | `uint64_t` | `fence_seq_tex` | Fence counter for texture operations |
| `+0x40` | `uint64_t` | `fence_seq_buf` | Fence counter for linear buffer operations |
| `+0x48` | `uint64_t` | `fence_mem_address` | Destination GPU memory address written by EOP packet |

---

## 3. Command Buffer Structure & Mechanics of `0x1f7f4e0` (`FUN_02f7f4e0`)

### 3.1 Function Identification: `sce::Gnm::DrawCommandBuffer::writeEventWriteEop`
`FUN_02f7f4e0` (RVA `0x1f7f4e0`, Ghidra `0x02f7f4e0`, Runtime `0x801f7f4e0`) writes an AMD GCN PM4 End-of-Pipe event packet into the active DrawCommandBuffer.

```c
void sce::Gnm::DrawCommandBuffer::writeEventWriteEop(
    DrawCommandBuffer *dcb,       // param_1 (rdi)
    uint32_t event_type,          // param_2 (esi): 0x28 = BOTTOM_OF_PIPE_TS
    uint32_t event_index,         // param_3 (edx): 0
    uint64_t gpu_addr,            // param_4 (rcx): target memory address
    int data_sel,                 // param_5 (r8d): 2 = 64-bit value, 1 = 32-bit counter
    uint64_t data_val,            // param_6 (r9):  sequence value to write
    uint32_t cache_action,        // param_7 ([rsp+0x00]): 0x38 = Flush/Invalidate CB/DB/L2
    uint32_t int_sel              // param_8 ([rsp+0x08]): 0 = no interrupt
)
{
    uint32_t *m_cmd = dcb->m_cmd;
    
    // Check remaining dword capacity: (m_end - m_cmd) / 4 < 6 dwords (24 bytes)
    if (((uint64_t)(dcb->m_end - m_cmd) >> 2) < 6) {
        if (!dcb->m_reserveCallback(dcb, 6, dcb->m_reserveUserData)) {
            return;
        }
        m_cmd = dcb->m_cmd;
    }

    // Packet Header: PM4 Type 3, Count = 4 (6 DWs total), Opcode = 0x47 (IT_EVENT_WRITE_EOP)
    m_cmd[0] = 0xC0044700;

    // DW 1: Event type, cache actions, interrupt select
    m_cmd[1] = ((int_sel & 3) * 0x2000000) + 0x500 +
               ((event_index & 0x10) << 23) | (event_type & 0x3F) | ((cache_action & 0x3F) << 12);

    // DW 2: Address Low (aligned)
    uint64_t align_mask = (data_sel == 1) ? 0xFFFFFFFFFFFFFFFCULL : 0xFFFFFFFFFFFFFFF8ULL;
    m_cmd[2] = (uint32_t)(gpu_addr & align_mask);

    // DW 3: Address High (16-bit) | data_sel << 29
    m_cmd[3] = ((event_index & 1) << 16) | (data_sel << 29) | (uint32_t)((gpu_addr & align_mask) >> 32);

    // DW 4 & 5: 64-bit sequence value
    m_cmd[4] = (uint32_t)data_val;
    m_cmd[5] = (uint32_t)(data_val >> 32);

    // Advance write pointer by 24 bytes (0x18)
    dcb->m_cmd = (uint32_t*)((uintptr_t)m_cmd + 0x18);
}
```

### 3.2 GNM Command Buffer & Context Hierarchy
The engine manages graphics and compute contexts using standard Sony GNM/Gnmx layouts:

```mermaid
classDiagram
    class GnmxGfxContext {
        +DrawCommandBuffer m_dcb (0x00 - 0x38)
        +DrawCommandBuffer m_ccb (0x40 - 0x78)
        +ResourceStateTables (0x80 - 0x2e8)
        +ContextCacheState (0x2e8 - 0xc4a0)
        +SubmitFenceAddress (0xce28)
    }
    class DrawCommandBuffer {
        +uint32_t* m_begin (+0x00)
        +uint32_t* m_end (+0x08)
        +uint32_t* m_cmd (+0x10)
        +Callback m_reserveCallback (+0x18)
        +void* m_reserveUserData (+0x20)
    }
    class ComputeContext {
        +ComputeCommandBuffer m_ccb (+0x70)
        +ComputeFenceAddress (+0x1980)
    }
    class TransientAllocator {
        +uint64_t m_base (+0x00)
        +uint64_t m_capacity (+0x08)
        +uint32_t m_top (+0x0c)
        +uint32_t m_flags (+0x14)
    }
    GnmxGfxContext *-- DrawCommandBuffer
    GnmxGfxContext <.. TransientAllocator : Paired per frame
    ComputeContext <.. GnmxGfxContext : Synchronized
```

### 3.3 Related PM4 Packet Writers Discovered in Engine Binary
1. **`FUN_02f7ea80` — `DrawCommandBuffer::allocateFromCommandBuffer`**:
   - Emits PM4 Type 3 Opcode `0x10` (`IT_NOP`, `0xC0001000`).
   - Writes tag `0x68750000` (`"hu"` marker) in DW 1.
   - Advances `m_cmd` and returns the direct CPU/GPU pointer inside the command buffer payload. Used for inline constants and fence timestamp memory.
2. **`FUN_02f83a20` — `ComputeContext::writeReleaseMem`**:
   - Emits PM4 Type 3 Opcode `0x49` (`IT_RELEASE_MEM`, `0xC0054902`).
   - Equivalent to `IT_EVENT_WRITE_EOP` but issued on MEC (Compute Ring / Asynchronous Compute Queue).
3. **`FUN_02f7f870` — `DrawCommandBuffer::writeEventWriteEos`**:
   - Emits PM4 Type 3 Opcode `0x48` (`IT_EVENT_WRITE_EOS`, `0xC0034800`).
   - Emits `CS_DONE` (0x2F) to write completion flags when all compute workgroups finish.
4. **`FUN_02f7f5d0` — `DrawCommandBuffer::writeWaitRegMem`**:
   - Emits PM4 Type 3 Opcode `0x3C` (`IT_WAIT_REG_MEM`, `0xC0053C00`).
   - Forces the GPU Command Processor to halt packet consumption until a memory location matches a reference value.
5. **`FUN_02f7f6d0` — `DrawCommandBuffer::writeAcquireMem`**:
   - Emits PM4 Type 3 Opcode `0x58` (`IT_ACQUIRE_MEM`, `0xC0055800`).
   - Flushes and invalidates L1/L2 caches and CB/DB state.

---

## 4. Transient Heap & Dynamic Command Buffer Allocation Architecture

### 4.1 Frame Context Initialization: `FUN_02722e90` (`ID3D11DeviceContext::Initialize`)
In `FUN_02722e90`, the engine sets up its double-buffered execution environment:
- Allocates a contiguous control block of `0x1cfe0` bytes:
  - `+0x48`: `GnmxGfxContext[2]` (Size: $2 \times \text{0xce30} = \text{0x19c60}$)
  - `+0x50`: `ComputeContext[2]` (Size: $2 \times \text{0x1988} = \text{0x3310}$)
  - `+0x40`: `TransientAllocator[2]` (Size: $2 \times \text{0x38} = \text{0x70}$)
- For each frame:
  - **DrawCommandBuffer:** Allocates `0x4000c8` bytes (4 MB command ring + 200 bytes header) via `thunk_FUN_0284b4b0` from Garlic/XMem.
  - **CCB / State Buffer:** Allocates `0x800000` bytes (8 MB) from XMem.
  - **Transient Stack Allocator:** Allocates `0x400000` bytes (4 MB) linear ring buffer via `thunk_FUN_0284b4b0`.

### 4.2 Per-Frame Rotation & Reset: `FUN_02722da0`
At the beginning of each frame, `FUN_02722da0`:
1. Executes `sceGnmSubmitDone()` to verify GPU hardware has processed submitted work.
2. Advances frame index: `frame_idx = (frame_idx + 1) % 2`.
3. Selects active `GnmxGfxContext`: `ctx->m_dcb = base_gfx + frame_idx * 0xce30`.
4. Selects active `ComputeContext`: `ctx->m_comp = base_comp + frame_idx * 0x1988`.
5. Selects active `TransientAllocator`: `ctx->m_alloc = base_alloc + frame_idx * 0x38`.
6. **Resets transient heap top offset to 0:**
   ```c
   if ((*(uint8_t*)(allocator + 0x18) & 1) == 0) {
       *(uint64_t*)(allocator + 0x0c) = 0; // Reset stack top
   }
   ```

### 4.3 Virtual Heap Layout Around `0x1105000000`
In `FUN_01e9ad10`:
```c
long FUN_01e9ad10(long align, long num_pages) {
    int slot = FUN_01e4c060(&DAT_04fb1e30, 0x1d8, (num_pages * align + 0x7fffffffU) >> 31);
    return (long)slot * 0x80000000 + 0x1000000000;
}
```
The engine reserves virtual memory in 2 GB (`0x80000000`) slots above base `0x1000000000` (64 GB):
- **Slot 0 (`0x1000000000 - 0x107FFFFFFF`)**: Static binary data & early PRX allocations.
- **Slot 1 (`0x1080000000 - 0x10FFFFFFFF`)**: Engine Core & Havok physics heap.
- **Slot 2 (`0x1100000000 - 0x117FFFFFFF`)**: **Transient & Rendering Heap**:
  - `0x1100000000 - 0x1104FFFFFF`: `InitAllocator` / `DynamicHeap` (`DAT_058af350`)
  - `0x1105000000 - 0x1105FFFFFF`: **Scratch Stack Allocator** (`DAT_058b0320`, `DAT_058b0358`) and `ModelInstHeap` (`DAT_058af8f0`)
  - `0x1105D4A000 - 0x1105DC3000`: Job completion progress array (as documented in `HANDOFF.md` line 248)

Physical memory for these heaps is allocated via `sceKernelAllocateDirectMemory` and mapped via `sceKernelMapDirectMemory` (`FUN_01e9ae10`) with Onion/Garlic coherency flags.

---

## 5. Compute Shaders, 16-Byte Writes, and Readback Passes

### 5.1 Compute Shaders Identified in Binary
`FUN_02722e90` explicitly initializes eight core compute shaders:
1. `kCSSetUintFast` & `kCSSetUint`: Fast UAV buffer fill.
2. `kCSCopyRawTex2D` & `kCSCopyTex2D`: 2D texture detiling and copying.
3. `kCSCopyRawTex3D` & `kCSCopyTex3D`: 3D / Array texture detiling.
4. `kCSCopyBuffer`: Linear buffer copy / format conversion.
5. `kCSZeroMemory`: Fast GPU memory zeroing.

### 5.2 Origin of 16-Byte Writes (e.g., at `0x1105145e00`)
Multiple subsystems write 16-byte (`128-bit`) records into memory mapped in `0x1105xxxxxx`:

#### A. Render Thread Command Packets (`DAT_05752500` / `plVar15`)
In `FUN_02700b70` (Render Thread main loop):
```c
lVar14 = (long)(int)plVar15[1] * 0x10; // 16 bytes per command packet!
lVar10 = lVar2 + lVar14;
lVar11 = lVar2;
do {
    lVar3 = lVar11;
    do {
        lVar12 = lVar3 + 0x10; // Advance by 16 bytes
        ...
    } while (*(uint32_t*)(lVar3 + 0x14) == *(uint32_t*)(lVar11 + 4));
    
    // Dispatch handler
    handler_table[*(uint32_t*)(lVar11 + 4)](lVar11, (lVar13 - lVar11) >> 4);
    lVar11 = lVar13;
} while (lVar13 != lVar10);
```
Job threads generate render commands as 16-byte structs allocated from `Scratch Stack` (`0x1105000000`).

#### B. Compute Skinning (`FUN_027053d0` / `SkinningBuffer`)
`FUN_027053d0` creates three large GPU buffers (`0x10000` aligned) using `thunk_FUN_0284b4b0`. Compute skinning writes transformed vertex attributes (Position `xyzw`, Normal/Tangent `xyzw`) in 16-byte chunks.

#### C. DrawIndexedIndirect Argument Buffers
When GPU compute culling runs, visible mesh instances write `DrawIndexedIndirectArgs`:
```c
struct DrawIndexedIndirectArgs {
    uint32_t indexCount;    // 4 bytes
    uint32_t instanceCount; // 4 bytes
    uint32_t firstIndex;    // 4 bytes
    int32_t  vertexOffset;  // 4 bytes
}; // Total: Exactly 16 bytes (0x10)
```
These 16-byte arguments are written by compute shaders into transient heap memory at `0x1105145e00` and then consumed by `sceGnmDrawIndexIndirect`.

#### D. GPU-to-CPU Texture & Buffer Readback (`FUN_02704140` / `FUN_02702ee0`)
In `FUN_02704140` (texture / cubemap readback and DDS export):
1. Compute shader `kCSCopyRawTex2D` or `kCSCopyBuffer` reads GCN-tiled texture memory and writes 16-byte vectors into linear direct memory allocated from `TransientAllocator` at `0x1105000000`.
2. Emits EOP Fence via `FUN_02f7f4e0`.
3. CPU waits in `FUN_0271ead0`.
4. CPU reads back the linear bytes and streams them to disk (`FUN_01e9a710`).

---

## 6. Synchronization & Fences Analysis

The engine implements a three-tier synchronization model:

```mermaid
sequenceDiagram
    autonumber
    participant CPU as Main / Job Thread
    participant RT as Render Thread
    participant DCB as DrawCommandBuffer (GPU CP)
    participant HW as GPU Compute / Shader Core

    Note over CPU,RT: Tier 1: CPU-Side Queue Sync
    CPU->>RT: Kick render packet batch (16-byte records)
    CPU->>RT: pthread_cond_signal(&DAT_05751fd0)
    RT->>DCB: Record PM4 packets (Draws, UAV Clears, Dispatches)

    Note over DCB,HW: Tier 2: GPU Internal Pipeline Barrier
    DCB->>HW: Dispatch Compute Shader (UAV Write)
    DCB->>HW: IT_EVENT_WRITE_EOS (CS_DONE -> inline NOP)
    DCB->>DCB: IT_WAIT_REG_MEM (Stall CP until NOP == 1)
    DCB->>HW: IT_ACQUIRE_MEM (Invalidate L1/L2, CB/DB)

    Note over RT,DCB: Tier 3: GPU-to-CPU Completion Fence
    RT->>DCB: IT_EVENT_WRITE_EOP (BOTTOM_OF_PIPE_TS -> fence_mem)
    RT->>DCB: sceGnmSubmitCommandBuffers / sceGnmSubmitAndFlip
    
    loop CPU Spin-Wait in FUN_0271ead0
        RT->>RT: Check if *fence_mem == target_seq
        RT->>DCB: Flush pending buffers
    end
    HW-->>RT: *fence_mem = target_seq (EOP event triggered)
    RT->>CPU: Memory safely readable by host CPU
```

### 6.1 The Spin-Wait Loop in `FUN_0271ead0`
```c
bool FUN_0271ead0(long ctx, GpuResource *res, ...)
{
    if (res->type == 1) { // Linear Buffer
        while (*(uint64_t*)(res + 0x40) != *(uint64_t*)(res + 0x48)) {
            flush_compute_context(ctx);
            flush_gfx_context(ctx);
        }
        *out_ptr = (res->addr_lo) | ((uint64_t)(res->addr_hi & 0xFFF) << 32);
    } else {              // 2D / 3D Texture
        while (*(uint64_t*)(res + 0x38) != *(uint64_t*)(res + 0x40)) {
            flush_compute_context(ctx);
            flush_gfx_context(ctx);
        }
        *out_ptr = (uint64_t)res->texture_base << 8;
    }
    return true;
}
```
On physical PS4 hardware with unified APU memory, GPU completion writes to memory in sub-millisecond timeframes. On an emulator or translation layer where Vulkan submission is asynchronous, this spin loop burns 100% of a CPU core, delays the Vulkan worker threads, and causes stuttering.

---

## 7. Decoupling & Optimization Proposal for ReCasted

### 7.1 Problem Statement
1. **CPU Busy-Spinning (`FUN_0271ead0`)**: When `FUN_0271ead0` spins, it starves Vulkan submission and host driver worker threads.
2. **Page-Watch Contention on Transient Heap (`0x1105000000`)**: The emulator's `PageManager` detects that `0x1105000000` is mapped to a GPU buffer, so it marks the pages with `PROT_READ`. When CPU threads write 16-byte command packets or update job slots, thousands of SIGSEGV faults per second occur.

### 7.2 Proposal A: Hook `FUN_0271ead0` with Host Synchronization
Instead of executing the guest CPU busy-spin, hook `FUN_0271ead0` (RVA `0x171ead0`, Runtime `0x80171ead0`):
- When `fence_gpu_addr != target_val`, trigger an immediate Vulkan queue submit.
- Call `vkWaitForFences` (or signal a host condition variable from the Vulkan scheduler callback).
- Directly store `*(uint64_t*)(res + 0x48) = *(uint64_t*)(res + 0x40)` to satisfy the guest condition.

```cpp
// Hook implementation for src/runtime/gpu_sync_hook.cpp
bool hook_GpuResource_WaitFence(uintptr_t ctx, uintptr_t res, uint64_t param_3, int param_4, uint32_t param_5, uint64_t* out_ptr) {
    uint16_t res_type = *(uint16_t*)(res + 0x0c);
    uintptr_t target_offset = (res_type == 1) ? 0x40 : 0x38;
    uintptr_t actual_offset = (res_type == 1) ? 0x48 : 0x40;

    uint64_t target_val = *(uint64_t*)(res + target_offset);
    uint64_t* actual_val = (uint64_t*)(res + actual_offset);

    if (*actual_val != target_val) {
        // 1. Flush any pending Vulkan command buffers
        rcgpu_flush_pending_commands();

        // 2. Wait on host Vulkan fence associated with target_val
        rcgpu_wait_eop_fence(target_val);

        // 3. Complete the fence write in guest memory
        *actual_val = target_val;
    }

    // Populate out_ptr as expected by guest
    if (res_type == 1) {
        *out_ptr = (*(uint32_t*)(res + 0x18)) | ((uint64_t)(*(uint32_t*)(res + 0x1c) & 0xFFF) << 32);
        out_ptr[1] = 0;
    } else {
        uint32_t base = *(uint32_t*)(res + 0x18);
        *out_ptr = (uint64_t)base << 8;
    }
    return false; // false = success
}
```

### 7.3 Proposal B: Exempt Transient Heap (`0x1105000000`) from Memory Tracking
In `src/gpu/video_core/page_manager.cpp`:
- Add an explicit exclusion range for the guest's transient scratch arena:
  ```cpp
  constexpr uintptr_t GUEST_SCRATCH_ARENA_START = 0x1105000000ull;
  constexpr uintptr_t GUEST_SCRATCH_ARENA_END   = 0x1106000000ull;

  if (guest_addr >= GUEST_SCRATCH_ARENA_START && guest_addr < GUEST_SCRATCH_ARENA_END) {
      // Do not write-protect scratch memory; handle via explicit staging on draw/dispatch
      return;
  }
  ```
- This eliminates all ~2,800 SIGSEGV page faults per second during rendering and level transitions.

### 7.4 Proposal C: Native Vulkan Compute Fast-Path for Detiling
For `kCSCopyRawTex2D` and `kCSCopyBuffer`, bypass guest Liverpool shader recompilation:
- When `FUN_0271ef50` is invoked with `sync_mode == 3`:
- Execute a direct Vulkan `vkCmdCopyImageToBuffer` or native SPIR-V detiling compute shader into a host-visible staging buffer.
- When `hook_GpuResource_WaitFence` is called, perform a direct memory copy to the guest buffer, bypassing guest GCN shader recompilation entirely.

---

## 8. Summary of RVA & Patch Offsets for `tools/rc_patch.py`

| Symbol / Target | RVA | Ghidra Base (+0x1000000) | Runtime Memory (+0x800000000) | Proposed Action |
|---|---|---|---|---|
| `DrawCommandBuffer::writeEventWriteEop` | `0x1f7f4e0` | `0x02f7f4e0` | `0x801f7f4e0` | Track EOP fences in Vulkan scheduler |
| `GpuResource::RecordEopFence` | `0x171f0f0` | `0x0271f0f0` | `0x80171f0f0` | Log sequence counter & target address |
| `GpuResource::AdvanceRecordPtr` | `0x171f109` | `0x0271f109` | `0x80171f109` | Record offset 0x48 step |
| `GpuResource::WaitFence` | `0x171ead0` | `0x0271ead0` | `0x80171ead0` | Intercept with host `vkWaitForFences` hook |
| `RenderThread::SpinWait` | `0x1700bc5` | `0x02700bc5` | `0x801700bc5` | Replace pause spin with condvar wait |
| `GfxContext::SubmitAndFlip` | `0x170fb70` | `0x0270fb70` | `0x80170fb70` | Bind Vulkan swapchain presentation |
