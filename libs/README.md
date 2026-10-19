# libs/ — third-party material that lives outside git-tracked upstreams

`dl/` (gitignored, persistent) holds source checkouts fetched once so a `/tmp`
wipe or reboot does not force re-downloads:

| dir | upstream | used for |
|---|---|---|
| `dl/magic_enum` | https://github.com/Neargye/magic_enum.git | `find_package(magic_enum)` in the bbport GPU build (no Fedora package) |
| `dl/vma` | https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator.git | `find_package(VulkanMemoryAllocator)` (no Fedora package). NOTE: correct org is `GPUOpen-LibrariesAndSDKs`, not `GPUOpen-Effects` (that URL 404s as an auth prompt!) |
| `dl/vulkan-headers` | https://github.com/KhronosGroup/Vulkan-Headers.git | newer than Fedora's (need `VK_VALVE_shader_mixed_float_dot_product`); installed to `/usr/local` so CMake prefers it |
| `dl/SDL3` | https://github.com/libsdl-org/SDL.git | SDL3 source tree for portable Windows / offline builds |
| `dl/robin-map` | https://github.com/Tessil/robin-map.git | C++ fast hash map headers |
| `dl/xxHash` | https://github.com/Cyan4973/xxHash.git | xxHash source checkout |
| `dl/fmt` | https://github.com/fmtlib/fmt.git | {fmt} formatting library |
| `dl/zydis` | https://github.com/zyantific/zydis.git | Zydis x86/x86-64 disassembler |

`setup-deps.sh` reinstalls everything: dnf packages, the three checkouts above
(+ bbport's own git submodules), `cmake --install` to `/usr/local`, the
hand-written `ZydisConfig.cmake` shim (Fedora ships the lib without a CMake
package), and the Python packages. Idempotent — safe to re-run.
System-wide installs (`/usr/local`, dnf) survive reboots; only `/tmp` does not.

## Vendored libraries

- `libs/libatrac9/` — Alex Barney's LibAtrac9 (MIT, C99) with ReCasted SIMD vectorization (AVX2/FMA), one-time static table caching, and ATRAC handle pooling for HLE `sceAjm`.
