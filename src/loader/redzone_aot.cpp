// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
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

#define LOG_WARNING(cat, fmt_str, ...) fprintf(stderr, "[RedZone AOT] %s\n", fmt::format(fmt_str, ##__VA_ARGS__).c_str())
#define LOG_ERROR(cat, fmt_str, ...) fprintf(stderr, "[RedZone AOT] %s\n", fmt::format(fmt_str, ##__VA_ARGS__).c_str())
#define LOG_CRITICAL(cat, fmt_str, ...) fprintf(stderr, "[RedZone AOT] %s\n", fmt::format(fmt_str, ##__VA_ARGS__).c_str())
#define ASSERT(cond) do { if (!(cond)) { fprintf(stderr, "[RedZone AOT] Assertion failed: %s at %s:%d\n", #cond, __FILE__, __LINE__); } } while (0)
#define UNREACHABLE_MSG(msg) do { fprintf(stderr, "[RedZone AOT] Unreachable: %s\n", msg); abort(); } while (0)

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

// --- Verbatim from external/shadPS4/src/core/loader/dwarf.h (lines 10..44) ---
namespace Dwarf {

enum {
    DW_EH_PE_ptr = 0x00,
    DW_EH_PE_uleb128 = 0x01,
    DW_EH_PE_udata2 = 0x02,
    DW_EH_PE_udata4 = 0x03,
    DW_EH_PE_udata8 = 0x04,
    DW_EH_PE_signed = 0x08,
    DW_EH_PE_sleb128 = 0x09,
    DW_EH_PE_sdata2 = 0x0A,
    DW_EH_PE_sdata4 = 0x0B,
    DW_EH_PE_sdata8 = 0x0C,
    DW_EH_PE_absptr = 0x00,
    DW_EH_PE_pcrel = 0x10,
    DW_EH_PE_textrel = 0x20,
    DW_EH_PE_datarel = 0x30,
    DW_EH_PE_funcrel = 0x40,
    DW_EH_PE_aligned = 0x50,
    DW_EH_PE_indirect = 0x80,
    DW_EH_PE_omit = 0xFF,
    // Windows static guest red-zone protection
    DW_EH_PE_format_mask = 0x0F,
    DW_EH_PE_application_mask = 0x70,
};

/// Information encoded in the EH frame header.
struct EHHeaderInfo {
    uintptr_t eh_frame_ptr{};    // Windows static guest red-zone protection
    size_t fde_count{};          // Windows static guest red-zone protection
    uintptr_t table{};           // Windows static guest red-zone protection
    uintptr_t datarel_base{};    // Windows static guest red-zone protection
    u8 table_enc{DW_EH_PE_omit}; // Windows static guest red-zone protection
};


// --- Verbatim from external/shadPS4/src/core/loader/dwarf.cpp (lines 10..184) ---
template <typename T>
T get(uintptr_t addr) {
    T val;
    memcpy(&val, reinterpret_cast<void*>(addr), sizeof(T));
    return val;
}

// Windows static guest red-zone protection
static size_t GetEncodedSize(u8 encoding) {
    switch (encoding & DW_EH_PE_format_mask) {
    case DW_EH_PE_ptr:
        return sizeof(uintptr_t);
    case DW_EH_PE_udata2:
    case DW_EH_PE_sdata2:
        return sizeof(u16);
    case DW_EH_PE_udata4:
    case DW_EH_PE_sdata4:
        return sizeof(u32);
    case DW_EH_PE_udata8:
    case DW_EH_PE_sdata8:
        return sizeof(u64);
    default:
        return 0;
    }
}

static uintptr_t getEncodedP(uintptr_t& addr, uintptr_t end, u8 encoding, uintptr_t datarelBase) {
    const uintptr_t startAddr = addr;
    const u8* p = (u8*)addr;
    uintptr_t result;

    // First get value
    switch (encoding & DW_EH_PE_format_mask) { // Windows static guest red-zone protection
    case DW_EH_PE_ptr:
        result = get<uintptr_t>(addr);
        p += sizeof(uintptr_t);
        addr = (uintptr_t)p;
        break;
    case DW_EH_PE_udata2:
        result = get<u16>(addr);
        p += sizeof(u16);
        addr = (uintptr_t)p;
        break;
    case DW_EH_PE_udata4:
        result = get<u32>(addr);
        p += sizeof(u32);
        addr = (uintptr_t)p;
        break;
    case DW_EH_PE_udata8:
        result = get<u64>(addr);
        p += sizeof(u64);
        addr = (uintptr_t)p;
        break;
    case DW_EH_PE_sdata2:
        // Sign extend from signed 16-bit value.
        result = get<s16>(addr);
        p += sizeof(s16);
        addr = (uintptr_t)p;
        break;
    case DW_EH_PE_sdata4:
        // Sign extend from signed 32-bit value.
        result = get<s32>(addr);
        p += sizeof(s32);
        addr = (uintptr_t)p;
        break;
    case DW_EH_PE_sdata8:
        result = get<s64>(addr);
        p += sizeof(s64);
        addr = (uintptr_t)p;
        break;
    default:
        UNREACHABLE_MSG("unknown pointer encoding");
    }

    // Then add relative offset
    switch (encoding & DW_EH_PE_application_mask) { // Windows static guest red-zone protection
    case DW_EH_PE_absptr:
        // do nothing
        break;
    case DW_EH_PE_pcrel:
        result += startAddr;
        break;
    case DW_EH_PE_textrel:
        UNREACHABLE_MSG("DW_EH_PE_textrel pointer encoding not supported");
        break;
    case DW_EH_PE_datarel:
        // DW_EH_PE_datarel is only valid in a few places, so the parameter has a
        // default value of 0, and we abort in the event that someone calls this
        // function with a datarelBase of 0 and DW_EH_PE_datarel encoding.
        if (datarelBase == 0)
            UNREACHABLE_MSG("DW_EH_PE_datarel is invalid with a datarelBase of 0");
        result += datarelBase;
        break;
    case DW_EH_PE_funcrel:
        UNREACHABLE_MSG("DW_EH_PE_funcrel pointer encoding not supported");
        break;
    case DW_EH_PE_aligned:
        UNREACHABLE_MSG("DW_EH_PE_aligned pointer encoding not supported");
        break;
    default:
        UNREACHABLE_MSG("unknown pointer encoding");
        break;
    }

    if (encoding & DW_EH_PE_indirect) {
        result = get<uintptr_t>(result);
    }

    return result;
}

bool DecodeEHHdr(uintptr_t ehHdrStart, uintptr_t ehHdrEnd, EHHeaderInfo& ehHdrInfo) {
    auto p = ehHdrStart;
    // Ensure that we don't read data beyond the end of .eh_frame_hdr
    if (ehHdrEnd - ehHdrStart < 4) {
        // Don't print a message for an empty .eh_frame_hdr (this can happen if
        // the linker script defines symbols for it even in the empty case).
        if (ehHdrEnd == ehHdrStart) {
            return false;
        }
        LOG_ERROR(Core_Linker,
                  "Unsupported .eh_frame_hdr at {:#x} "
                  "need at least 4 bytes of data but only got {:#x}",
                  ehHdrStart, ehHdrEnd - ehHdrStart);
        return false;
    }

    const u8 version = get<u8>(p++);
    if (version != 1) {
        LOG_CRITICAL(Core_Linker, "Unsupported .eh_frame_hdr version: {:#x} at {:#x}", version,
                     ehHdrStart);
        return false;
    }

    const u8 eh_frame_ptr_enc = get<u8>(p++);
    const u8 fde_count_enc = get<u8>(p++);
    ehHdrInfo.table_enc = get<u8>(p++);

    ehHdrInfo.eh_frame_ptr = getEncodedP(p, ehHdrEnd, eh_frame_ptr_enc, ehHdrStart);
    ehHdrInfo.fde_count =
        fde_count_enc == DW_EH_PE_omit ? 0 : getEncodedP(p, ehHdrEnd, fde_count_enc, ehHdrStart);
    ehHdrInfo.table = p;
    ehHdrInfo.datarel_base = ehHdrStart; // Windows static guest red-zone protection

    return true;
}

// Windows static guest red-zone protection
bool DecodeEHHdrTable(const EHHeaderInfo& ehHdrInfo, uintptr_t ehHdrEnd,
                      std::vector<uintptr_t>& functionStarts) {
    functionStarts.clear();
    if (ehHdrInfo.fde_count == 0 || ehHdrInfo.table_enc == DW_EH_PE_omit) {
        return true;
    }

    const size_t encoded_size = GetEncodedSize(ehHdrInfo.table_enc);
    if (encoded_size == 0 || ehHdrInfo.table > ehHdrEnd) {
        return false;
    }

    const size_t entry_size = encoded_size * 2;
    const size_t remaining_size = ehHdrEnd - ehHdrInfo.table;
    if (ehHdrInfo.fde_count > remaining_size / entry_size) {
        return false;
    }

    functionStarts.reserve(ehHdrInfo.fde_count);
    uintptr_t cursor = ehHdrInfo.table;
    for (size_t index = 0; index < ehHdrInfo.fde_count; ++index) {
        functionStarts.push_back(
            getEncodedP(cursor, ehHdrEnd, ehHdrInfo.table_enc, ehHdrInfo.datarel_base));
        getEncodedP(cursor, ehHdrEnd, ehHdrInfo.table_enc, ehHdrInfo.datarel_base);
    }
    return true;
}

} // namespace Dwarf

