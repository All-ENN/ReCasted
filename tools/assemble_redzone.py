#!/usr/bin/env python3
import pathlib

ROOT = pathlib.Path(__file__).resolve().parent.parent

with open(ROOT / 'external/shadPS4/src/core/cpu_patches.h', 'r', encoding='utf-8') as f:
    cph = f.readlines()
with open(ROOT / 'external/shadPS4/src/core/cpu_patches.cpp', 'r', encoding='utf-8') as f:
    cpc = f.readlines()
with open(ROOT / 'external/shadPS4/src/core/loader/dwarf.h', 'r', encoding='utf-8') as f:
    dh = f.readlines()
with open(ROOT / 'external/shadPS4/src/core/loader/dwarf.cpp', 'r', encoding='utf-8') as f:
    dc = f.readlines()

out = []

out.append("""// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Ahead-Of-Time Windows System V AMD64 Red Zone static patcher.
// Programmatically extracted verbatim from upstream shadPS4 (PR #4802 by Valdis Bogdāns, w1naenator, and the shadPS4 team).

#include "redzone_aot.h"
#include <cstdio>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <vector>
#include <array>
#include <map>
#include <set>
#include <unordered_set>
#include <unordered_map>
#include <optional>
#include <span>
#include <bitset>
#include <algorithm>
#include <climits>
#include <limits>
#include <memory>
#include <mutex>

#ifdef _WIN32
#ifndef ZYDIS_STATIC_BUILD
#define ZYDIS_STATIC_BUILD
#endif
#ifndef ZYCORE_STATIC_BUILD
#define ZYCORE_STATIC_BUILD
#endif
#include <windows.h>
#include <Zydis/Zydis.h>
#include <fmt/format.h>
#include "gpu/shim/xbyak/xbyak.h"
#include "gpu/shim/xbyak/xbyak_util.h"

using namespace Xbyak::util;

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using s8 = int8_t;
using s16 = int16_t;
using s32 = int32_t;
using s64 = int64_t;

#define LOG_WARNING(cat, fmt_str, ...) fprintf(stderr, "[RedZone AOT] %s\\n", fmt::format(fmt_str, ##__VA_ARGS__).c_str())
#define LOG_ERROR(cat, fmt_str, ...) fprintf(stderr, "[RedZone AOT] %s\\n", fmt::format(fmt_str, ##__VA_ARGS__).c_str())
#define LOG_CRITICAL(cat, fmt_str, ...) fprintf(stderr, "[RedZone AOT] %s\\n", fmt::format(fmt_str, ##__VA_ARGS__).c_str())
#define ASSERT(cond) do { if (!(cond)) { fprintf(stderr, "[RedZone AOT] Assertion failed: %s at %s:%d\\n", #cond, __FILE__, __LINE__); } } while (0)
#define UNREACHABLE_MSG(msg) do { fprintf(stderr, "[RedZone AOT] Unreachable: %s\\n", msg); abort(); } while (0)

namespace Common {
struct Decoder {
    static Decoder* Instance() {
        static Decoder s_instance;
        return &s_instance;
    }
    ZydisDecoder m_decoder;
    Decoder() {
        ZydisDecoderInit(&m_decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    }
    ZyanStatus decodeInstruction(ZydisDecodedInstruction& inst, ZydisDecodedOperand* operands,
                                 const void* data, u64 size = 15) {
        return ZydisDecoderDecodeFull(&m_decoder, data, size, &inst, operands);
    }
};
}

""")

# DWARF headers (dwarf.h 10..44)
out.append('// --- Verbatim from external/shadPS4/src/core/loader/dwarf.h (lines 10..44) ---\n')
out.extend(dh[9:44])
out.append('\n')

# DWARF implementation (dwarf.cpp 10..184)
out.append('// --- Verbatim from external/shadPS4/src/core/loader/dwarf.cpp (lines 10..184) ---\n')
out.extend(dc[9:184])
out.append('\n} // namespace Dwarf\n\n')

# RedZonePatchResult (cpu_patches.h 34..73)
out.append('// --- Verbatim from external/shadPS4/src/core/cpu_patches.h (lines 34..73) ---\n')
out.extend(cph[33:73])
out.append('\n')

# PatchFilter, InstructionGenerator, PatchInfo, NearJumpSize (cpu_patches.cpp 918..932)
out.append('// --- Verbatim from external/shadPS4/src/core/cpu_patches.cpp (lines 918..932) ---\n')
out.extend(cpc[917:932])
out.append('\n')

# Patches map stub + forward declaration of PatchModule and TryPatch
out.append('''static const std::unordered_map<ZydisMnemonic, std::vector<PatchInfo>> Patches;
struct PatchModule;
static std::pair<bool, u64> TryPatch(u8* code, PatchModule* module, bool allow_trampoline = true);
''')

# PatchModule, modules, HandleTrampolineError, GetModule, GetContainingModule (cpu_patches.cpp 967..1021)
out.append('// --- Verbatim from external/shadPS4/src/core/cpu_patches.cpp (lines 967..1021) ---\n')
out.extend(cpc[966:1021])
out.append('\n')

out.append('''static std::pair<bool, u64> TryPatch(u8* code, PatchModule* module, bool allow_trampoline) {
    (void)code; (void)module; (void)allow_trampoline;
    return std::make_pair(false, 1);
}
''')

