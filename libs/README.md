# libs/ — third-party dependencies

Libraries are bundled directly for out-of-the-box source builds on both Linux and Windows.

## Git Submodules (Large dependencies)
Tracked with `shallow = true` in `.gitmodules`. Pull them using:
```bash
git submodule update --init --recursive --depth 1
```

| Submodule | Upstream | Description |
|---|---|---|
| `libs/SDL3` | https://github.com/libsdl-org/SDL.git | Windowing, audio, and gamepad input backend |
| `libs/abseil-cpp` | https://github.com/abseil/abseil-cpp.git | Google Abseil C++ core libraries |
| `libs/vulkan-headers` | https://github.com/KhronosGroup/Vulkan-Headers.git | Khronos Vulkan headers with modern extensions |
| `libs/zydis` | https://github.com/zyantific/zydis.git | Fast x86/x86-64 disassembler |

## Vendored Libraries (Lightweight / Header-Only)
Tracked directly in git:

| Directory | Source | Description |
|---|---|---|
| `libs/libatrac9/` | Alex Barney LibAtrac9 (MIT, C99) | ReCasted SIMD vectorization (AVX2/FMA), handle pooling for HLE `sceAjm` |
| `libs/fmt/` | {fmt} (MIT) | Formatting library for logging and diagnostics |
| `libs/magic_enum/` | Neargye/magic_enum (MIT) | Header-only C++17 enum reflection |
| `libs/robin-map/` | Tessil/robin-map (MIT) | Header-only fast Robin Hood hash map |
| `libs/vma/` | GPUOpen VulkanMemoryAllocator (MIT) | Header-only Vulkan memory allocator |
| `libs/xxhash/` | Cyan4973 xxHash (BSD) | Fast non-cryptographic hash algorithm |

## Helper Scripts
- `setup-deps.sh`: Host setup script for Linux/Fedora developers (installs toolchains and dev packages).
- `dl/`: Local checkout cache (gitignored).