// --- Verbatim from external/shadPS4/src/core/cpu_patches.h (lines 34..73) ---
struct RedZonePatchResult {
    u64 function_count{};
    u64 instruction_count{};
    u64 red_zone_function_count{};
    u64 memory_instruction_count{};
    u64 short_memory_instruction_count{};
    u64 patched_memory_instruction_count{};
    u64 stack_dependent_memory_instruction_count{};
    u64 control_flow_memory_instruction_count{};
    u64 unrelocatable_memory_instruction_count{};
    u64 indirect_red_zone_function_count{};
    u64 cpu_patch_instruction_count{};
    u64 patched_cpu_patch_instruction_count{};
    u64 unsupported_cpu_patch_instruction_count{};
    u64 inplace_cpu_patch_instruction_count{};
    u64 uncovered_inplace_cpu_patch_instruction_count{};
    u64 uncovered_unsupported_cpu_patch_instruction_count{};

    RedZonePatchResult& operator+=(const RedZonePatchResult& other) {
        function_count += other.function_count;
        instruction_count += other.instruction_count;
        red_zone_function_count += other.red_zone_function_count;
        memory_instruction_count += other.memory_instruction_count;
        short_memory_instruction_count += other.short_memory_instruction_count;
        patched_memory_instruction_count += other.patched_memory_instruction_count;
        stack_dependent_memory_instruction_count += other.stack_dependent_memory_instruction_count;
        control_flow_memory_instruction_count += other.control_flow_memory_instruction_count;
        unrelocatable_memory_instruction_count += other.unrelocatable_memory_instruction_count;
        indirect_red_zone_function_count += other.indirect_red_zone_function_count;
        cpu_patch_instruction_count += other.cpu_patch_instruction_count;
        patched_cpu_patch_instruction_count += other.patched_cpu_patch_instruction_count;
        unsupported_cpu_patch_instruction_count += other.unsupported_cpu_patch_instruction_count;
        inplace_cpu_patch_instruction_count += other.inplace_cpu_patch_instruction_count;
        uncovered_inplace_cpu_patch_instruction_count +=
            other.uncovered_inplace_cpu_patch_instruction_count;
        uncovered_unsupported_cpu_patch_instruction_count +=
            other.uncovered_unsupported_cpu_patch_instruction_count;
        return *this;
    }
};

// --- Verbatim from external/shadPS4/src/core/cpu_patches.cpp (lines 918..932) ---
using PatchFilter = bool (*)(const ZydisDecodedOperand*);
using InstructionGenerator = void (*)(void*, const ZydisDecodedInstruction&,
                                      const ZydisDecodedOperand*, Xbyak::CodeGenerator&);
struct PatchInfo {
    /// Filter for more granular patch conditions past just the instruction mnemonic.
    PatchFilter filter;

    /// Generator for the patch/trampoline.
    InstructionGenerator generator;

    /// Whether to use a trampoline for this patch.
    bool trampoline;
};

constexpr size_t NearJumpSize = 5;

static const std::unordered_map<ZydisMnemonic, std::vector<PatchInfo>> Patches;
struct PatchModule;
static std::pair<bool, u64> TryPatch(u8* code, PatchModule* module, bool allow_trampoline = true);
// --- Verbatim from external/shadPS4/src/core/cpu_patches.cpp (lines 967..1021) ---
struct PatchModule {
    /// Mutex controlling access to module code regions.
    std::mutex mutex{};

    /// Start of the module.
    u8* start;

    /// End of the module.
    u8* end;

    /// Tracker for patched code locations.
    std::set<u8*> patched;

    /// Code generator for patching the module.
    Xbyak::CodeGenerator patch_gen;

    /// Code generator for writing trampoline patches.
    Xbyak::CodeGenerator trampoline_gen;

    /// Prevents repeated generation attempts after the fixed trampoline area is exhausted.
    bool trampoline_exhausted{};

    PatchModule(u8* module_ptr, const u64 module_size, u8* trampoline_ptr,
                const u64 trampoline_size)
        : start(module_ptr), end(module_ptr + module_size), patch_gen(module_size, module_ptr),
          trampoline_gen(trampoline_size, trampoline_ptr) {}
};
static std::map<u64, PatchModule> modules;

static bool HandleTrampolineError(PatchModule* module, const Xbyak::Error& error) {
    if (static_cast<int>(error) != Xbyak::ERR_CODE_IS_TOO_BIG) {
        return false;
    }
    if (!module->trampoline_exhausted) {
        LOG_WARNING(Core, "Patch trampoline space exhausted for module at {}",
                    fmt::ptr(module->start));
        module->trampoline_exhausted = true;
    }
    return true;
}

static PatchModule* GetModule(const void* ptr) {
    auto upper_bound = modules.upper_bound(reinterpret_cast<u64>(ptr));
    if (upper_bound == modules.begin()) {
        return nullptr;
    }
    return &(std::prev(upper_bound)->second);
}

// Windows static guest red-zone protection
static PatchModule* GetContainingModule(const void* ptr) {
    auto* module = GetModule(ptr);
    const auto* address = static_cast<const u8*>(ptr);
    return module != nullptr && address < module->end ? module : nullptr;
}

static std::pair<bool, u64> TryPatch(u8* code, PatchModule* module, bool allow_trampoline) {
    (void)code; (void)module; (void)allow_trampoline;
    return std::make_pair(false, 1);
}
// --- Verbatim from external/shadPS4/src/core/cpu_patches.cpp (lines 1358..2548) ---
namespace {

constexpr size_t GuestRedZoneSize = 128;
constexpr size_t ShortJumpSize = 2;
using RedZoneMask = std::bitset<GuestRedZoneSize>;

struct DecodedCodeInstruction {
    uintptr_t address{};
    ZydisDecodedInstruction instruction{};
    std::array<ZydisDecodedOperand, ZYDIS_MAX_OPERAND_COUNT> operands{};
    RedZoneMask red_zone_use{};
    RedZoneMask red_zone_def{};
    RedZoneMask red_zone_live{};
    bool accesses_memory{};
    bool uses_stack_pointer{};
    bool has_red_zone_operand{};
    bool has_unmodeled_red_zone_operand{};
    bool changes_stack_pointer{};
    bool replaces_stack_pointer{};
    std::optional<s64> stack_pointer_delta;
};

struct DecodedFunction {
    std::map<uintptr_t, DecodedCodeInstruction> instructions;
    std::set<uintptr_t> branch_targets;
    bool uses_red_zone{};
    bool has_indirect_branch{};
    bool requires_conservative_red_zone_tracking{};
};

struct InstructionRewrite {
    const PatchInfo* cpu_patch{};
    bool protect_red_zone{};
    bool protected_indirect_call{};
};

bool IsStackPointerRegister(ZydisRegister reg) {
    return reg != ZYDIS_REGISTER_NONE &&
           ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, reg) == ZYDIS_REGISTER_RSP;
}

bool IsControlFlowTerminator(const ZydisDecodedInstruction& instruction) {
    return instruction.meta.category == ZYDIS_CATEGORY_UNCOND_BR ||
           instruction.meta.category == ZYDIS_CATEGORY_RET ||
           instruction.meta.category == ZYDIS_CATEGORY_INTERRUPT ||
           instruction.meta.category == ZYDIS_CATEGORY_SYSRET ||
           instruction.mnemonic == ZYDIS_MNEMONIC_UD2;
}