# GuestRedZoneSize up to end of PatchSegmentStatically (cpu_patches.cpp 1358..2548)
out.append('// --- Verbatim from external/shadPS4/src/core/cpu_patches.cpp (lines 1358..2548) ---\n')
out.extend(cpc[1357:2548])
out.append('\n')

# PatchRedZoneMemoryInstructions (cpu_patches.cpp 2632..2635)
out.append('// --- Verbatim from external/shadPS4/src/core/cpu_patches.cpp (lines 2632..2635) ---\n')
out.extend(cpc[2631:2635])
out.append('\n')

# RegisterPatchModule (cpu_patches.cpp 2703..2712)
out.append('''static std::once_flag init_flag;
static void PatchesInit() {}
''')
out.append('// --- Verbatim from external/shadPS4/src/core/cpu_patches.cpp (lines 2703..2712) ---\n')
out.extend(cpc[2702:2712])
out.append('\n')

# In-memory helper FindEhFrameHdr + aot_patch_redzone entrypoint
out.append('''
static const unsigned char* FindEhFrameHdr(const unsigned char *image, size_t image_size) {
    if (!image || image_size < 16) return nullptr;
    for (size_t offset = 0; offset + 16 <= image_size; offset += 4) {
        if (image[offset] == 0x01 &&
            image[offset + 1] == 0x1b &&
            image[offset + 2] == 0x03 &&
            image[offset + 3] == 0x3b) {

            uintptr_t hdr_start = reinterpret_cast<uintptr_t>(image + offset);
            uintptr_t hdr_end = reinterpret_cast<uintptr_t>(image + image_size);
            Dwarf::EHHeaderInfo info{};
            if (Dwarf::DecodeEHHdr(hdr_start, hdr_end, info)) {
                if (info.fde_count > 100 && info.fde_count < 1000000) {
                    return image + offset;
                }
            }
        }
    }
    return nullptr;
}

#endif // _WIN32

extern "C" bool aot_patch_redzone(unsigned char *image, size_t image_size,
                                  uint64_t text_vaddr, uint64_t text_size,
                                  unsigned char *tramp_buf, size_t tramp_cap) {
#ifdef _WIN32
    if (!image || image_size == 0 || text_size == 0 || !tramp_buf || tramp_cap == 0) {
        fprintf(stderr, "[RedZone AOT] Invalid parameters\\n");
        return false;
    }

    const unsigned char *eh_hdr = FindEhFrameHdr(image, image_size);
    if (!eh_hdr) {
        fprintf(stderr, "[RedZone AOT] .eh_frame_hdr pattern not found in image\\n");
        return false;
    }

    uintptr_t eh_hdr_start = reinterpret_cast<uintptr_t>(eh_hdr);
    uintptr_t eh_hdr_end = reinterpret_cast<uintptr_t>(image + image_size);

    Dwarf::EHHeaderInfo hdr_info{};
    if (!Dwarf::DecodeEHHdr(eh_hdr_start, eh_hdr_end, hdr_info)) {
        fprintf(stderr, "[RedZone AOT] Failed to decode .eh_frame_hdr at image +0x%llx\\n",
                (unsigned long long)(eh_hdr - image));
        return false;
    }

    std::vector<uintptr_t> function_starts;
    if (!Dwarf::DecodeEHHdrTable(hdr_info, eh_hdr_end, function_starts)) {
        fprintf(stderr, "[RedZone AOT] Failed to decode EH table (fde_count: %zu)\\n", hdr_info.fde_count);
        return false;
    }

    printf("[RedZone AOT] Found .eh_frame_hdr at image +0x%llx (%zu functions registered in DWARF EH table)\\n",
           (unsigned long long)(eh_hdr - image), function_starts.size());

    static bool s_module_registered = false;
    if (!s_module_registered) {
        RegisterPatchModule(image, image_size, tramp_buf, tramp_cap);
        s_module_registered = true;
    }

    uint64_t seg_start = reinterpret_cast<uint64_t>(image + text_vaddr);
    RedZonePatchResult res = PatchRedZoneMemoryInstructions(seg_start, text_size, function_starts);

    auto* module = GetContainingModule(reinterpret_cast<void*>(seg_start));
    size_t tramp_used = module ? module->trampoline_gen.getSize() : 0;
    printf("[RedZone AOT] Static patching complete: %llu functions scanned (%llu red-zone functions), "
           "%llu / %llu memory accesses protected (%llu short, %llu stack-dep, %llu control-flow, %llu unrelocatable), "
           "%zu / %zu bytes trampolines used.\\n",
           (unsigned long long)res.function_count,
           (unsigned long long)res.red_zone_function_count,
           (unsigned long long)res.patched_memory_instruction_count,
           (unsigned long long)res.memory_instruction_count,
           (unsigned long long)res.short_memory_instruction_count,
           (unsigned long long)res.stack_dependent_memory_instruction_count,
           (unsigned long long)res.control_flow_memory_instruction_count,
           (unsigned long long)res.unrelocatable_memory_instruction_count,
           tramp_used, tramp_cap);

    return true;
#else
    (void)image; (void)image_size; (void)text_vaddr; (void)text_size;
    (void)tramp_buf; (void)tramp_cap;
    return true;
#endif
}
''')

with open(ROOT / 'src/loader/redzone_aot.cpp', 'w', encoding='utf-8') as f:
    f.writelines(out)

print(f'Successfully assembled {ROOT / "src/loader/redzone_aot.cpp"} ({len(out)} lines)')
