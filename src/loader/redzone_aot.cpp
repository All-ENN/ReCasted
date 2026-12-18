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
#include <thread>
#include <atomic>
#include <chrono>

#if defined(_WIN32) || defined(RC_REDZONE_HOST_TEST)
#ifdef _WIN32
#ifndef ZYDIS_STATIC_BUILD
#define ZYDIS_STATIC_BUILD
#endif
#ifndef ZYCORE_STATIC_BUILD
#define ZYCORE_STATIC_BUILD
#endif
#include <windows.h>
#endif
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
    const ZydisDecoder* raw() const {
        return &m_decoder;
    }
    ZyanStatus decodeInstruction(ZydisDecodedInstruction& inst, ZydisDecodedOperand* operands,
                                 const void* data, u64 size = 15) const {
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
    u64 frame_transformed_function_count{};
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
        frame_transformed_function_count += other.frame_transformed_function_count;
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
    static constexpr size_t npos = std::numeric_limits<size_t>::max();

    uintptr_t start{};
    uintptr_t end{};
    std::vector<DecodedCodeInstruction> instructions;
    std::vector<uintptr_t> branch_targets;
    std::vector<std::pair<uintptr_t, std::vector<uintptr_t>>> resolved_jump_tables;
    bool uses_red_zone{};
    bool has_indirect_branch{};
    bool requires_conservative_red_zone_tracking{};

    void SortInstructions() {
        std::sort(instructions.begin(), instructions.end(),
                  [](const DecodedCodeInstruction& a, const DecodedCodeInstruction& b) {
                      return a.address < b.address;
                  });
    }

    void SortAndUniqueBranchTargets() {
        std::sort(branch_targets.begin(), branch_targets.end());
        branch_targets.erase(std::unique(branch_targets.begin(), branch_targets.end()),
                             branch_targets.end());
    }

    size_t LowerBoundInstruction(uintptr_t addr) const {
        const auto it = std::lower_bound(
            instructions.begin(), instructions.end(), addr,
            [](const DecodedCodeInstruction& inst, uintptr_t value) {
                return inst.address < value;
            });
        if (it == instructions.end() || it->address != addr) {
            return npos;
        }
        return static_cast<size_t>(std::distance(instructions.begin(), it));
    }

    const DecodedCodeInstruction* FindInstruction(uintptr_t addr) const {
        const size_t idx = LowerBoundInstruction(addr);
        return idx != npos ? &instructions[idx] : nullptr;
    }

    DecodedCodeInstruction* FindInstructionMut(uintptr_t addr) {
        const size_t idx = LowerBoundInstruction(addr);
        return idx != npos ? &instructions[idx] : nullptr;
    }

    bool HasBranchTarget(uintptr_t addr) const {
        return std::binary_search(branch_targets.begin(), branch_targets.end(), addr);
    }

    const std::vector<uintptr_t>* FindJumpTableTargets(uintptr_t branch_addr) const {
        for (const auto& [addr, targets] : resolved_jump_tables) {
            if (addr == branch_addr) {
                return &targets;
            }
        }
        return nullptr;
    }
};

struct InstructionRewrite {
    const PatchInfo* cpu_patch{};
    bool protect_red_zone{};
    bool protected_indirect_call{};
    bool protected_indirect_jump{};
};

struct WorkerWorkspace {
    ZydisDecoder decoder{};
    ZydisDecoderContext ctx{};
    std::vector<u8> visited_buf;
    std::unordered_set<uintptr_t> visited_set;
    std::vector<uintptr_t> blocks;
    std::vector<uintptr_t> indirect_branches;
    std::vector<uintptr_t> resolved_indirect_branches;
    std::vector<RedZoneMask> live_in;