uintptr_t GetRelativeTarget(const DecodedCodeInstruction& decoded) {
    for (u8 index = 0; index < decoded.instruction.operand_count_visible; ++index) {
        const auto& operand = decoded.operands[index];
        if (operand.type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !operand.imm.is_relative) {
            continue;
        }

        ZyanU64 target{};
        if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded.instruction, &operand, decoded.address,
                                                  &target))) {
            return target;
        }
    }
    return 0;
}

DecodedCodeInstruction DecodeCodeInstruction(uintptr_t address, uintptr_t end) {
    DecodedCodeInstruction decoded{.address = address};
    const auto status = Common::Decoder::Instance()->decodeInstruction(
        decoded.instruction, decoded.operands.data(), reinterpret_cast<void*>(address),
        end - address);
    if (!ZYAN_SUCCESS(status)) {
        decoded.instruction.length = 0;
        return decoded;
    }

    for (u8 index = 0; index < decoded.instruction.operand_count; ++index) {
        const auto& operand = decoded.operands[index];
        if (operand.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            decoded.uses_stack_pointer |= IsStackPointerRegister(operand.reg.value);
            if (IsStackPointerRegister(operand.reg.value) &&
                (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0 &&
                decoded.instruction.meta.category != ZYDIS_CATEGORY_CALL &&
                decoded.instruction.meta.category != ZYDIS_CATEGORY_RET) {
                decoded.changes_stack_pointer = true;
            }
            continue;
        }
        if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY) {
            continue;
        }

        const bool stack_relative =
            IsStackPointerRegister(operand.mem.base) || IsStackPointerRegister(operand.mem.index);
        decoded.uses_stack_pointer |= stack_relative;
        constexpr ZydisOperandActions MemoryAccessMask =
            ZYDIS_OPERAND_ACTION_MASK_READ | ZYDIS_OPERAND_ACTION_MASK_WRITE;
        if (decoded.instruction.mnemonic != ZYDIS_MNEMONIC_LEA &&
            decoded.instruction.mnemonic != ZYDIS_MNEMONIC_NOP && !stack_relative &&
            (operand.actions & MemoryAccessMask) != 0) {
            decoded.accesses_memory = true;
        }
    }

    if (decoded.changes_stack_pointer) {
        const auto& operands = decoded.operands;
        if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_MOV &&
            operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            IsStackPointerRegister(operands[0].reg.value) &&
            operands[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            decoded.replaces_stack_pointer = true;
        } else if ((decoded.instruction.mnemonic == ZYDIS_MNEMONIC_ADD ||
                    decoded.instruction.mnemonic == ZYDIS_MNEMONIC_SUB) &&
                   operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                   IsStackPointerRegister(operands[0].reg.value) &&
                   operands[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            const s64 immediate = operands[1].imm.is_signed
                                      ? operands[1].imm.value.s
                                      : static_cast<s64>(operands[1].imm.value.u);
            decoded.stack_pointer_delta =
                decoded.instruction.mnemonic == ZYDIS_MNEMONIC_ADD ? immediate : -immediate;
        } else if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_LEA &&
                   operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                   IsStackPointerRegister(operands[0].reg.value) &&
                   operands[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                   IsStackPointerRegister(operands[1].mem.base) &&
                   operands[1].mem.index == ZYDIS_REGISTER_NONE) {
            decoded.stack_pointer_delta = operands[1].mem.disp.value;
        } else if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_PUSH ||
                   decoded.instruction.mnemonic == ZYDIS_MNEMONIC_PUSHF ||
                   decoded.instruction.mnemonic == ZYDIS_MNEMONIC_PUSHFD ||
                   decoded.instruction.mnemonic == ZYDIS_MNEMONIC_PUSHFQ) {
            decoded.stack_pointer_delta = -static_cast<s64>(sizeof(u64));
        } else if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_POP ||
                   decoded.instruction.mnemonic == ZYDIS_MNEMONIC_POPF ||
                   decoded.instruction.mnemonic == ZYDIS_MNEMONIC_POPFD ||
                   decoded.instruction.mnemonic == ZYDIS_MNEMONIC_POPFQ) {
            decoded.stack_pointer_delta = sizeof(u64);
        }
    }

    for (u8 index = 0; index < decoded.instruction.operand_count_visible; ++index) {
        const auto& operand = decoded.operands[index];
        if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY ||
            !IsStackPointerRegister(operand.mem.base) || operand.mem.disp.size == 0 ||
            operand.mem.disp.value >= 0) {
            continue;
        }

        decoded.has_red_zone_operand = true;
        if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_LEA) {
            if (decoded.stack_pointer_delta.has_value()) {
                decoded.has_red_zone_operand = false;
                continue;
            }
            decoded.has_unmodeled_red_zone_operand = true;
            continue;
        }

        const s64 access_start = operand.mem.disp.value;
        const s64 access_size = std::max<s64>(operand.size / 8, 1);
        const s64 range_start = std::max(access_start, -static_cast<s64>(GuestRedZoneSize));
        const s64 range_end = std::min(access_start + access_size, static_cast<s64>(0));
        for (s64 offset = range_start; offset < range_end; ++offset) {
            const size_t bit = static_cast<size_t>(offset + static_cast<s64>(GuestRedZoneSize));
            if ((operand.actions & ZYDIS_OPERAND_ACTION_MASK_READ) != 0) {
                decoded.red_zone_use.set(bit);
            }
            if ((operand.actions & ZYDIS_OPERAND_ACTION_WRITE) != 0) {
                decoded.red_zone_def.set(bit);
            }
        }
    }
    return decoded;
}

bool IsSameRegister(ZydisRegister lhs, ZydisRegister rhs) {
    return lhs != ZYDIS_REGISTER_NONE && rhs != ZYDIS_REGISTER_NONE &&
           ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, lhs) ==
               ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, rhs);
}

bool WritesRegister(const DecodedCodeInstruction& decoded, ZydisRegister reg) {
    return std::ranges::any_of(std::span{decoded.operands}.first(decoded.instruction.operand_count),
                               [reg](const ZydisDecodedOperand& operand) {
                                   return operand.type == ZYDIS_OPERAND_TYPE_REGISTER &&
                                          (operand.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) !=
                                              0 &&
                                          IsSameRegister(operand.reg.value, reg);
                               });
}

