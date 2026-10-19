#!/usr/bin/env bash
# Reproducible host environment for the rcps4 builds (bbport GPU library +
# rcps4 probe). Idempotent: re-running after a reboot is safe.
# Needs passwordless sudo for the dnf / /usr/local steps.
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "$0")/.." && pwd)"
DL="$ROOT/libs/dl"
export GIT_TERMINAL_PROMPT=0

echo "== dnf packages =="
sudo dnf install -y --skip-unavailable \
    gcc gcc-c++ gnumake cmake ninja-build pkg-config python3 python3-pip \
    vulkan-headers vulkan-loader-devel sdl3-devel \
    glslang glslang-devel spirv-tools-devel \
    fmt-devel boost-devel robin-map-devel xxhash-devel \
    xbyak-devel zydis-devel spirv-headers-devel miniz-devel \
    libx11-devel libxcb-devel wayland-devel ffmpeg-devel \
    gdb valgrind lz4-devel \
    mingw64-gcc mingw64-gcc-c++ mingw64-binutils mingw64-crt \
    mingw64-headers mingw64-winpthreads mingw64-winpthreads-static \
    mingw64-SDL3 mingw64-vulkan-headers mingw64-vulkan-loader \
    mingw64-boost mingw64-zlib 2>&1 | tail -n 1

echo "== git checkouts into libs/dl =="
clone() {
    if [[ -f "$DL/$2/CMakeLists.txt" || -f "$DL/$2/README.md" || -f "$DL/$2/Makefile" ]]; then
        echo "have $2, skipping clone"
    else
        git -c credential.helper= clone --depth 1 "$1" "$DL/$2"
    fi
}
clone https://github.com/Neargye/magic_enum.git magic_enum
clone https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator.git vma
clone https://github.com/KhronosGroup/Vulkan-Headers.git vulkan-headers
clone https://github.com/libsdl-org/SDL.git SDL3
clone https://github.com/Tessil/robin-map.git robin-map
clone https://github.com/Cyan4973/xxHash.git xxHash
clone https://github.com/fmtlib/fmt.git fmt
clone https://github.com/zyantific/zydis.git zydis

echo "== install to /usr/local =="
sudo cmake -S "$DL/magic_enum" -B "$DL/magic_enum/build" > /dev/null
sudo cmake --install "$DL/magic_enum/build" --prefix /usr/local > /dev/null
sudo cmake -S "$DL/vma" -B "$DL/vma/build" -DVMA_ENABLE_INSTALL=ON > /dev/null
sudo cmake --install "$DL/vma/build" --prefix /usr/local > /dev/null
sudo cmake -S "$DL/vulkan-headers" -B "$DL/vulkan-headers/build" > /dev/null
sudo cmake --install "$DL/vulkan-headers/build" --prefix /usr/local > /dev/null

echo "== ZydisConfig shim (Fedora ships the lib, no CMake package) =="
sudo mkdir -p /usr/local/lib/cmake/Zydis
sudo tee /usr/local/lib/cmake/Zydis/ZydisConfig.cmake > /dev/null << 'EOF'
# Minimal local config: Fedora ships libZydis.so + headers but no CMake package.
add_library(Zydis::Zydis UNKNOWN IMPORTED)
set_target_properties(Zydis::Zydis PROPERTIES
  IMPORTED_LOCATION "/usr/lib64/libZydis.so"
  INTERFACE_INCLUDE_DIRECTORIES "/usr/include")
EOF

echo "== bbport git submodules (into external/, network) =="
BB="$ROOT/external/bloodborne_pc"
have_mod() {
    case "$1" in
        gpu/third_party/fsr-vulkan) [[ -f "$BB/$1/CMakeLists.txt" ]];;
        gpu/third_party/imgui) [[ -f "$BB/$1/imgui.h" ]];;
        third_party/LibAtrac9) [[ -f "$BB/$1/C/src/libatrac9.h" ]];;
    esac
}
for mod in gpu/third_party/fsr-vulkan gpu/third_party/imgui third_party/LibAtrac9; do
    if have_mod "$mod"; then
        echo "have $mod, skipping"
    else
        url="$(grep -A1 "path = $mod" "$BB/.gitmodules" | grep url | awk '{print $3}')"
        git -c credential.helper= clone --depth 1 "$url" "$BB/$mod"
    fi
done

echo "== python packages =="
pip install --quiet lz4 texture2ddecoder numpy pillow 2>&1 | tail -n 1 || true
echo "setup-deps: OK"