    WorkerWorkspace() {
        ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    }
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

bool DecodeCodeInstructionFromBytes(const ZydisDecoder* decoder, const void* bytes,
                                  size_t max_bytes, uintptr_t address,
                                  DecodedCodeInstruction& decoded) {
    decoded = DecodedCodeInstruction{.address = address};
    const auto status = ZydisDecoderDecodeFull(decoder, bytes, max_bytes, &decoded.instruction,
                                               decoded.operands.data());
    if (!ZYAN_SUCCESS(status)) {
        decoded.instruction.length = 0;
        return false;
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
    return true;
}

DecodedCodeInstruction DecodeCodeInstruction(uintptr_t address, uintptr_t end,
                                             const ZydisDecoder* decoder = Common::Decoder::Instance()->raw()) {
    DecodedCodeInstruction decoded{};
    DecodeCodeInstructionFromBytes(decoder, reinterpret_cast<const void*>(address), end - address,
                                 address, decoded);
    return decoded;
}

/// Fast CFG scan using ZydisDecoderDecodeInstruction (no operand expansion).
/// Returns true if the function must undergo full operand decoding (potential red-zone operand
/// or indirect branch that could jump to a red-zone block); false guarantees !uses_red_zone.
bool QuickScanFunction(uintptr_t function_start, uintptr_t function_end,
                       uintptr_t segment_start, uintptr_t segment_end,
                       WorkerWorkspace& ws,
                       std::vector<uintptr_t>& out_external_targets,
                       u64& out_instruction_count) {
    const size_t saved_ext_count = out_external_targets.size();
    const size_t span = function_end - function_start;
    constexpr size_t MaxFlatVisitedSpan = 256 * 1024;
    const bool use_flat = span <= MaxFlatVisitedSpan;
    if (use_flat) {
        if (ws.visited_buf.size() < span) {
            ws.visited_buf.resize(span);
        }
        std::fill_n(ws.visited_buf.begin(), span, u8{0});
    } else {
        ws.visited_set.clear();
    }

    auto mark_visited = [&](uintptr_t addr) -> bool {
        if (use_flat) {
            const size_t off = addr - function_start;
            if (ws.visited_buf[off] != 0) {
                return false;
            }
            ws.visited_buf[off] = 1;
            return true;
        }
        return ws.visited_set.insert(addr).second;
    };

    ws.blocks.clear();
    ws.blocks.push_back(function_start);
    u64 inst_count = 0;

    ZydisDecodedInstruction inst{};
    while (!ws.blocks.empty()) {
        uintptr_t address = ws.blocks.back();
        ws.blocks.pop_back();

        while (address >= function_start && address < function_end && mark_visited(address)) {
            const auto status = ZydisDecoderDecodeInstruction(
                &ws.decoder, &ws.ctx, reinterpret_cast<const void*>(address),
                function_end - address, &inst);
            if (!ZYAN_SUCCESS(status) || inst.length == 0) {
                break;
            }
            ++inst_count;

            // Any ModR/M+SIB memory operand with base index 4 (RSP/R12) and negative disp
            // could access the red zone; indirect unconditional branches could hide a jump table.
            if ((inst.attributes & ZYDIS_ATTRIB_HAS_SIB) != 0 &&
                inst.raw.modrm.mod != 3 &&
                (inst.raw.sib.base & 0x7) == 4 &&
                inst.raw.disp.size != 0 &&
                inst.raw.disp.value < 0) {
                out_external_targets.resize(saved_ext_count);
                return true;
            }

            uintptr_t branch_target = 0;
            const bool is_cond = inst.meta.category == ZYDIS_CATEGORY_COND_BR;
            const bool is_uncond = inst.meta.category == ZYDIS_CATEGORY_UNCOND_BR;
            if ((is_cond || is_uncond) && inst.raw.imm[0].is_relative) {
                branch_target = static_cast<uintptr_t>(
                    static_cast<s64>(address) + static_cast<s64>(inst.length) +
                    inst.raw.imm[0].value.s);
            }

            if (is_cond) {
                if (branch_target >= function_start && branch_target < function_end) {
                    ws.blocks.push_back(branch_target);
                } else if (branch_target >= segment_start && branch_target < segment_end) {
                    out_external_targets.push_back(branch_target);
                }
            } else if (IsControlFlowTerminator(inst)) {
                if (is_uncond) {
                    if (branch_target >= function_start && branch_target < function_end) {
                        ws.blocks.push_back(branch_target);
                    } else if (branch_target >= segment_start && branch_target < segment_end) {
                        out_external_targets.push_back(branch_target);
                    } else if (branch_target == 0) {
                        out_external_targets.resize(saved_ext_count);
                        return true;
                    }
                }
                break;
            }
            address += inst.length;
        }
    }

    out_instruction_count = inst_count;
    return false;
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
    uintptr_t function_end, uintptr_t table_bounds_start, uintptr_t table_bounds_end) {
    const size_t branch_idx = function.LowerBoundInstruction(branch_address);
    if (branch_idx == DecodedFunction::npos ||
        function.instructions[branch_idx].instruction.mnemonic != ZYDIS_MNEMONIC_JMP ||
        function.instructions[branch_idx].operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER) {
        return std::nullopt;
    }
    const ZydisRegister target_reg = function.instructions[branch_idx].operands[0].reg.value;

    const auto previous_contiguous = [&function](size_t idx) -> size_t {
        if (idx == 0 || idx == DecodedFunction::npos) {
            return DecodedFunction::npos;
        }
        const size_t prev = idx - 1;
        return function.instructions[prev].address + function.instructions[prev].instruction.length ==
                       function.instructions[idx].address
                   ? prev
                   : DecodedFunction::npos;
    };

    constexpr size_t MaxInterveningInstructions = 4;
    size_t add_idx = DecodedFunction::npos;
    size_t pattern_cursor = branch_idx;
    for (size_t count = 0; count <= MaxInterveningInstructions; ++count) {
        const size_t candidate_idx = previous_contiguous(pattern_cursor);
        if (candidate_idx == DecodedFunction::npos) {
            break;
        }
        const auto& decoded = function.instructions[candidate_idx];
        if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_ADD &&
            decoded.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            IsSameRegister(decoded.operands[0].reg.value, target_reg) &&
            decoded.operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            add_idx = candidate_idx;
            break;
        }
        if (WritesRegister(decoded, target_reg) || IsControlFlowTerminator(decoded.instruction)) {
            return std::nullopt;
        }
        pattern_cursor = candidate_idx;
    }
    if (add_idx == DecodedFunction::npos) {
        return std::nullopt;
    }
    const ZydisRegister table_reg = function.instructions[add_idx].operands[1].reg.value;

    const size_t load_idx = previous_contiguous(add_idx);
    if (load_idx == DecodedFunction::npos ||
        function.instructions[load_idx].instruction.mnemonic != ZYDIS_MNEMONIC_MOVSXD ||
        function.instructions[load_idx].operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
        !IsSameRegister(function.instructions[load_idx].operands[0].reg.value, target_reg) ||
        function.instructions[load_idx].operands[1].type != ZYDIS_OPERAND_TYPE_MEMORY ||
        !IsSameRegister(function.instructions[load_idx].operands[1].mem.base, table_reg) ||
        function.instructions[load_idx].operands[1].mem.index == ZYDIS_REGISTER_NONE ||
        function.instructions[load_idx].operands[1].mem.scale != sizeof(s32)) {
        return std::nullopt;
    }
    const auto& load_inst = function.instructions[load_idx];
    const ZydisRegister index_reg = load_inst.operands[1].mem.index;
    ZydisRegister tracked_index_reg = index_reg;

    struct CandidateCmpBounds {
        ZydisRegister reg{};
        size_t table_size{};
        uintptr_t guarded_path_start{};
        bool is_inverted{};
    };
    std::vector<CandidateCmpBounds> seen_cmp_bounds;

    constexpr size_t MaxPatternInstructions = 64;
    std::optional<size_t> table_size;
    std::optional<uintptr_t> guarded_path_start;
    bool is_inverted = false;
    size_t cursor = load_idx;
    for (size_t count = 0; count < MaxPatternInstructions; ++count) {
        cursor = previous_contiguous(cursor);
        if (cursor == DecodedFunction::npos) {
            break;
        }
        const auto& decoded = function.instructions[cursor];
        if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_CMP &&
            decoded.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            decoded.operands[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            const uintptr_t next_address = decoded.address + decoded.instruction.length;
            const size_t bounds_branch_idx = function.LowerBoundInstruction(next_address);
            if (bounds_branch_idx != DecodedFunction::npos) {
                const auto& bounds_branch = function.instructions[bounds_branch_idx];
                const s64 bound = decoded.operands[1].imm.is_signed
                                      ? decoded.operands[1].imm.value.s
                                      : static_cast<s64>(decoded.operands[1].imm.value.u);
                if (bound >= 0) {
                    std::optional<size_t> sz;
                    uintptr_t gps{};
                    bool inv = false;
                    if (bounds_branch.instruction.mnemonic == ZYDIS_MNEMONIC_JNBE) {
                        sz = static_cast<size_t>(bound) + 1;
                        gps = next_address + bounds_branch.instruction.length;
                    } else if (bounds_branch.instruction.mnemonic == ZYDIS_MNEMONIC_JNB) {
                        sz = static_cast<size_t>(bound);
                        gps = next_address + bounds_branch.instruction.length;
                    } else if (bounds_branch.instruction.mnemonic == ZYDIS_MNEMONIC_JBE) {
                        sz = static_cast<size_t>(bound) + 1;
                        gps = GetRelativeTarget(bounds_branch);
                        inv = true;
                    } else if (bounds_branch.instruction.mnemonic == ZYDIS_MNEMONIC_JB) {
                        sz = static_cast<size_t>(bound);
                        gps = GetRelativeTarget(bounds_branch);
                        inv = true;
                    }
                    if (sz) {
                        const ZydisRegister cmp_reg = decoded.operands[0].reg.value;
                        if (IsSameRegister(cmp_reg, tracked_index_reg)) {
                            table_size = *sz;
                            guarded_path_start = gps;
                            is_inverted = inv;
                            break;
                        }
                        // Clang may emit `mov ecx, r11d; cmp r11d, imm` (mov precedes cmp).
                        seen_cmp_bounds.push_back(CandidateCmpBounds{cmp_reg, *sz, gps, inv});
                    }
                }
            }
            if (IsSameRegister(decoded.operands[0].reg.value, tracked_index_reg)) {
                return std::nullopt;
            }
        }
        if (WritesRegister(decoded, tracked_index_reg)) {
            if ((decoded.instruction.mnemonic == ZYDIS_MNEMONIC_MOV ||
                 decoded.instruction.mnemonic == ZYDIS_MNEMONIC_MOVZX) &&
                decoded.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                IsSameRegister(decoded.operands[0].reg.value, tracked_index_reg) &&
                decoded.operands[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                tracked_index_reg = decoded.operands[1].reg.value;
                bool matched = false;
                for (const auto& cb : seen_cmp_bounds) {
                    if (IsSameRegister(cb.reg, tracked_index_reg)) {
                        table_size = cb.table_size;
                        guarded_path_start = cb.guarded_path_start;
                        is_inverted = cb.is_inverted;
                        matched = true;
                        break;
                    }
                }
                if (matched) {
                    break;
                }
                continue;
            }
            return std::nullopt;
        }
    }
    if (!table_size) {
        for (size_t idx = 0; idx < function.instructions.size(); ++idx) {
            const auto& decoded = function.instructions[idx];
            if (decoded.address >= branch_address) break;
            if (decoded.instruction.meta.category == ZYDIS_CATEGORY_COND_BR) {
                uintptr_t target = GetRelativeTarget(decoded);
                if (target <= load_inst.address && (load_inst.address - target) <= 64) {
                    if (idx > 0) {
                        const auto& cmp_dec = function.instructions[idx - 1];
                        if (cmp_dec.address + cmp_dec.instruction.length == decoded.address &&
                            cmp_dec.instruction.mnemonic == ZYDIS_MNEMONIC_CMP &&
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

    std::vector<uintptr_t> table_candidates;
    cursor = load_idx;
    for (size_t count = 0; count < MaxPatternInstructions; ++count) {
        cursor = previous_contiguous(cursor);
        if (cursor == DecodedFunction::npos) {
            break;
        }
        const auto& cand_dec = function.instructions[cursor];
        if (!WritesRegister(cand_dec, table_reg)) {
            continue;
        }
        if (const auto address = decode_table_address(cand_dec)) {
            table_candidates.push_back(*address);
        }
        break;
    }
    if (table_candidates.empty()) {
        for (const auto& decoded : function.instructions) {
            if (decoded.address >= branch_address) {
                break;
            }
            if (const auto table_address = decode_table_address(decoded)) {
                table_candidates.push_back(*table_address);
            }
        }
    }
    std::ranges::sort(table_candidates);
    table_candidates.erase(std::ranges::unique(table_candidates).begin(), table_candidates.end());

    constexpr size_t MaxJumpTableEntries = 4096;
    if (*table_size == 0 || *table_size > MaxJumpTableEntries) {
        return std::nullopt;
    }

    std::optional<std::vector<uintptr_t>> resolved_targets;
    for (const uintptr_t table_address : table_candidates) {
        // Jump tables often live in .rodata outside .text, so validate table_address
        // against the full mapped module image while keeping jump targets inside the function.
        if (table_address < table_bounds_start || table_address > table_bounds_end ||
            *table_size > (table_bounds_end - table_address) / sizeof(s32)) {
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
                               uintptr_t segment_start, uintptr_t segment_end,
                               uintptr_t table_bounds_start, uintptr_t table_bounds_end,
                               WorkerWorkspace& ws,
                               std::vector<uintptr_t>& out_external_targets) {
    DecodedFunction function;
    function.start = function_start;
    function.end = function_end;

    const size_t span = function_end - function_start;
    constexpr size_t MaxFlatVisitedSpan = 256 * 1024;
    const bool use_flat = span <= MaxFlatVisitedSpan;
    if (use_flat) {
        if (ws.visited_buf.size() < span) {
            ws.visited_buf.resize(span);
        }
        std::fill_n(ws.visited_buf.begin(), span, u8{0});
    } else {
        ws.visited_set.clear();
    }
    auto is_visited = [&](uintptr_t addr) -> bool {
        if (use_flat) {
            return ws.visited_buf[addr - function_start] != 0;
        }
        return ws.visited_set.contains(addr);
    };
    auto mark_visited = [&](uintptr_t addr) {
        if (use_flat) {
            ws.visited_buf[addr - function_start] = 1;
        } else {
            ws.visited_set.insert(addr);
        }
    };

    ws.blocks.clear();
    ws.blocks.push_back(function_start);
    ws.indirect_branches.clear();
    ws.resolved_indirect_branches.clear();

    while (true) {
        while (!ws.blocks.empty()) {
            uintptr_t address = ws.blocks.back();
            ws.blocks.pop_back();

            while (address >= function_start && address < function_end && !is_visited(address)) {
                mark_visited(address);
                auto decoded = DecodeCodeInstruction(address, function_end, &ws.decoder);
                if (decoded.instruction.length == 0) {
                    break;
                }

                function.uses_red_zone |= decoded.has_red_zone_operand;
                function.requires_conservative_red_zone_tracking |=
                    decoded.has_unmodeled_red_zone_operand ||
                    (decoded.changes_stack_pointer && !decoded.stack_pointer_delta.has_value());

                const uintptr_t next_address = address + decoded.instruction.length;
                const uintptr_t branch_target = GetRelativeTarget(decoded);
                const bool is_cond = decoded.instruction.meta.category == ZYDIS_CATEGORY_COND_BR;
                const bool is_uncond = decoded.instruction.meta.category == ZYDIS_CATEGORY_UNCOND_BR;
                if (branch_target >= function_start && branch_target < function_end) {
                    function.branch_targets.push_back(branch_target);
                } else if ((is_cond || is_uncond) &&
                           branch_target >= segment_start && branch_target < segment_end) {
                    out_external_targets.push_back(branch_target);
                }
                function.instructions.push_back(decoded);

                if (is_cond) {
                    if (branch_target >= function_start && branch_target < function_end) {
                        ws.blocks.push_back(branch_target);
                    }
                } else if (IsControlFlowTerminator(decoded.instruction)) {
                    if (is_uncond && branch_target >= function_start && branch_target < function_end) {
                        ws.blocks.push_back(branch_target);
                    } else if (is_uncond && branch_target == 0) {
                        // Unindexed memory-indirect tail jumps (e.g. GOT/vtable jmp [rip+slot] or
                        // jmp [rax+off]) exit the function rather than branching internally, so keep
                        // register / indexed-table jumps in indirect_branches for table resolution.
                        const bool is_unindexed_mem_tail =
                            decoded.instruction.operand_count_visible >= 1 &&
                            decoded.operands[0].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                            decoded.operands[0].mem.index == ZYDIS_REGISTER_NONE;
                        if (!is_unindexed_mem_tail) {
                            ws.indirect_branches.push_back(address);
                        }
                    }
                    break;
                }
                address = next_address;
            }
        }

        function.SortInstructions();
        function.SortAndUniqueBranchTargets();

        bool discovered_block = false;
        for (const uintptr_t branch_address : ws.indirect_branches) {
            if (std::ranges::find(ws.resolved_indirect_branches, branch_address) !=
                ws.resolved_indirect_branches.end()) {
                continue;
            }
            const auto targets = ResolveBoundedJumpTable(function, branch_address, function_start,
                                                         function_end, table_bounds_start,
                                                         table_bounds_end);
            if (!targets) {
                continue;
            }
            ws.resolved_indirect_branches.push_back(branch_address);
            function.resolved_jump_tables.emplace_back(branch_address, *targets);
            for (const uintptr_t target : *targets) {
                function.branch_targets.push_back(target);
                if (!is_visited(target)) {
                    ws.blocks.push_back(target);
                    discovered_block = true;
                }
            }
        }
        if (!discovered_block) {
            break;
        }
    }
    function.has_indirect_branch =
        ws.indirect_branches.size() != ws.resolved_indirect_branches.size();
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

void AnalyzeRedZoneLiveness(DecodedFunction& function, WorkerWorkspace& ws) {
    if (!function.uses_red_zone) {
        return;
    }

    if (function.has_indirect_branch || function.requires_conservative_red_zone_tracking ||
        std::ranges::any_of(function.branch_targets, [&function](uintptr_t target) {
            return function.FindInstruction(target) == nullptr;
        })) {
        for (auto& decoded : function.instructions) {
            decoded.red_zone_live.set();
        }
        return;
    }

    const size_t count = function.instructions.size();
    if (ws.live_in.size() < count) {
        ws.live_in.resize(count);
    }
    std::fill_n(ws.live_in.begin(), count, RedZoneMask{});

    bool changed;
    do {
        changed = false;
        for (size_t reverse_index = count; reverse_index-- > 0;) {
            const auto& decoded = function.instructions[reverse_index];
            RedZoneMask live_out;

            const auto add_successor = [&](uintptr_t address) {
                if (const size_t succ = function.LowerBoundInstruction(address);
                    succ != DecodedFunction::npos) {
                    live_out |= ws.live_in[succ];
                }
            };

            const uintptr_t next_address = decoded.address + decoded.instruction.length;
            const uintptr_t branch_target = GetRelativeTarget(decoded);
            if (decoded.instruction.meta.category == ZYDIS_CATEGORY_COND_BR) {
                add_successor(next_address);
                add_successor(branch_target);
            } else if (decoded.instruction.meta.category == ZYDIS_CATEGORY_UNCOND_BR) {
                if (branch_target != 0) {
                    add_successor(branch_target);
                } else if (const auto* targets = function.FindJumpTableTargets(decoded.address)) {
                    for (const uintptr_t target : *targets) {
                        add_successor(target);
                    }
                }
            } else if (!IsControlFlowTerminator(decoded.instruction)) {
                add_successor(next_address);
            }

            const RedZoneMask translated_live_out =
                decoded.stack_pointer_delta.has_value()
                    ? TranslateRedZoneMask(live_out, *decoded.stack_pointer_delta)
                    : live_out;
            const RedZoneMask new_live_in =
                decoded.red_zone_use | (translated_live_out & ~decoded.red_zone_def);
            if (new_live_in != ws.live_in[reverse_index]) {
                ws.live_in[reverse_index] = new_live_in;
                changed = true;
            }
        }
    } while (changed);

    for (size_t index = 0; index < count; ++index) {
        function.instructions[index].red_zone_live = ws.live_in[index];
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
            // Relocated trampolines lie outside rel8 reach; clear original narrow branch_type/width
            // so ZydisEncoder widens rel8 jcc/jmp to rel32 instead of failing encoding.
            request.branch_type = ZYDIS_BRANCH_TYPE_NONE;
            request.branch_width = ZYDIS_BRANCH_WIDTH_NONE;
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

bool GenerateProtectedIndirectBranch(const DecodedCodeInstruction& decoded,
                                     Xbyak::CodeGenerator& generator, bool is_call) {
    ASSERT(is_call ? decoded.instruction.meta.category == ZYDIS_CATEGORY_CALL
                   : decoded.instruction.mnemonic == ZYDIS_MNEMONIC_JMP);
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
    if (is_call) {
        generator.call(ptr[rsp - GuestRedZoneSize - sizeof(uintptr_t)]);
    } else {
        generator.jmp(ptr[rsp - GuestRedZoneSize - sizeof(uintptr_t)]);
    }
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

namespace {

struct FrameDispPatch {
    uintptr_t instruction_addr{};
    u8 disp_offset{};
    u8 disp_size{}; // 8 or 32
    s32 shifted_disp{};
};

struct FrameOutOfPlacePatch {
    uintptr_t instruction_addr{};
    u8 operand_index{};
    s64 shifted_disp{};
};

void ApplyDispPatchToBytes(u8* inst_bytes, const FrameDispPatch& patch) {
    if (patch.disp_size == 8) {
        const s8 val = static_cast<s8>(patch.shifted_disp);
        std::memcpy(inst_bytes + patch.disp_offset, &val, sizeof(val));
    } else if (patch.disp_size == 32) {
        const s32 val = patch.shifted_disp;
        std::memcpy(inst_bytes + patch.disp_offset, &val, sizeof(val));
    }
}

bool EncodeOutOfPlaceShiftedInstruction(const DecodedCodeInstruction& decoded,
                                        const FrameOutOfPlacePatch& oop_patch,
                                        Xbyak::CodeGenerator& generator) {
    ZydisEncoderRequest request{};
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
            // Relocated trampolines lie outside rel8 reach; clear original narrow branch_type/width
            // so ZydisEncoder widens rel8 jcc/jmp to rel32 instead of failing encoding.
            request.branch_type = ZYDIS_BRANCH_TYPE_NONE;
            request.branch_width = ZYDIS_BRANCH_WIDTH_NONE;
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
    request.operands[oop_patch.operand_index].mem.displacement = oop_patch.shifted_disp;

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

bool EncodeRelocatedWithDispShift(const DecodedCodeInstruction& decoded,
                                  const ZydisDecoder* decoder,
                                  const FrameDispPatch* disp_patch,
                                  const FrameOutOfPlacePatch* oop_patch,
                                  Xbyak::CodeGenerator& generator) {
    if (oop_patch != nullptr) {
        return EncodeOutOfPlaceShiftedInstruction(decoded, *oop_patch, generator);
    }
    if (disp_patch == nullptr) {
        return EncodeRelocatedInstruction(decoded, generator);
    }
    std::array<u8, ZYDIS_MAX_INSTRUCTION_LENGTH> raw_bytes{};
    std::memcpy(raw_bytes.data(), reinterpret_cast<const void*>(decoded.address),
                decoded.instruction.length);
    ApplyDispPatchToBytes(raw_bytes.data(), *disp_patch);

    DecodedCodeInstruction shifted{};
    if (!DecodeCodeInstructionFromBytes(decoder, raw_bytes.data(), decoded.instruction.length,
                                        decoded.address, shifted)) {
        return false;
    }
    return EncodeRelocatedInstruction(shifted, generator);
}

enum class FrameTransformRejectReason {
    Ok,
    NotEligible,
    ExternalEntry,
    CallOrBadRsp,
    DispSizeChanged,
    CfgRspConflict,
    SpanOverlapOrTooSmall,
    TrampolineFailed,
};

struct FramePlanStats {
    u64 applied{};
    u64 reject_not_eligible{};
    u64 reject_ext_entry{};
    u64 reject_call_or_rsp{};
    u64 reject_disp_size{};
    u64 reject_cfg_rsp{};
    u64 reject_span{};
    u64 reject_trampoline{};
};

bool IsSafeRspDeltaInstruction(const DecodedCodeInstruction& decoded) {
    if (!decoded.stack_pointer_delta.has_value()) {
        return false;
    }
    // push/pop RSP exposes or overwrites RSP value in a way a shifted frame breaks;
    // reject any explicit visible RSP operand on stack-push/pop ops.
    if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_PUSH ||
        decoded.instruction.mnemonic == ZYDIS_MNEMONIC_POP) {
        for (u8 i = 0; i < decoded.instruction.operand_count_visible; ++i) {
            if (decoded.operands[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                IsStackPointerRegister(decoded.operands[i].reg.value)) {
                return false;
            }
            if (decoded.operands[i].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                (IsStackPointerRegister(decoded.operands[i].mem.base) ||
                 IsStackPointerRegister(decoded.operands[i].mem.index))) {
                return false;
            }
        }
    }
    return true;
}

bool IsHostPatchReservedInstruction(const DecodedCodeInstruction& decoded) {
    // Keep SSE4a insertq in-place inside .text so patch_sse4a() runs after patch_red_zones()
    // without either pass splitting or missing emulated instructions.
    return decoded.instruction.mnemonic == ZYDIS_MNEMONIC_INSERTQ;
}

bool TryApplyFrameLevelTransform(const DecodedFunction& function, PatchModule* module,
                                 const ZydisDecoder* decoder,
                                 const std::vector<uintptr_t>& external_targets,
                                 FrameTransformRejectReason& out_reason) {
    out_reason = FrameTransformRejectReason::NotEligible;
    if (!function.uses_red_zone || function.has_indirect_branch ||
        function.requires_conservative_red_zone_tracking || function.instructions.empty()) {
        return false;
    }
    if (function.instructions.front().address != function.start ||
        function.HasBranchTarget(function.start)) {
        return false;
    }
    if (std::ranges::any_of(function.branch_targets, [&function](uintptr_t target) {
            return function.FindInstruction(target) == nullptr;
        })) {
        return false;
    }

    // Reject if another function jumps directly into the body (bypassing entry sub rsp).
    const auto ext_it =
        std::upper_bound(external_targets.begin(), external_targets.end(), function.start);
    if (ext_it != external_targets.end() && *ext_it < function.end) {
        out_reason = FrameTransformRejectReason::ExternalEntry;
        return false;
    }

    // 1. Deterministic CFG rsp_depth verification and exit discovery.
    // Must precede displacement validation so we know exact stack frame depth at every instruction.
    const size_t n = function.instructions.size();
    std::vector<std::optional<s64>> depth_at(n);
    std::vector<size_t> worklist;
    worklist.reserve(32);
    depth_at[0] = 0;
    worklist.push_back(0);

    std::vector<size_t> exit_indices;
    auto push_edge = [&](size_t target_idx, s64 next_depth) -> bool {
        if (target_idx >= n || next_depth > 0) {
            return false;
        }
        if (depth_at[target_idx].has_value()) {
            return *depth_at[target_idx] == next_depth;
        }
        depth_at[target_idx] = next_depth;
        worklist.push_back(target_idx);
        return true;
    };

    while (!worklist.empty()) {
        const size_t idx = worklist.back();
        worklist.pop_back();
        const auto& decoded = function.instructions[idx];
        const s64 cur_depth = *depth_at[idx];
        const auto cat = decoded.instruction.meta.category;

        if (cat == ZYDIS_CATEGORY_RET) {
            if (decoded.instruction.operand_count_visible != 0 || cur_depth != 0) {
                out_reason = FrameTransformRejectReason::CfgRspConflict;
                return false;
            }
            exit_indices.push_back(idx);
            continue;
        }

        if (cat == ZYDIS_CATEGORY_UNCOND_BR) {
            const uintptr_t target = GetRelativeTarget(decoded);
            if (target != 0) {
                if (target >= function.start && target < function.end) {
                    const size_t target_idx = function.LowerBoundInstruction(target);
                    if (target_idx == DecodedFunction::npos || !push_edge(target_idx, cur_depth)) {
                        out_reason = FrameTransformRejectReason::CfgRspConflict;
                        return false;
                    }
                } else {
                    if (cur_depth != 0) {
                        out_reason = FrameTransformRejectReason::CfgRspConflict;
                        return false;
                    }
                    exit_indices.push_back(idx);
                }
            } else if (const auto* targets = function.FindJumpTableTargets(decoded.address)) {
                for (const uintptr_t jt_target : *targets) {
                    const size_t target_idx = function.LowerBoundInstruction(jt_target);
                    if (target_idx == DecodedFunction::npos || !push_edge(target_idx, cur_depth)) {
                        out_reason = FrameTransformRejectReason::CfgRspConflict;
                        return false;
                    }
                }
            } else {
                out_reason = FrameTransformRejectReason::CfgRspConflict;
                return false;
            }
            continue;
        }

        if (cat == ZYDIS_CATEGORY_COND_BR) {
            const uintptr_t target = GetRelativeTarget(decoded);
            if (target < function.start || target >= function.end) {
                out_reason = FrameTransformRejectReason::CfgRspConflict;
                return false;
            }
            const size_t target_idx = function.LowerBoundInstruction(target);
            const uintptr_t fallthrough = decoded.address + decoded.instruction.length;
            if (target_idx == DecodedFunction::npos || idx + 1 >= n ||
                function.instructions[idx + 1].address != fallthrough ||
                !push_edge(target_idx, cur_depth) || !push_edge(idx + 1, cur_depth)) {
                out_reason = FrameTransformRejectReason::CfgRspConflict;
                return false;
            }
            continue;
        }

        if (IsControlFlowTerminator(decoded.instruction)) {
            continue;
        }

        const s64 next_depth = cur_depth + decoded.stack_pointer_delta.value_or(0);
        const uintptr_t next_addr = decoded.address + decoded.instruction.length;
        if (idx + 1 >= n || function.instructions[idx + 1].address != next_addr ||
            !push_edge(idx + 1, next_depth)) {
            out_reason = FrameTransformRejectReason::CfgRspConflict;
            return false;
        }
    }

    if (exit_indices.empty()) {
        out_reason = FrameTransformRejectReason::CfgRspConflict;
        return false;
    }
    std::ranges::sort(exit_indices);
    exit_indices.erase(std::ranges::unique(exit_indices).begin(), exit_indices.end());

    struct Span {
        std::vector<const DecodedCodeInstruction*> instructions;
        uintptr_t patch_start{};
        uintptr_t continuation{};
        size_t patch_size{};
    };
    struct IncomingRedirect {
        uintptr_t inst_addr{};
        u8 imm_offset{};
        u8 inst_len{};
        bool is_rel8{};
    };
    struct PlannedExit {
        Span span;
        std::optional<Span> relay_host;
        std::optional<Span> ret_relay_host;
        std::vector<IncomingRedirect> redirects;
        size_t exit_trampoline_offset{};
        size_t ret_trampoline_offset{};
        size_t host_trampoline_offset{};
        size_t ret_host_trampoline_offset{};
    };

    // 2. Validate instructions & choose layout strategy:
    //   - Pre-Prologue 3-Zone (default): `sub rsp, entry_pad` before prologue pushes/sub-rsp;
    //     Zone 1 stays unshifted, Zone 2 shifts to [Aligned(F_rz) .. F_rz + entry_pad), Zone 3 +entry_pad.
    //   - Post-Prologue Monolithic: used when [rsp + reg*scale + disp] or frame LEA touches Zone 1/2
    //     at F_rz > 0 (arrays/pointers crossing RSP boundary must never be split across Zone 1/2).
    //     Prologue runs first, then `sub rsp, 128` runs before the body, `add rsp, 128` before epilogues,
    //     and every RSP memory access in the body gets a uniform +128 displacement shift.
    std::optional<s64> red_zone_frame_bytes;
    bool has_indexed_rsp = false;
    bool has_frame_lea = false;
    for (size_t idx = 0; idx < n; ++idx) {
        const auto& decoded = function.instructions[idx];
        const auto& inst = decoded.instruction;
        const bool is_lea_rsp = inst.mnemonic == ZYDIS_MNEMONIC_LEA &&
                                inst.operand_count_visible >= 2 &&
                                decoded.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                                IsStackPointerRegister(decoded.operands[0].reg.value);
        if (is_lea_rsp) {
            continue;
        }
        for (u8 i = 0; i < inst.operand_count_visible; ++i) {
            const auto& op = decoded.operands[i];
            if (op.type != ZYDIS_OPERAND_TYPE_MEMORY ||
                !IsStackPointerRegister(op.mem.base)) {
                continue;
            }
            if (op.mem.index != ZYDIS_REGISTER_NONE) {
                has_indexed_rsp = true;
            } else if (inst.mnemonic == ZYDIS_MNEMONIC_LEA) {
                has_frame_lea = true;
            }
            if (op.mem.disp.value < 0) {
                if (!depth_at[idx].has_value() || *depth_at[idx] > 0) {
                    out_reason = FrameTransformRejectReason::CfgRspConflict;
                    return false;
                }
                const s64 frame_bytes = -(*depth_at[idx]);
                if (!red_zone_frame_bytes.has_value()) {
                    red_zone_frame_bytes = frame_bytes;
                } else if (*red_zone_frame_bytes != frame_bytes) {
                    if (!has_indexed_rsp && !has_frame_lea) {
                        out_reason = FrameTransformRejectReason::CallOrBadRsp;
                        return false;
                    }
                }
            }
        }
    }

    bool monolithic_post_prologue = false;
    Span mono_entry_span{};
    std::vector<Span> mono_exit_spans;
    std::vector<bool> mono_skip_inst;

    if ((has_indexed_rsp || has_frame_lea) && red_zone_frame_bytes.value_or(0) > 0) {
        // Plan Post-Prologue Monolithic (+128) transform so buffers crossing RSP stay contiguous.
        size_t prologue_end_idx = 0;
        uintptr_t expected_addr = function.start;
        while (prologue_end_idx < n) {
            const auto& dec = function.instructions[prologue_end_idx];
            if (dec.address != expected_addr ||
                (prologue_end_idx > 0 && function.HasBranchTarget(dec.address)) ||
                IsControlFlowTerminator(dec.instruction) ||
                dec.instruction.meta.category == ZYDIS_CATEGORY_COND_BR ||
                IsHostPatchReservedInstruction(dec) ||
                !IsSafeRspDeltaInstruction(dec) ||
                dec.stack_pointer_delta.value_or(0) >= 0) {
                break;
            }
            mono_entry_span.instructions.push_back(&dec);
            mono_entry_span.patch_size += dec.instruction.length;
            expected_addr += dec.instruction.length;
            ++prologue_end_idx;
        }
        mono_entry_span.patch_start = function.start;
        mono_entry_span.continuation = expected_addr;

        if (prologue_end_idx == 0 || prologue_end_idx >= n ||
            mono_entry_span.patch_size < NearJumpSize ||
            !depth_at[prologue_end_idx].has_value() || *depth_at[prologue_end_idx] >= 0) {
            out_reason = FrameTransformRejectReason::CallOrBadRsp;
            return false;
        }

        const s64 prologue_depth = *depth_at[prologue_end_idx];
        mono_skip_inst.assign(n, false);
        for (size_t i = 0; i < prologue_end_idx; ++i) {
            mono_skip_inst[i] = true;
        }

        for (const size_t exit_idx : exit_indices) {
            if (exit_idx < prologue_end_idx) {
                out_reason = FrameTransformRejectReason::SpanOverlapOrTooSmall;
                return false;
            }
            const auto& exit_dec = function.instructions[exit_idx];
            Span s{
                .instructions = {&exit_dec},
                .patch_start = exit_dec.address,
                .continuation = exit_dec.address + exit_dec.instruction.length,
                .patch_size = exit_dec.instruction.length,
            };
            size_t cur_idx = exit_idx;
            while (cur_idx > prologue_end_idx) {
                const bool reached_body_depth =
                    depth_at[cur_idx].has_value() && *depth_at[cur_idx] == prologue_depth;
                if (reached_body_depth && s.patch_size >= NearJumpSize) {
                    break;
                }
                if (function.HasBranchTarget(s.patch_start)) {
                    break;
                }
                const size_t prev_idx = cur_idx - 1;
                const auto& prev = function.instructions[prev_idx];
                if (prev.address + prev.instruction.length != s.patch_start ||
                    IsControlFlowTerminator(prev.instruction) ||
                    IsHostPatchReservedInstruction(prev) ||
                    prev.instruction.meta.category == ZYDIS_CATEGORY_COND_BR ||
                    !depth_at[prev_idx].has_value() || *depth_at[prev_idx] > 0) {
                    break;
                }
                if (reached_body_depth && *depth_at[prev_idx] != prologue_depth) {
                    break;
                }
                s.instructions.insert(s.instructions.begin(), &prev);
                s.patch_start = prev.address;
                s.patch_size += prev.instruction.length;
                cur_idx = prev_idx;
            }
            if (!depth_at[cur_idx].has_value() || *depth_at[cur_idx] != prologue_depth ||
                s.patch_size < ShortJumpSize) {
                out_reason = FrameTransformRejectReason::SpanOverlapOrTooSmall;
                return false;
            }
            for (size_t k = cur_idx; k <= exit_idx; ++k) {
                if (mono_skip_inst[k]) {
                    out_reason = FrameTransformRejectReason::SpanOverlapOrTooSmall;
                    return false;
                }
                mono_skip_inst[k] = true;
            }
            mono_exit_spans.push_back(std::move(s));
        }

        // Verify the entire function body between prologue and epilogues runs at constant prologue_depth.
        for (size_t idx = prologue_end_idx; idx < n; ++idx) {
            if (mono_skip_inst[idx] || !depth_at[idx].has_value()) {
                continue;
            }
            if (*depth_at[idx] != prologue_depth || function.instructions[idx].changes_stack_pointer) {
                out_reason = FrameTransformRejectReason::CfgRspConflict;
                return false;
            }
        }
        monolithic_post_prologue = true;
    }

    // Keep entry stack adjustment a multiple of 16 bytes AND align the shifted Zone 2 offset
    // to 16 bytes above F_rz so aligned SIMD accesses (e.g. vmovaps) preserve exact RSP % 16.
    const s64 aligned_rz_frame =
        (!monolithic_post_prologue && red_zone_frame_bytes.has_value())
            ? ((*red_zone_frame_bytes + 15) & ~s64{15})
            : 0;
    const s64 entry_pad =
        (!monolithic_post_prologue && red_zone_frame_bytes.has_value() &&
         (*red_zone_frame_bytes % 16) != 0)
            ? static_cast<s64>(GuestRedZoneSize + 16)
            : static_cast<s64>(GuestRedZoneSize);
    const s64 zone2_shift = aligned_rz_frame + static_cast<s64>(GuestRedZoneSize);

    std::vector<FrameDispPatch> disp_patches;
    std::vector<FrameOutOfPlacePatch> oop_patches;
    disp_patches.reserve(16);

    for (size_t idx = 0; idx < n; ++idx) {
        const auto& decoded = function.instructions[idx];
        const auto& inst = decoded.instruction;
        if (inst.meta.category == ZYDIS_CATEGORY_CALL || decoded.replaces_stack_pointer ||
            (decoded.changes_stack_pointer && !decoded.stack_pointer_delta.has_value()) ||
            inst.mnemonic == ZYDIS_MNEMONIC_ENTER || inst.mnemonic == ZYDIS_MNEMONIC_LEAVE) {
            out_reason = FrameTransformRejectReason::CallOrBadRsp;
            return false;
        }

        // Reject reading/writing RSP as a general register operand (e.g. mov rbp, rsp).
        const bool is_ret = inst.meta.category == ZYDIS_CATEGORY_RET;
        const bool is_safe_rsp_delta = IsSafeRspDeltaInstruction(decoded);
        for (u8 i = 0; i < inst.operand_count; ++i) {
            const auto& op = decoded.operands[i];
            if (op.type == ZYDIS_OPERAND_TYPE_REGISTER && IsStackPointerRegister(op.reg.value)) {
                if (!is_ret && !is_safe_rsp_delta) {
                    out_reason = FrameTransformRejectReason::CallOrBadRsp;
                    return false;
                }
            }
        }

        if (monolithic_post_prologue && mono_skip_inst[idx]) {
            continue;
        }

        // Skip lea rsp, [rsp + imm] (it only updates RSP relatively and needs no disp shift).
        const bool is_lea_rsp = inst.mnemonic == ZYDIS_MNEMONIC_LEA &&
                                inst.operand_count_visible >= 2 &&
                                decoded.operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                                IsStackPointerRegister(decoded.operands[0].reg.value);

        for (u8 i = 0; i < inst.operand_count_visible; ++i) {
            const auto& op = decoded.operands[i];
            if (op.type != ZYDIS_OPERAND_TYPE_MEMORY) {
                continue;
            }
            if (IsStackPointerRegister(op.mem.index)) {
                out_reason = FrameTransformRejectReason::CallOrBadRsp;
                return false;
            }
            if (!IsStackPointerRegister(op.mem.base) || is_lea_rsp) {
                continue;
            }

            if (!depth_at[idx].has_value() || *depth_at[idx] > 0) {
                out_reason = FrameTransformRejectReason::CfgRspConflict;
                return false;
            }
            const s64 frame_bytes = -(*depth_at[idx]);
            const s64 access_bytes = std::max<s64>(op.size / 8, 1);
            const s64 orig_disp = op.mem.disp.value;
            s64 shifted = 0;
            if (monolithic_post_prologue) {
                // Entire body sits above a contiguous 128-byte pad allocated right after prologue.
                if (op.mem.index == ZYDIS_REGISTER_NONE) {
                    if (orig_disp < -static_cast<s64>(GuestRedZoneSize)) {
                        out_reason = FrameTransformRejectReason::CallOrBadRsp;
                        return false;
                    }
                    if (orig_disp >= frame_bytes &&
                        orig_disp < frame_bytes + static_cast<s64>(sizeof(u64))) {
                        out_reason = FrameTransformRejectReason::CallOrBadRsp;
                        return false;
                    }
                }
                shifted = orig_disp + static_cast<s64>(GuestRedZoneSize);
            } else if (orig_disp < 0) {
                // Shifted red-zone access lands cleanly in [Aligned(F_rz) .. F_rz + entry_pad) above Zone 1,
                // preserving 16-byte stack alignment because zone2_shift is a multiple of 16.
                if (orig_disp + static_cast<s64>(GuestRedZoneSize) < 0 ||
                    orig_disp + access_bytes > 0) {
                    out_reason = FrameTransformRejectReason::CallOrBadRsp;
                    return false;
                }
                shifted = orig_disp + zone2_shift;
            } else if (orig_disp + access_bytes <= frame_bytes) {
                // Zone 1 (local sub-rsp / saved register frame below RSP_in - entry_pad): keep as-is.
                continue;
            } else {
                // Positive [rsp + disp] above Zone 1 is only safe in caller stack args above ret_addr.
                if (orig_disp < frame_bytes + static_cast<s64>(sizeof(u64))) {
                    out_reason = FrameTransformRejectReason::CallOrBadRsp;
                    return false;
                }
                shifted = orig_disp + entry_pad;
            }
            if (shifted < std::numeric_limits<s32>::min() ||
                shifted > std::numeric_limits<s32>::max()) {
                out_reason = FrameTransformRejectReason::DispSizeChanged;
                return false;
            }

            bool in_place_ok =
                inst.encoding != ZYDIS_INSTRUCTION_ENCODING_EVEX &&
                (inst.raw.disp.size == 8 || inst.raw.disp.size == 32) &&
                inst.raw.disp.value == orig_disp &&
                static_cast<size_t>(inst.raw.disp.offset) + inst.raw.disp.size / 8 <= inst.length;
            if (in_place_ok && inst.raw.disp.size == 8) {
                in_place_ok = shifted >= std::numeric_limits<s8>::min() &&
                              shifted <= std::numeric_limits<s8>::max();
            }

            if (in_place_ok) {
                FrameDispPatch patch{
                    .instruction_addr = decoded.address,
                    .disp_offset = inst.raw.disp.offset,
                    .disp_size = inst.raw.disp.size,
                    .shifted_disp = static_cast<s32>(shifted),
                };
                std::array<u8, ZYDIS_MAX_INSTRUCTION_LENGTH> test_bytes{};
                std::memcpy(test_bytes.data(), reinterpret_cast<const void*>(decoded.address),
                            inst.length);
                ApplyDispPatchToBytes(test_bytes.data(), patch);
                DecodedCodeInstruction verify_inst{};
                if (DecodeCodeInstructionFromBytes(decoder, test_bytes.data(), inst.length,
                                                   decoded.address, verify_inst) &&
                    verify_inst.instruction.length == inst.length &&
                    verify_inst.operands[i].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                    IsStackPointerRegister(verify_inst.operands[i].mem.base) &&
                    verify_inst.operands[i].mem.disp.value == shifted) {
                    disp_patches.push_back(patch);
                    continue;
                }
            }

            // Cannot patch in-place (e.g. [rsp] or [rsp + >=0]): plan trampoline relocation.
            // Verify upfront that ZydisEncoder can encode the shifted instruction cleanly.
            Xbyak::CodeGenerator dummy_chk(64);
            FrameOutOfPlacePatch oop_patch{
                .instruction_addr = decoded.address,
                .operand_index = i,
                .shifted_disp = shifted,
            };
            if (!EncodeOutOfPlaceShiftedInstruction(decoded, oop_patch, dummy_chk)) {
                out_reason = FrameTransformRejectReason::DispSizeChanged;
                return false;
            }
            oop_patches.push_back(oop_patch);
        }
    }

    // 3. Plan entry span (>= NearJumpSize), exit spans (+ optional rel32 redirects / relay),
    // and relocation spans for any out-of-place [rsp + >=0] instructions.
    Span entry_span{};
    if (monolithic_post_prologue) {
        entry_span = std::move(mono_entry_span);
    } else {
        entry_span = Span{.patch_start = function.start, .continuation = function.start};
        for (size_t idx = 0; idx < n && entry_span.patch_size < NearJumpSize; ++idx) {
            const auto& dec = function.instructions[idx];
            if (dec.address != entry_span.continuation) {
                out_reason = FrameTransformRejectReason::SpanOverlapOrTooSmall;
                return false;
            }
            if (idx != 0 && function.HasBranchTarget(dec.address)) {
                out_reason = FrameTransformRejectReason::SpanOverlapOrTooSmall;
                return false;
            }
            if (IsControlFlowTerminator(dec.instruction) ||
                IsHostPatchReservedInstruction(dec)) {
                out_reason = FrameTransformRejectReason::SpanOverlapOrTooSmall;
                return false;
            }
            entry_span.instructions.push_back(&dec);
            entry_span.patch_size += dec.instruction.length;
            entry_span.continuation += dec.instruction.length;
        }
        if (entry_span.patch_size < NearJumpSize) {
            out_reason = FrameTransformRejectReason::SpanOverlapOrTooSmall;
            return false;
        }
        // Conditional branches relocated inside entry_tramp execute after entry_pad adjustment;
        // reject only if a branch targets bytes inside [patch_start, continuation).
        for (const auto* dec : entry_span.instructions) {
            if (dec->instruction.meta.category == ZYDIS_CATEGORY_COND_BR) {
                const uintptr_t target = GetRelativeTarget(*dec);
                if (target == 0 ||
                    (target >= entry_span.patch_start && target < entry_span.continuation)) {
                    out_reason = FrameTransformRejectReason::SpanOverlapOrTooSmall;
                    return false;
                }
            }
        }
    }

    std::vector<std::pair<uintptr_t, uintptr_t>> reserved_ranges;
    std::vector<std::pair<uintptr_t, uintptr_t>> non_overwrite_protected;
    reserved_ranges.emplace_back(entry_span.patch_start, entry_span.continuation);
    auto overlaps_any = [](const std::vector<std::pair<uintptr_t, uintptr_t>>& ranges,
                           uintptr_t s, uintptr_t e) -> bool {
        return std::ranges::any_of(ranges, [s, e](const auto& r) {
            return s < r.second && r.first < e;
        });
    };
    auto overlaps_reserved = [&](uintptr_t s, uintptr_t e) -> bool {
        return overlaps_any(reserved_ranges, s, e) || overlaps_any(non_overwrite_protected, s, e);
    };

    auto try_find_relay_host_in_range = [&](s64 min_host, s64 max_host,
                                            auto&& extra_overlaps) -> std::optional<Span> {
        if (min_host > max_host) {
            return std::nullopt;
        }
        constexpr s64 ShortMin = std::numeric_limits<s8>::min();
        constexpr s64 ShortMax = std::numeric_limits<s8>::max();
        (void)ShortMin;
        (void)ShortMax;

        for (size_t hi = 0; hi < n; ++hi) {
            const auto& h_start = function.instructions[hi];
            if (static_cast<s64>(h_start.address) < min_host) continue;
            if (static_cast<s64>(h_start.address) > max_host) break;

            Span host{.patch_start = h_start.address, .continuation = h_start.address};
            for (size_t hj = hi; hj < n && host.patch_size < NearJumpSize * 2; ++hj) {
                const auto& hd = function.instructions[hj];
                const uintptr_t hd_end = hd.address + hd.instruction.length;
                if (hd.address != host.continuation) {
                    host.instructions.clear();
                    break;
                }
                if (hj != hi && function.HasBranchTarget(hd.address)) {
                    host.instructions.clear();
                    break;
                }
                if (overlaps_reserved(hd.address, hd_end) || extra_overlaps(hd.address, hd_end) ||
                    IsControlFlowTerminator(hd.instruction) || IsHostPatchReservedInstruction(hd)) {
                    host.instructions.clear();
                    break;
                }
                host.instructions.push_back(&hd);
                host.patch_size += hd.instruction.length;
                host.continuation += hd.instruction.length;
                if (host.patch_size < NearJumpSize * 2 &&
                    hd.instruction.meta.category == ZYDIS_CATEGORY_COND_BR) {
                    host.instructions.clear();
                    break;
                }
            }
            if (!host.instructions.empty() && host.patch_size >= NearJumpSize * 2) {
                return host;
            }
        }
        return std::nullopt;
    };

    auto try_find_relay_host = [&](const Span& short_span,
                                   const std::optional<Span>& extra_excluded =
                                       std::nullopt) -> std::optional<Span> {
        constexpr s64 ShortMin = std::numeric_limits<s8>::min();
        constexpr s64 ShortMax = std::numeric_limits<s8>::max();
        const s64 min_host =
            static_cast<s64>(short_span.patch_start) + ShortJumpSize - NearJumpSize + ShortMin;
        const s64 max_host =
            static_cast<s64>(short_span.patch_start) + ShortJumpSize - NearJumpSize + ShortMax;
        return try_find_relay_host_in_range(
            min_host, max_host, [&extra_excluded](uintptr_t s, uintptr_t e) -> bool {
                return extra_excluded.has_value() && s < extra_excluded->continuation &&
                       extra_excluded->patch_start < e;
            });
    };

    std::vector<PlannedExit> planned_exits;
    planned_exits.reserve(exit_indices.size());

    if (monolithic_post_prologue) {
        for (auto& es : mono_exit_spans) {
            if (overlaps_reserved(es.patch_start, es.continuation)) {
                out_reason = FrameTransformRejectReason::SpanOverlapOrTooSmall;
                return false;
            }
            reserved_ranges.emplace_back(es.patch_start, es.continuation);
            PlannedExit pe{.span = std::move(es)};
            if (pe.span.patch_size < NearJumpSize) {
                pe.relay_host = try_find_relay_host(pe.span);
                if (!pe.relay_host) {
                    out_reason = FrameTransformRejectReason::SpanOverlapOrTooSmall;
                    return false;
                }
                reserved_ranges.emplace_back(pe.relay_host->patch_start,
                                             pe.relay_host->continuation);
            }
            planned_exits.push_back(std::move(pe));
        }
    } else {
        for (const size_t exit_idx : exit_indices) {
        const auto& exit_dec = function.instructions[exit_idx];
        if (overlaps_reserved(exit_dec.address, exit_dec.address + exit_dec.instruction.length)) {
            out_reason = FrameTransformRejectReason::SpanOverlapOrTooSmall;
            return false;
        }

        auto collect_exit_backward = [&](bool allow_skip_ret_target,
                                         bool allow_cond_br) -> Span {
            Span s{
                .instructions = {&exit_dec},
                .patch_start = exit_dec.address,
                .continuation = exit_dec.address + exit_dec.instruction.length,
                .patch_size = exit_dec.instruction.length,
            };
            size_t cur_idx = exit_idx;
            while (s.patch_size < NearJumpSize && cur_idx > 0) {
                if (!(allow_skip_ret_target && cur_idx == exit_idx) &&
                    function.HasBranchTarget(s.patch_start)) {
                    break;
                }
                const size_t prev_idx = cur_idx - 1;
                const auto& prev = function.instructions[prev_idx];
                if (prev.address + prev.instruction.length != s.patch_start ||
                    overlaps_reserved(prev.address, prev.address + prev.instruction.length) ||
                    IsControlFlowTerminator(prev.instruction) ||
                    IsHostPatchReservedInstruction(prev) ||
                    (!allow_cond_br && prev.instruction.meta.category == ZYDIS_CATEGORY_COND_BR)) {
                    break;
                }
                s.instructions.insert(s.instructions.begin(), &prev);
                s.patch_start = prev.address;
                s.patch_size += prev.instruction.length;
                cur_idx = prev_idx;
            }
            return s;
        };

        Span exit_span = collect_exit_backward(false, false);
        std::vector<IncomingRedirect> redirects;
        std::optional<Span> ret_relay_host;

        if (exit_span.patch_size < ShortJumpSize &&
            exit_dec.instruction.meta.category == ZYDIS_CATEGORY_RET &&
            function.HasBranchTarget(exit_dec.address)) {
            // Redirect incoming rel32 (directly) and rel8 (via relay host) branches to
            // ret_trampoline, freeing backward sweep across `ret` (and `COND_BR`).
            bool can_redirect_all = true;
            std::vector<IncomingRedirect> candidate_redirects;
            for (const auto& inst : function.instructions) {
                const auto cat = inst.instruction.meta.category;
                if (cat != ZYDIS_CATEGORY_COND_BR && cat != ZYDIS_CATEGORY_UNCOND_BR) {
                    continue;
                }
                if (GetRelativeTarget(inst) != exit_dec.address) {
                    continue;
                }
                const u8 imm_size = inst.instruction.raw.imm[0].size;
                const u8 imm_off = inst.instruction.raw.imm[0].offset;
                const bool valid_rel32 =
                    imm_size == 32 && static_cast<size_t>(imm_off) + 4 <= inst.instruction.length;
                const bool valid_rel8 =
                    imm_size == 8 && static_cast<size_t>(imm_off) + 1 <= inst.instruction.length;
                if (overlaps_reserved(inst.address, inst.address + inst.instruction.length) ||
                    !inst.instruction.raw.imm[0].is_relative || (!valid_rel32 && !valid_rel8)) {
                    can_redirect_all = false;
                    break;
                }
                candidate_redirects.push_back(IncomingRedirect{
                    .inst_addr = inst.address,
                    .imm_offset = imm_off,
                    .inst_len = inst.instruction.length,
                    .is_rel8 = valid_rel8,
                });
            }
            if (can_redirect_all && !candidate_redirects.empty()) {
                Span widened = collect_exit_backward(true, true);
                bool overlaps_redirect = std::ranges::any_of(
                    candidate_redirects, [&widened](const IncomingRedirect& r) {
                        return r.inst_addr < widened.continuation &&
                               widened.patch_start < r.inst_addr + r.inst_len;
                    });
                if (!overlaps_redirect && widened.patch_size >= ShortJumpSize) {
                    std::optional<Span> candidate_ret_relay;
                    bool rel8_ok = true;
                    s64 min_host = std::numeric_limits<s64>::min();
                    s64 max_host = std::numeric_limits<s64>::max();
                    bool has_rel8 = false;
                    constexpr s64 ShortMin = std::numeric_limits<s8>::min();
                    constexpr s64 ShortMax = std::numeric_limits<s8>::max();
                    for (const auto& r : candidate_redirects) {
                        if (!r.is_rel8) continue;
                        has_rel8 = true;
                        const s64 end_addr = static_cast<s64>(r.inst_addr + r.inst_len);
                        min_host = std::max<s64>(
                            min_host, end_addr - static_cast<s64>(NearJumpSize) + ShortMin);
                        max_host = std::min<s64>(
                            max_host, end_addr - static_cast<s64>(NearJumpSize) + ShortMax);
                    }
                    if (has_rel8) {
                        candidate_ret_relay = try_find_relay_host_in_range(
                            min_host, max_host,
                            [&widened, &candidate_redirects](uintptr_t s, uintptr_t e) -> bool {
                                if (s < widened.continuation && widened.patch_start < e) {
                                    return true;
                                }
                                return std::ranges::any_of(
                                    candidate_redirects, [s, e](const IncomingRedirect& r) {
                                        return s < r.inst_addr + r.inst_len && r.inst_addr < e;
                                    });
                            });
                        rel8_ok = candidate_ret_relay.has_value();
                    }
                    if (rel8_ok) {
                        exit_span = std::move(widened);
                        redirects = std::move(candidate_redirects);
                        ret_relay_host = std::move(candidate_ret_relay);
                    }
                }
            }
        }

        if (exit_span.patch_size < ShortJumpSize) {
            out_reason = FrameTransformRejectReason::SpanOverlapOrTooSmall;
            return false;
        }

        reserved_ranges.emplace_back(exit_span.patch_start, exit_span.continuation);
        for (const auto& r : redirects) {
            non_overwrite_protected.emplace_back(r.inst_addr, r.inst_addr + r.inst_len);
        }
        if (ret_relay_host) {
            reserved_ranges.emplace_back(ret_relay_host->patch_start,
                                         ret_relay_host->continuation);
        }

        PlannedExit pe{
            .span = std::move(exit_span),
            .ret_relay_host = std::move(ret_relay_host),
            .redirects = std::move(redirects),
        };
        if (pe.span.patch_size < NearJumpSize) {
            pe.relay_host = try_find_relay_host(pe.span);
            if (!pe.relay_host) {
                out_reason = FrameTransformRejectReason::SpanOverlapOrTooSmall;
                return false;
            }
            reserved_ranges.emplace_back(pe.relay_host->patch_start, pe.relay_host->continuation);
        }
            planned_exits.push_back(std::move(pe));
        }
    }

    // Plan relocation spans for any remaining out-of-place [rsp + disp] sites not inside entry/exit.
    struct PlannedOopSpan {
        Span span;
        std::optional<Span> relay_host;
        size_t tramp_offset{};
        size_t host_tramp_offset{};
    };
    std::vector<PlannedOopSpan> planned_oop_spans;
    for (const auto& oop : oop_patches) {
        const uintptr_t site = oop.instruction_addr;
        if (overlaps_reserved(site, site + 1)) {
            continue;
        }
        const size_t site_idx = function.LowerBoundInstruction(site);
        ASSERT(site_idx != DecodedFunction::npos);
        const auto& site_dec = function.instructions[site_idx];

        std::optional<Span> selected;
        // Try forward >= NearJumpSize
        {
            Span fwd{.patch_start = site, .continuation = site};
            for (size_t idx = site_idx; idx < n && fwd.patch_size < NearJumpSize; ++idx) {
                const auto& dec = function.instructions[idx];
                if (dec.address != fwd.continuation ||
                    (idx != site_idx && function.HasBranchTarget(dec.address)) ||
                    overlaps_reserved(dec.address, dec.address + dec.instruction.length) ||
                    dec.instruction.meta.category == ZYDIS_CATEGORY_COND_BR ||
                    IsHostPatchReservedInstruction(dec)) {
                    fwd.instructions.clear();
                    break;
                }
                fwd.instructions.push_back(&dec);
                fwd.patch_size += dec.instruction.length;
                fwd.continuation += dec.instruction.length;
                if (fwd.patch_size < NearJumpSize && IsControlFlowTerminator(dec.instruction)) {
                    fwd.instructions.clear();
                    break;
                }
            }
            if (!fwd.instructions.empty() && fwd.patch_size >= NearJumpSize) {
                selected = std::move(fwd);
            }
        }
        // Try backward >= NearJumpSize
        if (!selected) {
            Span bwd{
                .instructions = {&site_dec},
                .patch_start = site,
                .continuation = site + site_dec.instruction.length,
                .patch_size = site_dec.instruction.length,
            };
            size_t cur = site_idx;
            while (bwd.patch_size < NearJumpSize && cur > 0) {
                if (function.HasBranchTarget(bwd.patch_start)) {
                    break;
                }
                const size_t prev_idx = cur - 1;
                const auto& prev = function.instructions[prev_idx];
                if (prev.address + prev.instruction.length != bwd.patch_start ||
                    overlaps_reserved(prev.address, prev.address + prev.instruction.length) ||
                    IsControlFlowTerminator(prev.instruction) ||
                    IsHostPatchReservedInstruction(prev) ||
                    prev.instruction.meta.category == ZYDIS_CATEGORY_COND_BR) {
                    break;
                }
                bwd.instructions.insert(bwd.instructions.begin(), &prev);
                bwd.patch_start = prev.address;
                bwd.patch_size += prev.instruction.length;
                cur = prev_idx;
            }
            if (bwd.patch_size >= NearJumpSize) {
                selected = std::move(bwd);
            }
        }

        if (selected) {
            reserved_ranges.emplace_back(selected->patch_start, selected->continuation);
            planned_oop_spans.push_back(PlannedOopSpan{.span = std::move(*selected)});
        } else if (site_dec.instruction.length >= ShortJumpSize) {
            Span short_span{
                .instructions = {&site_dec},
                .patch_start = site,
                .continuation = site + site_dec.instruction.length,
                .patch_size = site_dec.instruction.length,
            };
            reserved_ranges.emplace_back(short_span.patch_start, short_span.continuation);
            auto relay = try_find_relay_host(short_span);
            if (!relay) {
                out_reason = FrameTransformRejectReason::SpanOverlapOrTooSmall;
                return false;
            }
            reserved_ranges.emplace_back(relay->patch_start, relay->continuation);
            planned_oop_spans.push_back(
                PlannedOopSpan{.span = std::move(short_span), .relay_host = std::move(relay)});
        } else {
            out_reason = FrameTransformRejectReason::SpanOverlapOrTooSmall;
            return false;
        }
    }

    auto find_disp_patch = [&disp_patches](uintptr_t addr) -> const FrameDispPatch* {
        for (const auto& p : disp_patches) {
            if (p.instruction_addr == addr) return &p;
        }
        return nullptr;
    };
    auto find_oop_patch = [&oop_patches](uintptr_t addr) -> const FrameOutOfPlacePatch* {
        for (const auto& p : oop_patches) {
            if (p.instruction_addr == addr) return &p;
        }
        return nullptr;
    };

    // 4. Emit all trampolines first (atomic rollback if anything fails).
    const size_t tramp_rollback = module->trampoline_gen.getSize();
    if (module->trampoline_exhausted) {
        out_reason = FrameTransformRejectReason::TrampolineFailed;
        return false;
    }

    size_t entry_tramp_offset{};
    try {
        entry_tramp_offset = module->trampoline_gen.getSize();
        if (!monolithic_post_prologue) {
            module->trampoline_gen.sub(rsp, static_cast<int>(entry_pad));
        }
        for (const auto* dec : entry_span.instructions) {
            if (!EncodeRelocatedWithDispShift(*dec, decoder, find_disp_patch(dec->address),
                                              find_oop_patch(dec->address),
                                              module->trampoline_gen)) {
                module->trampoline_gen.setSize(tramp_rollback);
                out_reason = FrameTransformRejectReason::TrampolineFailed;
                return false;
            }
        }
        if (monolithic_post_prologue) {
            module->trampoline_gen.sub(rsp, static_cast<int>(entry_pad));
        }
        module->trampoline_gen.jmp(reinterpret_cast<void*>(entry_span.continuation));

        auto emit_span_trampoline = [&](const Span& span, size_t& out_offset) -> bool {
            out_offset = module->trampoline_gen.getSize();
            for (const auto* dec : span.instructions) {
                if (!EncodeRelocatedWithDispShift(*dec, decoder, find_disp_patch(dec->address),
                                                  find_oop_patch(dec->address),
                                                  module->trampoline_gen)) {
                    module->trampoline_gen.setSize(tramp_rollback);
                    out_reason = FrameTransformRejectReason::TrampolineFailed;
                    return false;
                }
            }
            module->trampoline_gen.jmp(reinterpret_cast<void*>(span.continuation));
            return true;
        };

        for (auto& pe : planned_exits) {
            pe.exit_trampoline_offset = module->trampoline_gen.getSize();
            if (monolithic_post_prologue) {
                module->trampoline_gen.add(rsp, static_cast<int>(entry_pad));
                for (const auto* dec : pe.span.instructions) {
                    if (dec->instruction.meta.category == ZYDIS_CATEGORY_RET ||
                        dec->instruction.meta.category == ZYDIS_CATEGORY_UNCOND_BR) {
                        break;
                    }
                    if (!EncodeRelocatedWithDispShift(*dec, decoder, find_disp_patch(dec->address),
                                                      find_oop_patch(dec->address),
                                                      module->trampoline_gen)) {
                        module->trampoline_gen.setSize(tramp_rollback);
                        out_reason = FrameTransformRejectReason::TrampolineFailed;
                        return false;
                    }
                }
                pe.ret_trampoline_offset = pe.exit_trampoline_offset;
                const auto* exit_dec = pe.span.instructions.back();
                if (exit_dec->instruction.meta.category == ZYDIS_CATEGORY_RET) {
                    module->trampoline_gen.ret();
                } else {
                    const uintptr_t tail_target = GetRelativeTarget(*exit_dec);
                    module->trampoline_gen.jmp(reinterpret_cast<void*>(tail_target));
                }
            } else {
                const size_t pre_exit_count = pe.span.instructions.size() - 1;
                for (size_t i = 0; i < pre_exit_count; ++i) {
                    const auto* dec = pe.span.instructions[i];
                    if (!EncodeRelocatedWithDispShift(*dec, decoder, find_disp_patch(dec->address),
                                                      find_oop_patch(dec->address),
                                                      module->trampoline_gen)) {
                        module->trampoline_gen.setSize(tramp_rollback);
                        out_reason = FrameTransformRejectReason::TrampolineFailed;
                        return false;
                    }
                }
                pe.ret_trampoline_offset = module->trampoline_gen.getSize();
                const auto* exit_dec = pe.span.instructions.back();
                module->trampoline_gen.add(rsp, static_cast<int>(entry_pad));
                if (exit_dec->instruction.meta.category == ZYDIS_CATEGORY_RET) {
                    module->trampoline_gen.ret();
                } else {
                    const uintptr_t tail_target = GetRelativeTarget(*exit_dec);
                    module->trampoline_gen.jmp(reinterpret_cast<void*>(tail_target));
                }
            }

            // Ensure incoming rel32 redirects fit signed 32-bit reach from `.text`.
            const uintptr_t ret_tramp_addr =
                reinterpret_cast<uintptr_t>(module->trampoline_gen.getCode() +
                                            pe.ret_trampoline_offset);
            for (const auto& r : pe.redirects) {
                if (r.is_rel8) {
                    continue;
                }
                const s64 delta = static_cast<s64>(ret_tramp_addr) -
                                  static_cast<s64>(r.inst_addr + r.inst_len);
                if (delta < std::numeric_limits<s32>::min() ||
                    delta > std::numeric_limits<s32>::max()) {
                    module->trampoline_gen.setSize(tramp_rollback);
                    out_reason = FrameTransformRejectReason::TrampolineFailed;
                    return false;
                }
            }

            if (pe.relay_host && !emit_span_trampoline(*pe.relay_host, pe.host_trampoline_offset)) {
                return false;
            }
            if (pe.ret_relay_host &&
                !emit_span_trampoline(*pe.ret_relay_host, pe.ret_host_trampoline_offset)) {
                return false;
            }
        }

        for (auto& po : planned_oop_spans) {
            if (!emit_span_trampoline(po.span, po.tramp_offset)) {
                return false;
            }
            if (po.relay_host && !emit_span_trampoline(*po.relay_host, po.host_tramp_offset)) {
                return false;
            }
        }
    } catch (const Xbyak::Error& error) {
        module->trampoline_gen.setSize(tramp_rollback);
        HandleTrampolineError(module, error);
        out_reason = FrameTransformRejectReason::TrampolineFailed;
        return false;
    }

    // 5. Commit phase: in-place disp patches, rel32 redirects, entry/exit/oop jumps.
    for (const auto& patch : disp_patches) {
        if (!overlaps_any(reserved_ranges, patch.instruction_addr, patch.instruction_addr + 1)) {
            ApplyDispPatchToBytes(reinterpret_cast<u8*>(patch.instruction_addr), patch);
        }
    }

    auto& patch_gen = module->patch_gen;
    const auto* tramp_base = module->trampoline_gen.getCode();

    auto commit_span_jump = [&](const Span& span, const std::optional<Span>& relay_host,
                                const u8* target_tramp, const u8* host_tramp) {
        if (!relay_host) {
            patch_gen.reset();
            patch_gen.setSize(span.patch_start - reinterpret_cast<uintptr_t>(patch_gen.getCode()));
            patch_gen.jmp(target_tramp, Xbyak::CodeGenerator::LabelType::T_NEAR);
            patch_gen.nop(span.patch_size - NearJumpSize);
        } else {
            const uintptr_t relay_addr = relay_host->patch_start + NearJumpSize;
            patch_gen.reset();
            patch_gen.setSize(relay_host->patch_start -
                              reinterpret_cast<uintptr_t>(patch_gen.getCode()));
            patch_gen.jmp(host_tramp, Xbyak::CodeGenerator::LabelType::T_NEAR);
            patch_gen.jmp(target_tramp, Xbyak::CodeGenerator::LabelType::T_NEAR);
            patch_gen.nop(relay_host->patch_size - NearJumpSize * 2);

            patch_gen.reset();
            patch_gen.setSize(span.patch_start - reinterpret_cast<uintptr_t>(patch_gen.getCode()));
            patch_gen.jmp(reinterpret_cast<void*>(relay_addr),
                          Xbyak::CodeGenerator::LabelType::T_SHORT);
            patch_gen.nop(span.patch_size - ShortJumpSize);
        }
    };

    patch_gen.reset();
    patch_gen.setSize(entry_span.patch_start - reinterpret_cast<uintptr_t>(patch_gen.getCode()));
    patch_gen.jmp(tramp_base + entry_tramp_offset, Xbyak::CodeGenerator::LabelType::T_NEAR);
    patch_gen.nop(entry_span.patch_size - NearJumpSize);

    for (const auto& pe : planned_exits) {
        const u8* ret_tramp_ptr = tramp_base + pe.ret_trampoline_offset;
        const uintptr_t ret_tramp_addr = reinterpret_cast<uintptr_t>(ret_tramp_ptr);
        uintptr_t ret_relay_addr = 0;
        if (pe.ret_relay_host) {
            ret_relay_addr = pe.ret_relay_host->patch_start + NearJumpSize;
            patch_gen.reset();
            patch_gen.setSize(pe.ret_relay_host->patch_start -
                              reinterpret_cast<uintptr_t>(patch_gen.getCode()));
            patch_gen.jmp(tramp_base + pe.ret_host_trampoline_offset,
                          Xbyak::CodeGenerator::LabelType::T_NEAR);
            patch_gen.jmp(ret_tramp_ptr, Xbyak::CodeGenerator::LabelType::T_NEAR);
            patch_gen.nop(pe.ret_relay_host->patch_size - NearJumpSize * 2);
        }
        for (const auto& r : pe.redirects) {
            if (r.is_rel8) {
                const s8 new_rel8 = static_cast<s8>(
                    static_cast<s64>(ret_relay_addr) - static_cast<s64>(r.inst_addr + r.inst_len));
                std::memcpy(reinterpret_cast<u8*>(r.inst_addr) + r.imm_offset, &new_rel8,
                            sizeof(new_rel8));
            } else {
                const s32 new_rel32 = static_cast<s32>(
                    static_cast<s64>(ret_tramp_addr) - static_cast<s64>(r.inst_addr + r.inst_len));
                std::memcpy(reinterpret_cast<u8*>(r.inst_addr) + r.imm_offset, &new_rel32,
                            sizeof(new_rel32));
            }
        }
        commit_span_jump(pe.span, pe.relay_host, tramp_base + pe.exit_trampoline_offset,
                         tramp_base + pe.host_trampoline_offset);
    }

    for (const auto& po : planned_oop_spans) {
        commit_span_jump(po.span, po.relay_host, tramp_base + po.tramp_offset,
                         tramp_base + po.host_tramp_offset);
    }

    // 6. Static self-check: verify no remaining unpatched [rsp - disp] in the function body.
    for (const auto& dec : function.instructions) {
        if (overlaps_any(reserved_ranges, dec.address, dec.address + dec.instruction.length)) {
            continue;
        }
        DecodedCodeInstruction check{};
        if (!DecodeCodeInstructionFromBytes(decoder, reinterpret_cast<const void*>(dec.address),
                                            dec.instruction.length, dec.address, check) ||
            check.has_red_zone_operand) {
            fprintf(stderr,
                    "[RedZone AOT] Frame self-check failed at 0x%llx in function 0x%llx\n",
                    static_cast<unsigned long long>(dec.address),
                    static_cast<unsigned long long>(function.start));
        }
    }

    out_reason = FrameTransformRejectReason::Ok;
    return true;
}

} // namespace

/// Applies the CPU patches to every function of the segment. If red_zone_protection is true,
/// the red-zone accesses of those functions are protected as well. If covered_ranges is not
/// null, it receives the sorted address ranges of the decoded instructions.
static RedZonePatchResult PatchSegmentStatically(u64 segment_addr, u64 segment_size,
                                                 std::span<const uintptr_t> function_starts,
                                                 bool red_zone_protection,
                                                 bool enable_frame_transform,
                                                 AddressRanges* covered_ranges,
                                                 FramePlanStats* out_frame_stats = nullptr) {
    RedZonePatchResult result{};
    auto* module = GetContainingModule(reinterpret_cast<void*>(segment_addr));
    if (module == nullptr || function_starts.empty()) {
        return result;
    }

    const uintptr_t segment_end = segment_addr + segment_size;
    const uintptr_t image_start = reinterpret_cast<uintptr_t>(module->start);
    const uintptr_t image_end = reinterpret_cast<uintptr_t>(module->end);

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

    // Phase 1: Parallel fast pre-scan + full CFG decode for red-zone functions.
    struct IndexedFunction {
        size_t function_index{};
        DecodedFunction function;
    };
    unsigned int num_threads = std::thread::hardware_concurrency();
    if (num_threads == 0) {
        num_threads = 4;
    }
    num_threads = std::min<unsigned int>(num_threads, 16);
    if (starts.size() < 256) {
        num_threads = 1;
    }

    std::vector<std::vector<IndexedFunction>> thread_functions(num_threads);
    std::vector<std::vector<uintptr_t>> thread_ext_targets(num_threads);
    std::vector<RedZonePatchResult> thread_stats(num_threads);
    std::atomic<size_t> next_index{0};
    const bool need_all_decoded = (covered_ranges != nullptr);

    auto worker_fn = [&](unsigned int tid) {
        WorkerWorkspace ws;
        auto& out_funcs = thread_functions[tid];
        auto& out_ext = thread_ext_targets[tid];
        auto& stats = thread_stats[tid];

        constexpr size_t ChunkSize = 32;
        while (true) {
            const size_t chunk_start = next_index.fetch_add(ChunkSize, std::memory_order_relaxed);
            if (chunk_start >= starts.size()) {
                break;
            }
            const size_t chunk_end = std::min(chunk_start + ChunkSize, starts.size());
            for (size_t fi = chunk_start; fi < chunk_end; ++fi) {
                const uintptr_t function_start = starts[fi];
                const uintptr_t function_end =
                    fi + 1 < starts.size() ? starts[fi + 1] : segment_end;
                if (function_end <= function_start) {
                    continue;
                }

                ++stats.function_count;
                u64 quick_inst_count = 0;
                if (!need_all_decoded &&
                    !QuickScanFunction(function_start, function_end, segment_addr, segment_end,
                                       ws, out_ext, quick_inst_count)) {
                    stats.instruction_count += quick_inst_count;
                    continue;
                }

                auto function = DecodeFunction(function_start, function_end, segment_addr,
                                               segment_end, image_start, image_end, ws, out_ext);
                stats.instruction_count += function.instructions.size();
                if (red_zone_protection && function.uses_red_zone) {
                    AnalyzeRedZoneLiveness(function, ws);
                    out_funcs.push_back(IndexedFunction{fi, std::move(function)});
                } else if (need_all_decoded) {
                    out_funcs.push_back(IndexedFunction{fi, std::move(function)});
                }
            }
        }
    };

    if (num_threads == 1) {
        worker_fn(0);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(num_threads);
        for (unsigned int t = 0; t < num_threads; ++t) {
            threads.emplace_back(worker_fn, t);
        }
        for (auto& th : threads) {
            th.join();
        }
    }

    std::vector<IndexedFunction> kept_functions;
    std::vector<uintptr_t> external_targets;
    for (unsigned int t = 0; t < num_threads; ++t) {
        result += thread_stats[t];
        for (auto& fn : thread_functions[t]) {
            kept_functions.push_back(std::move(fn));
        }
        external_targets.insert(external_targets.end(), thread_ext_targets[t].begin(),
                                thread_ext_targets[t].end());
    }
    std::ranges::sort(kept_functions, [](const IndexedFunction& a, const IndexedFunction& b) {
        return a.function_index < b.function_index;
    });
    std::ranges::sort(external_targets);
    external_targets.erase(std::ranges::unique(external_targets).begin(), external_targets.end());

    // Phase 2: Sequential patching (deterministic order, owns module->patch_gen & trampoline_gen).
    std::unique_lock lock{module->mutex};
    const ZydisDecoder* decoder = Common::Decoder::Instance()->raw();
    FramePlanStats frame_stats{};

    for (auto& entry : kept_functions) {
        auto& function = entry.function;
        const uintptr_t function_end = function.end;

        if (covered_ranges != nullptr) {
            for (const auto& decoded : function.instructions) {
                const uintptr_t address = decoded.address;
                const uintptr_t end = address + decoded.instruction.length;
                if (!covered_ranges->empty() && address <= covered_ranges->back().second) {
                    covered_ranges->back().second = std::max(covered_ranges->back().second, end);
                } else {
                    covered_ranges->emplace_back(address, end);
                }
            }
        }

        if (!red_zone_protection || !function.uses_red_zone) {
            continue;
        }
        ++result.red_zone_function_count;
        result.indirect_red_zone_function_count += function.has_indirect_branch;

        if (enable_frame_transform) {
            FrameTransformRejectReason reason{};
            if (TryApplyFrameLevelTransform(function, module, decoder, external_targets, reason)) {
                ++result.frame_transformed_function_count;
                ++frame_stats.applied;
                continue;
            }
            switch (reason) {
            case FrameTransformRejectReason::NotEligible: ++frame_stats.reject_not_eligible; break;
            case FrameTransformRejectReason::ExternalEntry: ++frame_stats.reject_ext_entry; break;
            case FrameTransformRejectReason::CallOrBadRsp: ++frame_stats.reject_call_or_rsp; break;
            case FrameTransformRejectReason::DispSizeChanged: ++frame_stats.reject_disp_size; break;
            case FrameTransformRejectReason::CfgRspConflict: ++frame_stats.reject_cfg_rsp; break;
            case FrameTransformRejectReason::SpanOverlapOrTooSmall: ++frame_stats.reject_span; break;
            case FrameTransformRejectReason::TrampolineFailed: ++frame_stats.reject_trampoline; break;
            case FrameTransformRejectReason::Ok: break;
            }
        }

        std::map<uintptr_t, InstructionRewrite> rewrite_sites;

        // Per-instruction fallback pass (with .rodata jump tables and indirect jmp protection).
        for (auto& decoded : function.instructions) {
            const uintptr_t address = decoded.address;
            const PatchInfo* matching_patch = FindMatchingPatch(decoded);
            const auto [patched, _] = TryPatch(reinterpret_cast<u8*>(address), module);
            result.inplace_cpu_patch_instruction_count += patched;
            if (IsInPlaceMemoryPatch(decoded.instruction.mnemonic)) {
                const RedZoneMask red_zone_live = decoded.red_zone_live;
                decoded = DecodeCodeInstruction(address, function_end, decoder);
                decoded.red_zone_live = red_zone_live;
            } else if (patched) {
                decoded = DecodeCodeInstruction(address, function_end, decoder);
                decoded.accesses_memory = false;
            } else if (matching_patch != nullptr && matching_patch->trampoline) {
                rewrite_sites.emplace(address, InstructionRewrite{.cpu_patch = matching_patch});
                ++result.cpu_patch_instruction_count;
            }
        }

        for (const auto& decoded : function.instructions) {
            const uintptr_t address = decoded.address;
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
            if (decoded.instruction.mnemonic == ZYDIS_MNEMONIC_JMP &&
                decoded.operands[0].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                decoded.operands[0].size == sizeof(uintptr_t) * CHAR_BIT &&
                !IsStackPointerRegister(decoded.operands[0].mem.base) &&
                !IsStackPointerRegister(decoded.operands[0].mem.index)) {
                rewrite_sites[address] = {
                    .protect_red_zone = true,
                    .protected_indirect_jump = true,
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
                bool terminated = false;
                for (const auto* decoded : span.instructions) {
                    const auto rewrite = rewrite_sites.find(decoded->address);
                    const bool protected_indirect_call =
                        rewrite != rewrite_sites.end() && rewrite->second.protected_indirect_call;
                    const bool protected_indirect_jump =
                        rewrite != rewrite_sites.end() && rewrite->second.protected_indirect_jump;
                    const bool protect_red_zone = rewrite != rewrite_sites.end() &&
                                                  rewrite->second.protect_red_zone &&
                                                  !protected_indirect_call &&
                                                  !protected_indirect_jump;
                    if (protect_red_zone) {
                        module->trampoline_gen.lea(rsp, ptr[rsp - GuestRedZoneSize]);
                    }
                    if (protected_indirect_call) {
                        if (!GenerateProtectedIndirectBranch(*decoded, module->trampoline_gen, true)) {
                            module->trampoline_gen.setSize(trampoline_offset);
                            return std::nullopt;
                        }
                    } else if (protected_indirect_jump) {
                        if (!GenerateProtectedIndirectBranch(*decoded, module->trampoline_gen, false)) {
                            module->trampoline_gen.setSize(trampoline_offset);
                            return std::nullopt;
                        }
                        terminated = true;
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
                if (!terminated) {
                    module->trampoline_gen.jmp(reinterpret_cast<void*>(span.continuation));
                }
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
                    const auto* decoded = function.FindInstruction(span.continuation);
                    if (decoded == nullptr ||
                        (span.continuation != site &&
                         function.HasBranchTarget(span.continuation))) {
                        return std::nullopt;
                    }

                    span.instructions.push_back(decoded);
                    span.patch_size += decoded->instruction.length;
                    span.continuation += decoded->instruction.length;
                    if (IsHostPatchReservedInstruction(*decoded)) {
                        return std::nullopt;
                    }
                    if (span.patch_size < NearJumpSize &&
                        IsControlFlowTerminator(decoded->instruction)) {
                        return std::nullopt;
                    }
                }
                return span;
            };

            const auto collect_backward_span = [&]() -> std::optional<RelocationSpan> {
                const size_t site_idx = function.LowerBoundInstruction(site);
                ASSERT(site_idx != DecodedFunction::npos);
                const auto& site_dec = function.instructions[site_idx];
                RelocationSpan span{
                    .instructions = {&site_dec},
                    .patch_start = site,
                    .continuation = site + site_dec.instruction.length,
                    .patch_size = site_dec.instruction.length,
                };

                size_t cur_idx = site_idx;
                while (span.patch_size < NearJumpSize) {
                    if (cur_idx == 0 || function.HasBranchTarget(span.patch_start)) {
                        return std::nullopt;
                    }

                    const size_t prev_idx = cur_idx - 1;
                    const auto& decoded = function.instructions[prev_idx];
                    if (decoded.address + decoded.instruction.length != span.patch_start ||
                        decoded.address < covered_until ||
                        IsControlFlowTerminator(decoded.instruction) ||
                        IsHostPatchReservedInstruction(decoded)) {
                        return std::nullopt;
                    }

                    span.instructions.insert(span.instructions.begin(), &decoded);
                    span.patch_start = decoded.address;
                    span.patch_size += decoded.instruction.length;
                    cur_idx = prev_idx;
                }
                return span;
            };

            std::optional<RelocationSpan> selected_span;
            std::optional<size_t> trampoline_offset;
            const auto* site_instruction = function.FindInstruction(site);
            ASSERT(site_instruction != nullptr);
            const bool can_relocate_neighbors = !function.has_indirect_branch;
            if (can_relocate_neighbors || site_instruction->instruction.length >= NearJumpSize) {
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

            const auto* site_instruction = function.FindInstruction(site);
            ASSERT(site_instruction != nullptr);
            if (function.has_indirect_branch ||
                site_instruction->instruction.length < ShortJumpSize) {
                record_unsupported(site);
                continue;
            }

            const RelocationSpan site_span{
                .instructions = {site_instruction},
                .patch_start = site,
                .continuation = site + site_instruction->instruction.length,
                .patch_size = site_instruction->instruction.length,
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
                std::pair<std::optional<RelocationSpan>, std::optional<size_t>> host_result;
                const s64 minimum_host = static_cast<s64>(short_jump_address) +
                                         static_cast<s64>(ShortJumpSize) -
                                         static_cast<s64>(NearJumpSize) + ShortJumpMin;
                const s64 maximum_host = static_cast<s64>(short_jump_address) +
                                         static_cast<s64>(ShortJumpSize) -
                                         static_cast<s64>(NearJumpSize) + ShortJumpMax;

                const uintptr_t min_addr = static_cast<uintptr_t>(std::max<s64>(minimum_host, 0));
                auto cand_it = std::lower_bound(
                    function.instructions.begin(), function.instructions.end(), min_addr,
                    [](const DecodedCodeInstruction& inst, uintptr_t v) {
                        return inst.address < v;
                    });
                for (; cand_it != function.instructions.end() &&
                       static_cast<s64>(cand_it->address) <= maximum_host;
                     ++cand_it) {
                    RelocationSpan span{.patch_start = cand_it->address,
                                        .continuation = cand_it->address};
                    while (span.patch_size < NearJumpSize * 2) {
                        const auto* instruction = function.FindInstruction(span.continuation);
                        if (instruction == nullptr ||
                            (span.continuation != span.patch_start &&
                             function.HasBranchTarget(span.continuation))) {
                            span.instructions.clear();
                            break;
                        }
                        span.instructions.push_back(instruction);
                        span.patch_size += instruction->instruction.length;
                        span.continuation += instruction->instruction.length;
                        if (span.patch_size < NearJumpSize * 2 &&
                            IsControlFlowTerminator(instruction->instruction)) {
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
                    host_result.first = std::move(span);
                    host_result.second = offset;
                    break;
                }
                return host_result;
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
    if (out_frame_stats != nullptr) {
        *out_frame_stats = frame_stats;
    }
    return result;
}

static std::once_flag init_flag;
static void PatchesInit() {}
void RegisterPatchModule(void* module_ptr, u64 module_size, void* trampoline_area_ptr,
                         u64 trampoline_area_size) {
    std::call_once(init_flag, PatchesInit);

    const auto module_addr = reinterpret_cast<u64>(module_ptr);
    modules.emplace(std::piecewise_construct, std::forward_as_tuple(module_addr),
                    std::forward_as_tuple(static_cast<u8*>(module_ptr), module_size,
                                          static_cast<u8*>(trampoline_area_ptr),
                                          trampoline_area_size));
}

static size_t CollectSegmentFunctionStarts(const unsigned char* image, size_t image_size,
                                           uintptr_t seg_start, uintptr_t seg_end,
                                           std::vector<uintptr_t>& out_starts) {
    out_starts.clear();
    if (!image || image_size < 16) return 0;

    const uintptr_t image_end = reinterpret_cast<uintptr_t>(image + image_size);
    size_t matched_tables = 0;
    std::vector<uintptr_t> tmp_starts;

    for (size_t offset = 0; offset + 16 <= image_size; offset += 4) {
        if (image[offset] != 0x01 || image[offset + 1] != 0x1b ||
            image[offset + 2] != 0x03 || image[offset + 3] != 0x3b) {
            continue;
        }
        const uintptr_t hdr_start = reinterpret_cast<uintptr_t>(image + offset);
        Dwarf::EHHeaderInfo info{};
        if (!Dwarf::DecodeEHHdr(hdr_start, image_end, info) ||
            info.fde_count == 0 || info.fde_count >= 1000000) {
            continue;
        }
        if (!Dwarf::DecodeEHHdrTable(info, image_end, tmp_starts) || tmp_starts.empty()) {
            continue;
        }
        size_t in_seg = 0;
        for (const uintptr_t fn : tmp_starts) {
            if (fn >= seg_start && fn < seg_end) {
                ++in_seg;
            }
        }
        if (in_seg < std::min<size_t>(tmp_starts.size(), 4)) {
            continue;
        }
        printf("[RedZone AOT] Found .eh_frame_hdr at image +0x%llx (%zu functions registered, %zu in segment)\n",
               (unsigned long long)offset, tmp_starts.size(), in_seg);
        out_starts.insert(out_starts.end(), tmp_starts.begin(), tmp_starts.end());
        ++matched_tables;
    }
    return matched_tables;
}

#endif // _WIN32 || RC_REDZONE_HOST_TEST

extern "C" bool aot_patch_redzone_mode(unsigned char *image, size_t image_size,
                                        uint64_t text_vaddr, uint64_t text_size,
                                        unsigned char *tramp_buf, size_t tramp_cap,
                                        RcRedZoneMode mode) {
#if defined(_WIN32) || defined(RC_REDZONE_HOST_TEST)
    if (mode == RC_REDZONE_OFF) {
        return true;
    }
    if (!image || image_size == 0 || text_size == 0 || !tramp_buf || tramp_cap == 0) {
        fprintf(stderr, "[RedZone AOT] Invalid parameters\n");
        return false;
    }

    const uint64_t seg_start = reinterpret_cast<uint64_t>(image + text_vaddr);
    const uint64_t seg_end = seg_start + text_size;

    std::vector<uintptr_t> function_starts;
    if (CollectSegmentFunctionStarts(image, image_size, seg_start, seg_end, function_starts) == 0) {
        fprintf(stderr, "[RedZone AOT] No matching .eh_frame_hdr found for segment +0x%llx (size 0x%llx)\n",
                (unsigned long long)text_vaddr, (unsigned long long)text_size);
        return false;
    }

    if (GetContainingModule(image) == nullptr) {
        RegisterPatchModule(image, image_size, tramp_buf, tramp_cap);
    }

    const auto t0 = std::chrono::steady_clock::now();
    const bool enable_frame = (mode == RC_REDZONE_FRAME);
    FramePlanStats frame_stats{};
    RedZonePatchResult res = PatchSegmentStatically(
        seg_start, text_size, function_starts, true, enable_frame, nullptr, &frame_stats);
    const auto t1 = std::chrono::steady_clock::now();
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();

    auto* module = GetContainingModule(reinterpret_cast<void*>(seg_start));
    size_t tramp_used = module ? module->trampoline_gen.getSize() : 0;
    printf("[RedZone AOT] Static patching complete in %lld ms: %llu functions scanned "
           "(%llu red-zone, %llu frame-transformed), "
           "%llu / %llu fallback memory accesses protected (%llu short, %llu stack-dep, %llu control-flow, %llu unrelocatable), "
           "%zu / %zu bytes trampolines used.\n",
           static_cast<long long>(elapsed_ms),
           (unsigned long long)res.function_count,
           (unsigned long long)res.red_zone_function_count,
           (unsigned long long)res.frame_transformed_function_count,
           (unsigned long long)res.patched_memory_instruction_count,
           (unsigned long long)res.memory_instruction_count,
           (unsigned long long)res.short_memory_instruction_count,
           (unsigned long long)res.stack_dependent_memory_instruction_count,
           (unsigned long long)res.control_flow_memory_instruction_count,
           (unsigned long long)res.unrelocatable_memory_instruction_count,
           tramp_used, tramp_cap);
    if (enable_frame) {
        printf("[RedZone AOT] Frame transform breakdown: applied=%llu, "
               "rejected(not_eligible=%llu, ext_entry=%llu, call_or_rsp=%llu, disp_size=%llu, "
               "cfg_rsp=%llu, span=%llu, tramp=%llu)\n",
               (unsigned long long)frame_stats.applied,
               (unsigned long long)frame_stats.reject_not_eligible,
               (unsigned long long)frame_stats.reject_ext_entry,
               (unsigned long long)frame_stats.reject_call_or_rsp,
               (unsigned long long)frame_stats.reject_disp_size,
               (unsigned long long)frame_stats.reject_cfg_rsp,
               (unsigned long long)frame_stats.reject_span,
               (unsigned long long)frame_stats.reject_trampoline);
    }

    return true;
#else
    (void)image; (void)image_size; (void)text_vaddr; (void)text_size;
    (void)tramp_buf; (void)tramp_cap; (void)mode;
    return true;
#endif
}

extern "C" bool aot_patch_redzone(unsigned char *image, size_t image_size,
                                  uint64_t text_vaddr, uint64_t text_size,
                                  unsigned char *tramp_buf, size_t tramp_cap) {
    return aot_patch_redzone_mode(image, image_size, text_vaddr, text_size,
                                  tramp_buf, tramp_cap, RC_REDZONE_FRAME);
}