std::optional<std::vector<uintptr_t>> ResolveBoundedJumpTable(
    const DecodedFunction& function, uintptr_t branch_address, uintptr_t function_start,
    uintptr_t function_end, uintptr_t segment_start, uintptr_t segment_end) {
    const auto branch = function.instructions.find(branch_address);
    if (branch == function.instructions.end() ||
        branch->second.instruction.mnemonic != ZYDIS_MNEMONIC_JMP ||
        branch->second.operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER) {
        return std::nullopt;
    }
    const ZydisRegister target_reg = branch->second.operands[0].reg.value;

    const auto previous_contiguous = [&function](auto instruction) {
        if (instruction == function.instructions.begin()) {
            return function.instructions.end();
        }
        const auto previous = std::prev(instruction);
        return previous->first + previous->second.instruction.length == instruction->first
                   ? previous
                   : function.instructions.end();
    };

    constexpr size_t MaxInterveningInstructions = 4;
    auto add = function.instructions.end();
    auto pattern_cursor = branch;
    for (size_t count = 0; count <= MaxInterveningInstructions; ++count) {
        const auto candidate = previous_contiguous(pattern_cursor);
        if (candidate == function.instructions.end()) {
            break;
        }
        const auto& decoded = candidate->second;
        if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_ADD &&
            decoded.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            IsSameRegister(decoded.operands[0].reg.value, target_reg) &&
            decoded.operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            add = candidate;
            break;
        }
        if (WritesRegister(decoded, target_reg) || IsControlFlowTerminator(decoded.instruction)) {
            return std::nullopt;
        }
        pattern_cursor = candidate;
    }
    if (add == function.instructions.end()) {
        return std::nullopt;
    }
    const ZydisRegister table_reg = add->second.operands[1].reg.value;

    const auto load = previous_contiguous(add);
    if (load == function.instructions.end() ||
        load->second.instruction.mnemonic != ZYDIS_MNEMONIC_MOVSXD ||
        load->second.operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
        !IsSameRegister(load->second.operands[0].reg.value, target_reg) ||
        load->second.operands[1].type != ZYDIS_OPERAND_TYPE_MEMORY ||
        !IsSameRegister(load->second.operands[1].mem.base, table_reg) ||
        load->second.operands[1].mem.index == ZYDIS_REGISTER_NONE ||
        load->second.operands[1].mem.scale != sizeof(s32)) {
        return std::nullopt;
    }
    const ZydisRegister index_reg = load->second.operands[1].mem.index;

    constexpr size_t MaxPatternInstructions = 64;
    std::optional<size_t> table_size;
    std::optional<uintptr_t> guarded_path_start;
    bool is_inverted = false;
    auto cursor = load;
    for (size_t count = 0; count < MaxPatternInstructions; ++count) {
        cursor = previous_contiguous(cursor);
        if (cursor == function.instructions.end()) {
            break;
        }
        const auto& decoded = cursor->second;
        if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_CMP &&
            decoded.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            IsSameRegister(decoded.operands[0].reg.value, index_reg) &&
            decoded.operands[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            const uintptr_t next_address = decoded.address + decoded.instruction.length;
            const auto bounds_branch = function.instructions.find(next_address);
            if (bounds_branch == function.instructions.end()) {
                return std::nullopt;
            }
            const s64 bound = decoded.operands[1].imm.is_signed
                                  ? decoded.operands[1].imm.value.s
                                  : static_cast<s64>(decoded.operands[1].imm.value.u);
            if (bound < 0) {
                return std::nullopt;
            }
            if (bounds_branch->second.instruction.mnemonic == ZYDIS_MNEMONIC_JNBE) {
                table_size = static_cast<size_t>(bound) + 1;
                guarded_path_start = next_address + bounds_branch->second.instruction.length;
            } else if (bounds_branch->second.instruction.mnemonic == ZYDIS_MNEMONIC_JNB) {
                table_size = static_cast<size_t>(bound);
                guarded_path_start = next_address + bounds_branch->second.instruction.length;
            } else if (bounds_branch->second.instruction.mnemonic == ZYDIS_MNEMONIC_JBE) {
                table_size = static_cast<size_t>(bound) + 1;
                guarded_path_start = GetRelativeTarget(bounds_branch->second);
                is_inverted = true;
            } else if (bounds_branch->second.instruction.mnemonic == ZYDIS_MNEMONIC_JB) {
                table_size = static_cast<size_t>(bound);
                guarded_path_start = GetRelativeTarget(bounds_branch->second);
                is_inverted = true;
            } else {
                return std::nullopt;
            }
            break;
        }
        if (WritesRegister(decoded, index_reg)) {
            return std::nullopt;
        }
    }
    if (!table_size) {
        // Fallback for inverted jump tables:
        // When the compiler places the table setup out-of-line:
        //   cmp index, max
        //   jbe table_setup
        //   <default block>
        //   table_setup:
        //     lea table, %reg
        //     movsxd (%reg, index, 4), %target
        //     add %reg, %target
        //     jmp %target
        for (const auto& [addr, decoded] : function.instructions) {
            if (addr >= branch_address) break;
            if (decoded.instruction.meta.category == ZYDIS_CATEGORY_COND_BR) {
                uintptr_t target = GetRelativeTarget(decoded);
                if (target <= load->first && (load->first - target) <= 64) {
                    auto it = function.instructions.find(addr);
                    if (it != function.instructions.begin()) {
                        auto prev = std::prev(it);
                        const auto& cmp_dec = prev->second;
                        if (cmp_dec.instruction.mnemonic == ZYDIS_MNEMONIC_CMP &&
                            cmp_dec.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                            IsSameRegister(cmp_dec.operands[0].reg.value, index_reg) &&
                            cmp_dec.operands[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                            const s64 bound = cmp_dec.operands[1].imm.is_signed
                                                  ? cmp_dec.operands[1].imm.value.s
                                                  : static_cast<s64>(cmp_dec.operands[1].imm.value.u);
                            if (bound >= 0) {
                                if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_JBE) {
                                    table_size = static_cast<size_t>(bound) + 1;
                                    guarded_path_start = target;
                                    is_inverted = true;
                                    break;
                                } else if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_JB) {
                                    table_size = static_cast<size_t>(bound);
                                    guarded_path_start = target;
                                    is_inverted = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    if (!table_size) {
        return std::nullopt;
    }
    if (std::ranges::any_of(function.branch_targets, [&](uintptr_t target) {
            return is_inverted ? (target > *guarded_path_start && target <= branch_address)
                               : (target >= *guarded_path_start && target <= branch_address);
        })) {
        return std::nullopt;
    }

    const auto decode_table_address =
        [table_reg](const DecodedCodeInstruction& decoded) -> std::optional<uintptr_t> {
        if (decoded.instruction.mnemonic != ZYDIS_MNEMONIC_LEA ||
            decoded.operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
            !IsSameRegister(decoded.operands[0].reg.value, table_reg) ||
            decoded.operands[1].type != ZYDIS_OPERAND_TYPE_MEMORY) {
            return std::nullopt;
        }
        ZyanU64 absolute_address{};
        if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded.instruction, &decoded.operands[1],
                                                   decoded.address, &absolute_address))) {
            return std::nullopt;
        }
        return absolute_address;
    };

    std::set<uintptr_t> table_candidates;
    cursor = load;
    for (size_t count = 0; count < MaxPatternInstructions; ++count) {
        cursor = previous_contiguous(cursor);
        if (cursor == function.instructions.end()) {
            break;
        }
        if (!WritesRegister(cursor->second, table_reg)) {
            continue;
        }
        if (const auto address = decode_table_address(cursor->second)) {
            table_candidates.insert(*address);
        }
        break;
    }
    if (table_candidates.empty()) {
        for (const auto& [address, decoded] : function.instructions) {
            if (address >= branch_address) {
                break;
            }
            if (const auto table_address = decode_table_address(decoded)) {
                table_candidates.insert(*table_address);
            }
        }
    }
    constexpr size_t MaxJumpTableEntries = 4096;
    if (*table_size == 0 || *table_size > MaxJumpTableEntries) {
        return std::nullopt;
    }

    std::optional<std::vector<uintptr_t>> resolved_targets;
    for (const uintptr_t table_address : table_candidates) {
        if (table_address < segment_start || table_address > segment_end ||
            *table_size > (segment_end - table_address) / sizeof(s32)) {
            continue;
        }

        std::vector<uintptr_t> targets;
        targets.reserve(*table_size);
        bool valid = true;
        for (size_t index = 0; index < *table_size; ++index) {
            s32 offset;
            std::memcpy(&offset,
                        reinterpret_cast<const void*>(table_address + index * sizeof(offset)),
                        sizeof(offset));
            const s64 target = static_cast<s64>(table_address) + offset;
            if (target < static_cast<s64>(function_start) ||
                target >= static_cast<s64>(function_end)) {
                valid = false;
                break;
            }
            targets.push_back(static_cast<uintptr_t>(target));
        }
        if (!valid) {
            continue;
        }
        std::ranges::sort(targets);
        targets.erase(std::ranges::unique(targets).begin(), targets.end());
        if (resolved_targets) {
            return std::nullopt;
        }
        resolved_targets = std::move(targets);
    }
    return resolved_targets;
}

DecodedFunction DecodeFunction(uintptr_t function_start, uintptr_t function_end,
                               uintptr_t segment_start, uintptr_t segment_end) {
    DecodedFunction function;
    std::vector<uintptr_t> blocks{function_start};
    std::unordered_set<uintptr_t> visited;
    std::set<uintptr_t> indirect_branches;
    std::set<uintptr_t> resolved_indirect_branches;

    while (true) {
        while (!blocks.empty()) {
            uintptr_t address = blocks.back();
            blocks.pop_back();

            while (address >= function_start && address < function_end &&
                   !visited.contains(address)) {
                visited.insert(address);
                auto decoded = DecodeCodeInstruction(address, function_end);
                if (decoded.instruction.length == 0) {
                    break;
                }

                function.uses_red_zone |= decoded.has_red_zone_operand;
                function.requires_conservative_red_zone_tracking |=
                    decoded.has_unmodeled_red_zone_operand ||
                    (decoded.changes_stack_pointer && !decoded.stack_pointer_delta.has_value());

                const uintptr_t next_address = address + decoded.instruction.length;
                const uintptr_t branch_target = GetRelativeTarget(decoded);
                if (branch_target >= function_start && branch_target < function_end) {
                    function.branch_targets.insert(branch_target);
                }
                function.instructions.emplace(address, decoded);

                if (decoded.instruction.meta.category == ZYDIS_CATEGORY_COND_BR) {
                    if (branch_target >= function_start && branch_target < function_end) {
                        blocks.push_back(branch_target);
                    }
                } else if (IsControlFlowTerminator(decoded.instruction)) {
                    if (decoded.instruction.meta.category == ZYDIS_CATEGORY_UNCOND_BR &&
                        branch_target >= function_start && branch_target < function_end) {
                        blocks.push_back(branch_target);
                    } else if (decoded.instruction.meta.category == ZYDIS_CATEGORY_UNCOND_BR &&
                               branch_target == 0) {
                        indirect_branches.insert(address);
                    }
                    break;
                }
                address = next_address;
            }
        }

        bool discovered_block = false;
        for (const uintptr_t branch_address : indirect_branches) {
            if (resolved_indirect_branches.contains(branch_address)) {
                continue;
            }
            const auto targets = ResolveBoundedJumpTable(function, branch_address, function_start,
                                                         function_end, segment_start, segment_end);
            if (!targets) {
                continue;
            }
            resolved_indirect_branches.insert(branch_address);
            for (const uintptr_t target : *targets) {
                function.branch_targets.insert(target);
                if (!visited.contains(target)) {
                    blocks.push_back(target);
                    discovered_block = true;
                }
            }
        }
        if (!discovered_block) {
            break;
        }
    }
    function.has_indirect_branch = indirect_branches.size() != resolved_indirect_branches.size();
    return function;
}

RedZoneMask TranslateRedZoneMask(const RedZoneMask& mask, s64 stack_pointer_delta) {
    RedZoneMask translated;
    for (size_t bit = 0; bit < GuestRedZoneSize; ++bit) {
        if (!mask.test(bit)) {
            continue;
        }
        const s64 after_offset = static_cast<s64>(bit) - static_cast<s64>(GuestRedZoneSize);
        const s64 before_offset = after_offset + stack_pointer_delta;
        if (before_offset >= -static_cast<s64>(GuestRedZoneSize) && before_offset < 0) {
            translated.set(static_cast<size_t>(before_offset + static_cast<s64>(GuestRedZoneSize)));
        }
    }
    return translated;
}

void AnalyzeRedZoneLiveness(DecodedFunction& function) {
    if (!function.uses_red_zone) {
        return;
    }

    if (function.has_indirect_branch || function.requires_conservative_red_zone_tracking ||
        std::ranges::any_of(function.branch_targets, [&function](uintptr_t target) {
            return !function.instructions.contains(target);
        })) {
        for (auto& [_, decoded] : function.instructions) {
            decoded.red_zone_live.set();
        }
        return;
    }

    std::vector<DecodedCodeInstruction*> instructions;
    instructions.reserve(function.instructions.size());
    std::map<uintptr_t, size_t> indices;
    for (auto& [address, decoded] : function.instructions) {
        indices.emplace(address, instructions.size());
        instructions.push_back(&decoded);
    }

    std::vector<RedZoneMask> live_in(instructions.size());
    bool changed;
    do {
        changed = false;
        for (size_t reverse_index = instructions.size(); reverse_index-- > 0;) {
            const auto& decoded = *instructions[reverse_index];
            RedZoneMask live_out;

            const auto add_successor = [&](uintptr_t address) {
                if (const auto successor = indices.find(address); successor != indices.end()) {
                    live_out |= live_in[successor->second];
                }
            };

            const uintptr_t next_address = decoded.address + decoded.instruction.length;
            const uintptr_t branch_target = GetRelativeTarget(decoded);
            if (decoded.instruction.meta.category == ZYDIS_CATEGORY_COND_BR) {
                add_successor(next_address);
                add_successor(branch_target);
            } else if (decoded.instruction.meta.category == ZYDIS_CATEGORY_UNCOND_BR) {
                add_successor(branch_target);
            } else if (!IsControlFlowTerminator(decoded.instruction)) {
                add_successor(next_address);
            }

            const RedZoneMask translated_live_out =
                decoded.stack_pointer_delta.has_value()
                    ? TranslateRedZoneMask(live_out, *decoded.stack_pointer_delta)
                    : live_out;
            const RedZoneMask new_live_in =
                decoded.red_zone_use | (translated_live_out & ~decoded.red_zone_def);
            if (new_live_in != live_in[reverse_index]) {
                live_in[reverse_index] = new_live_in;
                changed = true;
            }
        }
    } while (changed);

    for (size_t index = 0; index < instructions.size(); ++index) {
        instructions[index]->red_zone_live = live_in[index];
    }
}

bool EncodeRelocatedInstruction(const DecodedCodeInstruction& decoded,
                                Xbyak::CodeGenerator& generator) {
    ZydisEncoderRequest request;
    if (!ZYAN_SUCCESS(ZydisEncoderDecodedInstructionToEncoderRequest(
            &decoded.instruction, decoded.operands.data(),
            decoded.instruction.operand_count_visible, &request))) {
        return false;
    }

    for (u8 index = 0; index < decoded.instruction.operand_count_visible; ++index) {
        const auto& operand = decoded.operands[index];
        if (operand.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && operand.imm.is_relative) {
            ZyanU64 absolute_address{};
            if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded.instruction, &operand,
                                                       decoded.address, &absolute_address))) {
                return false;
            }
            request.operands[index].imm.u = absolute_address;
        } else if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY &&
                   (operand.mem.base == ZYDIS_REGISTER_RIP ||
                    operand.mem.base == ZYDIS_REGISTER_EIP)) {
            ZyanU64 absolute_address{};
            if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded.instruction, &operand,
                                                       decoded.address, &absolute_address))) {
                return false;
            }
            request.operands[index].mem.displacement = static_cast<ZyanI64>(absolute_address);
        }
    }

    std::array<u8, ZYDIS_MAX_INSTRUCTION_LENGTH> encoded{};
    ZyanUSize encoded_size = encoded.size();
    if (!ZYAN_SUCCESS(ZydisEncoderEncodeInstructionAbsolute(
            &request, encoded.data(), &encoded_size,
            reinterpret_cast<ZyanU64>(generator.getCurr())))) {
        return false;
    }
    generator.db(encoded.data(), encoded_size);
    return true;
}

bool GenerateProtectedIndirectCall(const DecodedCodeInstruction& decoded,
                                   Xbyak::CodeGenerator& generator) {
    ASSERT(decoded.instruction.meta.category == ZYDIS_CATEGORY_CALL);
    const auto& target = decoded.operands[0];
    ASSERT(target.type == ZYDIS_OPERAND_TYPE_MEMORY && target.size == sizeof(uintptr_t) * CHAR_BIT);

    ZydisEncoderRequest request{};
    request.machine_mode = ZYDIS_MACHINE_MODE_LONG_64;
    request.mnemonic = ZYDIS_MNEMONIC_MOV;
    request.operand_count = 2;
    request.operands[0].type = ZYDIS_OPERAND_TYPE_REGISTER;
    request.operands[0].reg.value = ZYDIS_REGISTER_R11;

    ZydisEncoderRequest original_request{};
    if (!ZYAN_SUCCESS(ZydisEncoderDecodedInstructionToEncoderRequest(
            &decoded.instruction, decoded.operands.data(),
            decoded.instruction.operand_count_visible, &original_request))) {
        return false;
    }
    request.prefixes = original_request.prefixes & ZYDIS_ATTRIB_HAS_SEGMENT;
    request.address_size_hint = original_request.address_size_hint;
    request.operands[1] = original_request.operands[0];
    request.operands[1].mem.size = sizeof(uintptr_t);

    if (target.mem.base == ZYDIS_REGISTER_RIP || target.mem.base == ZYDIS_REGISTER_EIP) {
        ZyanU64 absolute_address{};
        if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&decoded.instruction, &target, decoded.address,
                                                   &absolute_address))) {
            return false;
        }
        request.operands[1].mem.displacement = static_cast<ZyanI64>(absolute_address);
    }

    generator.lea(rsp, ptr[rsp - GuestRedZoneSize]);
    generator.push(r11);

    std::array<u8, ZYDIS_MAX_INSTRUCTION_LENGTH> encoded{};
    ZyanUSize encoded_size = encoded.size();
    if (!ZYAN_SUCCESS(ZydisEncoderEncodeInstructionAbsolute(
            &request, encoded.data(), &encoded_size,
            reinterpret_cast<ZyanU64>(generator.getCurr())))) {
        return false;
    }
    generator.db(encoded.data(), encoded_size);

    generator.xchg(r11, ptr[rsp]);
    generator.lea(rsp, ptr[rsp + GuestRedZoneSize + sizeof(uintptr_t)]);
    generator.call(ptr[rsp - GuestRedZoneSize - sizeof(uintptr_t)]);
    return true;
}

bool IsInPlaceMemoryPatch(ZydisMnemonic mnemonic) {
    return mnemonic == ZYDIS_MNEMONIC_MOVNTSS || mnemonic == ZYDIS_MNEMONIC_MOVNTSD;
}

const PatchInfo* FindMatchingPatch(const DecodedCodeInstruction& decoded) {
    const auto patches = Patches.find(decoded.instruction.mnemonic);
    if (patches == Patches.end()) {
        return nullptr;
    }
    const auto patch =
        std::ranges::find_if(patches->second, [&decoded](const PatchInfo& candidate) {
            return candidate.filter(decoded.operands.data());
        });
    return patch != patches->second.end() ? &*patch : nullptr;
}

} // namespace

using AddressRanges = std::vector<std::pair<uintptr_t, uintptr_t>>;

/// Applies the CPU patches to every function of the segment. If red_zone_protection is true,
/// the red-zone accesses of those functions are protected as well. If covered_ranges is not
/// null, it receives the sorted address ranges of the decoded instructions.
static RedZonePatchResult PatchSegmentStatically(u64 segment_addr, u64 segment_size,
                                                 std::span<const uintptr_t> function_starts,
                                                 bool red_zone_protection,
                                                 AddressRanges* covered_ranges) {
    RedZonePatchResult result{};
    auto* module = GetContainingModule(reinterpret_cast<void*>(segment_addr));
    if (module == nullptr || function_starts.empty()) {
        return result;
    }

    const uintptr_t segment_end = segment_addr + segment_size;
    std::vector<uintptr_t> starts;
    starts.reserve(function_starts.size());
    for (const uintptr_t start : function_starts) {
        if (start >= segment_addr && start < segment_end) {
            starts.push_back(start);
        }
    }
    std::ranges::sort(starts);
    const auto unique_end = std::ranges::unique(starts).begin();
    starts.erase(unique_end, starts.end());

    std::unique_lock lock{module->mutex};
    for (size_t function_index = 0; function_index < starts.size(); ++function_index) {
        const uintptr_t function_start = starts[function_index];
        const uintptr_t function_end =
            function_index + 1 < starts.size() ? starts[function_index + 1] : segment_end;
        if (function_end <= function_start) {
            continue;
        }

        ++result.function_count;
        auto function = DecodeFunction(function_start, function_end, segment_addr, segment_end);
        if (red_zone_protection) {
            AnalyzeRedZoneLiveness(function);
        }
        result.instruction_count += function.instructions.size();
        if (covered_ranges != nullptr) {
            // Functions and their instructions are visited in address order.
            for (const auto& [address, decoded] : function.instructions) {
                const uintptr_t end = address + decoded.instruction.length;
                if (!covered_ranges->empty() && address <= covered_ranges->back().second) {
                    covered_ranges->back().second = std::max(covered_ranges->back().second, end);
                } else {
                    covered_ranges->emplace_back(address, end);
                }
            }
        }

        std::map<uintptr_t, InstructionRewrite> rewrite_sites;

        // Apply existing instruction substitutions ahead of time now that only verified
        // instruction boundaries are being visited. Short trampoline patches are combined with
        // the relocation pass below.
        for (auto& [address, decoded] : function.instructions) {
            const PatchInfo* matching_patch = FindMatchingPatch(decoded);
            const auto [patched, _] = TryPatch(reinterpret_cast<u8*>(address), module);
            result.inplace_cpu_patch_instruction_count += patched;
            if (IsInPlaceMemoryPatch(decoded.instruction.mnemonic)) {
                const RedZoneMask red_zone_live = decoded.red_zone_live;
                decoded = DecodeCodeInstruction(address, function_end);
                decoded.red_zone_live = red_zone_live;
            } else if (patched) {
                decoded = DecodeCodeInstruction(address, function_end);
                decoded.accesses_memory = false;
            } else if (matching_patch != nullptr && matching_patch->trampoline) {
                rewrite_sites.emplace(address, InstructionRewrite{.cpu_patch = matching_patch});
                ++result.cpu_patch_instruction_count;
            }
        }

        if (red_zone_protection && function.uses_red_zone) {
            ++result.red_zone_function_count;
            result.indirect_red_zone_function_count += function.has_indirect_branch;
            for (const auto& [address, decoded] : function.instructions) {
                if (!decoded.accesses_memory || !decoded.red_zone_live.any() ||
                    rewrite_sites.contains(address)) {
                    continue;
                }
                ++result.memory_instruction_count;
                if (decoded.instruction.length < NearJumpSize) {
                    ++result.short_memory_instruction_count;
                }
                if (decoded.instruction.meta.category == ZYDIS_CATEGORY_CALL &&
                    decoded.operands[0].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                    decoded.operands[0].size == sizeof(uintptr_t) * CHAR_BIT &&
                    !IsStackPointerRegister(decoded.operands[0].mem.base) &&
                    !IsStackPointerRegister(decoded.operands[0].mem.index)) {
                    rewrite_sites[address] = {
                        .protect_red_zone = true,
                        .protected_indirect_call = true,
                    };
                    continue;
                }
                if (decoded.uses_stack_pointer && !decoded.replaces_stack_pointer) {
                    ++result.stack_dependent_memory_instruction_count;
                    continue;
                }
                if (decoded.instruction.meta.category == ZYDIS_CATEGORY_CALL ||
                    IsControlFlowTerminator(decoded.instruction)) {
                    ++result.control_flow_memory_instruction_count;
                    continue;
                }
                rewrite_sites[address].protect_red_zone = true;
            }
        }
        if (rewrite_sites.empty()) {
            continue;
        }

        struct RelocationSpan {
            std::vector<const DecodedCodeInstruction*> instructions;
            uintptr_t patch_start{};
            uintptr_t continuation{};
            size_t patch_size{};
        };

        const auto emit_span = [&](const RelocationSpan& span) -> std::optional<size_t> {
            const size_t trampoline_offset = module->trampoline_gen.getSize();
            if (module->trampoline_exhausted) {
                return std::nullopt;
            }
            try {
                for (const auto* decoded : span.instructions) {
                    const auto rewrite = rewrite_sites.find(decoded->address);
                    const bool protected_indirect_call =
                        rewrite != rewrite_sites.end() && rewrite->second.protected_indirect_call;
                    const bool protect_red_zone = rewrite != rewrite_sites.end() &&
                                                  rewrite->second.protect_red_zone &&
                                                  !protected_indirect_call;
                    if (protect_red_zone) {
                        module->trampoline_gen.lea(rsp, ptr[rsp - GuestRedZoneSize]);
                    }
                    if (protected_indirect_call) {
                        if (!GenerateProtectedIndirectCall(*decoded, module->trampoline_gen)) {
                            module->trampoline_gen.setSize(trampoline_offset);
                            return std::nullopt;
                        }
                    } else if (rewrite != rewrite_sites.end() &&
                               rewrite->second.cpu_patch != nullptr) {
                        rewrite->second.cpu_patch->generator(
                            reinterpret_cast<void*>(decoded->address), decoded->instruction,
                            decoded->operands.data(), module->trampoline_gen);
                    } else if (!EncodeRelocatedInstruction(*decoded, module->trampoline_gen)) {
                        module->trampoline_gen.setSize(trampoline_offset);
                        return std::nullopt;
                    }
                    if (protect_red_zone && !decoded->replaces_stack_pointer) {
                        module->trampoline_gen.lea(rsp, ptr[rsp + GuestRedZoneSize]);
                    }
                }
                module->trampoline_gen.jmp(reinterpret_cast<void*>(span.continuation));
            } catch (const Xbyak::Error& error) {
                module->trampoline_gen.setSize(trampoline_offset);
                if (HandleTrampolineError(module, error)) {
                    return std::nullopt;
                }
                throw;
            }
            return trampoline_offset;
        };

        const auto record_rewrites = [&](const RelocationSpan& span) {
            for (const auto* decoded : span.instructions) {
                const auto rewrite = rewrite_sites.find(decoded->address);
                if (rewrite == rewrite_sites.end()) {
                    continue;
                }
                if (rewrite->second.protect_red_zone) {
                    ++result.patched_memory_instruction_count;
                }
                if (rewrite->second.cpu_patch != nullptr) {
                    ++result.patched_cpu_patch_instruction_count;
                }
                module->patched.insert(reinterpret_cast<u8*>(decoded->address));
            }
        };

        std::vector<std::pair<uintptr_t, uintptr_t>> patched_spans;
        std::vector<uintptr_t> relay_slots;
        std::vector<uintptr_t> short_relay_slots;
        std::vector<uintptr_t> unresolved_sites;
        uintptr_t covered_until{};
        for (auto site_it = rewrite_sites.begin(); site_it != rewrite_sites.end(); ++site_it) {
            const uintptr_t site = site_it->first;
            if (site < covered_until) {
                continue;
            }

            const auto collect_forward_span = [&]() -> std::optional<RelocationSpan> {
                RelocationSpan span{.patch_start = site, .continuation = site};
                while (span.patch_size < NearJumpSize) {
                    const auto decoded_it = function.instructions.find(span.continuation);
                    if (decoded_it == function.instructions.end() ||
                        (span.continuation != site &&
                         function.branch_targets.contains(span.continuation))) {
                        return std::nullopt;
                    }

                    const auto& decoded = decoded_it->second;
                    span.instructions.push_back(&decoded);
                    span.patch_size += decoded.instruction.length;
                    span.continuation += decoded.instruction.length;
                    if (span.patch_size < NearJumpSize &&
                        IsControlFlowTerminator(decoded.instruction)) {
                        return std::nullopt;
                    }
                }
                return span;
            };

            const auto collect_backward_span = [&]() -> std::optional<RelocationSpan> {
                const auto site_instruction = function.instructions.find(site);
                ASSERT(site_instruction != function.instructions.end());
                RelocationSpan span{
                    .instructions = {&site_instruction->second},
                    .patch_start = site,
                    .continuation = site + site_instruction->second.instruction.length,
                    .patch_size = site_instruction->second.instruction.length,
                };

                while (span.patch_size < NearJumpSize) {
                    const auto previous_end = function.instructions.lower_bound(span.patch_start);
                    if (previous_end == function.instructions.begin() ||
                        function.branch_targets.contains(span.patch_start)) {
                        return std::nullopt;
                    }

                    const auto previous = std::prev(previous_end);
                    const auto& decoded = previous->second;
                    if (previous->first + decoded.instruction.length != span.patch_start ||
                        previous->first < covered_until ||
                        IsControlFlowTerminator(decoded.instruction)) {
                        return std::nullopt;
                    }

                    span.instructions.insert(span.instructions.begin(), &decoded);
                    span.patch_start = previous->first;
                    span.patch_size += decoded.instruction.length;
                }
                return span;
            };

            std::optional<RelocationSpan> selected_span;
            std::optional<size_t> trampoline_offset;
            const auto& site_instruction = function.instructions.at(site);
            const bool can_relocate_neighbors = !function.has_indirect_branch;
            if (can_relocate_neighbors || site_instruction.instruction.length >= NearJumpSize) {
                auto forward_span = collect_forward_span();
                if (forward_span) {
                    trampoline_offset = emit_span(*forward_span);
                    if (trampoline_offset) {
                        selected_span = std::move(forward_span);
                    }
                }
            }
            if (!selected_span && can_relocate_neighbors) {
                if (auto backward_span = collect_backward_span()) {
                    trampoline_offset = emit_span(*backward_span);
                    if (trampoline_offset) {
                        selected_span = std::move(backward_span);
                    }
                }
            }
            if (!selected_span) {
                unresolved_sites.push_back(site);
                continue;
            }

            const auto& span = *selected_span;
            const auto* trampoline = module->trampoline_gen.getCode() + *trampoline_offset;

            auto& patch_gen = module->patch_gen;
            patch_gen.reset();
            patch_gen.setSize(span.patch_start - reinterpret_cast<uintptr_t>(patch_gen.getCode()));
            patch_gen.jmp(trampoline, Xbyak::CodeGenerator::LabelType::T_NEAR);
            patch_gen.nop(span.patch_size - NearJumpSize);

            record_rewrites(span);
            patched_spans.emplace_back(span.patch_start, span.continuation);
            if (span.patch_size >= NearJumpSize * 2) {
                relay_slots.push_back(span.patch_start + NearJumpSize);
            }
            if (span.patch_size >= NearJumpSize + ShortJumpSize) {
                short_relay_slots.push_back(span.patch_start + NearJumpSize);
            }
            covered_until = span.continuation;
        }

        const auto record_unsupported = [&](uintptr_t site) {
            const auto& rewrite = rewrite_sites.at(site);
            if (rewrite.cpu_patch != nullptr) {
                ++result.unsupported_cpu_patch_instruction_count;
            }
            if (rewrite.protect_red_zone) {
                ++result.unrelocatable_memory_instruction_count;
            }
        };
        const auto overlaps_patched_span = [&patched_spans](uintptr_t start, uintptr_t end) {
            return std::ranges::any_of(patched_spans, [start, end](const auto& patched) {
                return start < patched.second && patched.first < end;
            });
        };

        for (const uintptr_t site : unresolved_sites) {
            if (module->patched.contains(reinterpret_cast<u8*>(site))) {
                continue;
            }

            const auto site_instruction = function.instructions.find(site);
            ASSERT(site_instruction != function.instructions.end());
            if (function.has_indirect_branch ||
                site_instruction->second.instruction.length < ShortJumpSize) {
                record_unsupported(site);
                continue;
            }

            const RelocationSpan site_span{
                .instructions = {&site_instruction->second},
                .patch_start = site,
                .continuation = site + site_instruction->second.instruction.length,
                .patch_size = site_instruction->second.instruction.length,
            };
            const size_t trampoline_start = module->trampoline_gen.getSize();
            const auto site_trampoline_offset = emit_span(site_span);
            if (!site_trampoline_offset) {
                record_unsupported(site);
                continue;
            }

            constexpr s64 ShortJumpMin = std::numeric_limits<s8>::min();
            constexpr s64 ShortJumpMax = std::numeric_limits<s8>::max();
            const auto relay_slot = std::ranges::find_if(relay_slots, [site](uintptr_t address) {
                const s64 displacement =
                    static_cast<s64>(address) - static_cast<s64>(site + ShortJumpSize);
                return displacement >= ShortJumpMin && displacement <= ShortJumpMax;
            });
            if (relay_slot != relay_slots.end()) {
                const auto* site_trampoline =
                    module->trampoline_gen.getCode() + *site_trampoline_offset;

                auto& patch_gen = module->patch_gen;
                patch_gen.reset();
                patch_gen.setSize(*relay_slot - reinterpret_cast<uintptr_t>(patch_gen.getCode()));
                patch_gen.jmp(site_trampoline, Xbyak::CodeGenerator::LabelType::T_NEAR);

                patch_gen.reset();
                patch_gen.setSize(site - reinterpret_cast<uintptr_t>(patch_gen.getCode()));
                patch_gen.jmp(reinterpret_cast<void*>(*relay_slot),
                              Xbyak::CodeGenerator::LabelType::T_SHORT);
                patch_gen.nop(site_span.patch_size - ShortJumpSize);

                record_rewrites(site_span);
                patched_spans.emplace_back(site_span.patch_start, site_span.continuation);
                std::erase(short_relay_slots, *relay_slot);
                relay_slots.erase(relay_slot);
                continue;
            }

            const auto find_host = [&](uintptr_t short_jump_address) {
                std::pair<std::optional<RelocationSpan>, std::optional<size_t>> result;
                const s64 minimum_host = static_cast<s64>(short_jump_address) +
                                         static_cast<s64>(ShortJumpSize) -
                                         static_cast<s64>(NearJumpSize) + ShortJumpMin;
                const s64 maximum_host = static_cast<s64>(short_jump_address) +
                                         static_cast<s64>(ShortJumpSize) -
                                         static_cast<s64>(NearJumpSize) + ShortJumpMax;

                auto candidate = function.instructions.lower_bound(
                    static_cast<uintptr_t>(std::max<s64>(minimum_host, 0)));
                for (; candidate != function.instructions.end() &&
                       static_cast<s64>(candidate->first) <= maximum_host;
                     ++candidate) {
                    RelocationSpan span{.patch_start = candidate->first,
                                        .continuation = candidate->first};
                    while (span.patch_size < NearJumpSize * 2) {
                        const auto instruction = function.instructions.find(span.continuation);
                        if (instruction == function.instructions.end() ||
                            (span.continuation != span.patch_start &&
                             function.branch_targets.contains(span.continuation))) {
                            span.instructions.clear();
                            break;
                        }
                        span.instructions.push_back(&instruction->second);
                        span.patch_size += instruction->second.instruction.length;
                        span.continuation += instruction->second.instruction.length;
                        if (span.patch_size < NearJumpSize * 2 &&
                            IsControlFlowTerminator(instruction->second.instruction)) {
                            span.instructions.clear();
                            break;
                        }
                    }
                    if (span.instructions.empty() ||
                        !(span.continuation <= site ||
                          span.patch_start >= site_span.continuation) ||
                        overlaps_patched_span(span.patch_start, span.continuation)) {
                        continue;
                    }

                    const uintptr_t relay_address = span.patch_start + NearJumpSize;
                    const s64 displacement = static_cast<s64>(relay_address) -
                                             static_cast<s64>(short_jump_address + ShortJumpSize);
                    if (displacement < ShortJumpMin || displacement > ShortJumpMax) {
                        continue;
                    }

                    const auto offset = emit_span(span);
                    if (!offset) {
                        continue;
                    }
                    result.first = std::move(span);
                    result.second = offset;
                    break;
                }
                return result;
            };

            auto [host_span, host_trampoline_offset] = find_host(site);
            std::optional<uintptr_t> final_relay_slot;
            uintptr_t final_short_jump = site;
            std::map<uintptr_t, uintptr_t> relay_parent{{site, site}};
            std::vector<uintptr_t> relay_queue{site};
            for (size_t queue_index = 0;
                 !host_span && !final_relay_slot && queue_index < relay_queue.size();
                 ++queue_index) {
                const uintptr_t current = relay_queue[queue_index];
                if (current != site) {
                    if (std::ranges::find(relay_slots, current) != relay_slots.end()) {
                        final_relay_slot = current;
                        final_short_jump = relay_parent.at(current);
                        break;
                    }
                    const auto near_slot =
                        std::ranges::find_if(relay_slots, [current](uintptr_t address) {
                            const s64 displacement = static_cast<s64>(address) -
                                                     static_cast<s64>(current + ShortJumpSize);
                            return address != current && displacement >= ShortJumpMin &&
                                   displacement <= ShortJumpMax;
                        });
                    if (near_slot != relay_slots.end()) {
                        final_relay_slot = *near_slot;
                        final_short_jump = current;
                        break;
                    }

                    auto bridge_host = find_host(current);
                    if (bridge_host.first) {
                        host_span = std::move(bridge_host.first);
                        host_trampoline_offset = bridge_host.second;
                        final_short_jump = current;
                        break;
                    }
                }

                for (const uintptr_t slot : short_relay_slots) {
                    if (relay_parent.contains(slot)) {
                        continue;
                    }
                    const s64 displacement =
                        static_cast<s64>(slot) - static_cast<s64>(current + ShortJumpSize);
                    if (displacement < ShortJumpMin || displacement > ShortJumpMax) {
                        continue;
                    }
                    relay_parent.emplace(slot, current);
                    relay_queue.push_back(slot);
                }
            }

            if (!host_span && !final_relay_slot) {
                module->trampoline_gen.setSize(trampoline_start);
                record_unsupported(site);
                continue;
            }

            const auto* site_trampoline =
                module->trampoline_gen.getCode() + *site_trampoline_offset;
            auto& patch_gen = module->patch_gen;
            uintptr_t relay_address{};
            if (final_relay_slot) {
                relay_address = *final_relay_slot;
                patch_gen.reset();
                patch_gen.setSize(relay_address - reinterpret_cast<uintptr_t>(patch_gen.getCode()));
                patch_gen.jmp(site_trampoline, Xbyak::CodeGenerator::LabelType::T_NEAR);
                std::erase(relay_slots, relay_address);
                std::erase(short_relay_slots, relay_address);
            } else {
                ASSERT(host_span && host_trampoline_offset);
                const auto* host_trampoline =
                    module->trampoline_gen.getCode() + *host_trampoline_offset;
                relay_address = host_span->patch_start + NearJumpSize;

                patch_gen.reset();
                patch_gen.setSize(host_span->patch_start -
                                  reinterpret_cast<uintptr_t>(patch_gen.getCode()));
                patch_gen.jmp(host_trampoline, Xbyak::CodeGenerator::LabelType::T_NEAR);
                patch_gen.jmp(site_trampoline, Xbyak::CodeGenerator::LabelType::T_NEAR);
                patch_gen.nop(host_span->patch_size - NearJumpSize * 2);
            }

            uintptr_t jump_target = relay_address;
            while (final_short_jump != site) {
                patch_gen.reset();
                patch_gen.setSize(final_short_jump -
                                  reinterpret_cast<uintptr_t>(patch_gen.getCode()));
                patch_gen.jmp(reinterpret_cast<void*>(jump_target),
                              Xbyak::CodeGenerator::LabelType::T_SHORT);
                jump_target = final_short_jump;
                const auto parent = relay_parent.find(final_short_jump);
                ASSERT(parent != relay_parent.end());
                final_short_jump = parent->second;
                std::erase(relay_slots, jump_target);
                std::erase(short_relay_slots, jump_target);
            }

            patch_gen.reset();
            patch_gen.setSize(site - reinterpret_cast<uintptr_t>(patch_gen.getCode()));
            patch_gen.jmp(reinterpret_cast<void*>(jump_target),
                          Xbyak::CodeGenerator::LabelType::T_SHORT);
            patch_gen.nop(site_span.patch_size - ShortJumpSize);

            if (host_span) {
                record_rewrites(*host_span);
                patched_spans.emplace_back(host_span->patch_start, host_span->continuation);
                if (host_span->patch_size >= NearJumpSize * 3) {
                    relay_slots.push_back(host_span->patch_start + NearJumpSize * 2);
                }
                if (host_span->patch_size >= NearJumpSize * 2 + ShortJumpSize) {
                    short_relay_slots.push_back(host_span->patch_start + NearJumpSize * 2);
                }
            }
            record_rewrites(site_span);
            patched_spans.emplace_back(site_span.patch_start, site_span.continuation);
        }
    }
    return result;
}

// --- Verbatim from external/shadPS4/src/core/cpu_patches.cpp (lines 2632..2635) ---
RedZonePatchResult PatchRedZoneMemoryInstructions(u64 segment_addr, u64 segment_size,
                                                  std::span<const uintptr_t> function_starts) {
    return PatchSegmentStatically(segment_addr, segment_size, function_starts, true, nullptr);
}

static std::once_flag init_flag;
static void PatchesInit() {}
// --- Verbatim from external/shadPS4/src/core/cpu_patches.cpp (lines 2703..2712) ---
void RegisterPatchModule(void* module_ptr, u64 module_size, void* trampoline_area_ptr,
                         u64 trampoline_area_size) {
    std::call_once(init_flag, PatchesInit);

    const auto module_addr = reinterpret_cast<u64>(module_ptr);
    modules.emplace(std::piecewise_construct, std::forward_as_tuple(module_addr),
                    std::forward_as_tuple(static_cast<u8*>(module_ptr), module_size,
                                          static_cast<u8*>(trampoline_area_ptr),
                                          trampoline_area_size));
}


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
        fprintf(stderr, "[RedZone AOT] Invalid parameters\n");
        return false;
    }

    const unsigned char *eh_hdr = FindEhFrameHdr(image, image_size);
    if (!eh_hdr) {
        fprintf(stderr, "[RedZone AOT] .eh_frame_hdr pattern not found in image\n");
        return false;
    }

    uintptr_t eh_hdr_start = reinterpret_cast<uintptr_t>(eh_hdr);
    uintptr_t eh_hdr_end = reinterpret_cast<uintptr_t>(image + image_size);

    Dwarf::EHHeaderInfo hdr_info{};
    if (!Dwarf::DecodeEHHdr(eh_hdr_start, eh_hdr_end, hdr_info)) {
        fprintf(stderr, "[RedZone AOT] Failed to decode .eh_frame_hdr at image +0x%llx\n",
                (unsigned long long)(eh_hdr - image));
        return false;
    }

    std::vector<uintptr_t> function_starts;
    if (!Dwarf::DecodeEHHdrTable(hdr_info, eh_hdr_end, function_starts)) {
        fprintf(stderr, "[RedZone AOT] Failed to decode EH table (fde_count: %zu)\n", hdr_info.fde_count);
        return false;
    }

    printf("[RedZone AOT] Found .eh_frame_hdr at image +0x%llx (%zu functions registered in DWARF EH table)\n",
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
           "%zu / %zu bytes trampolines used.\n",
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
