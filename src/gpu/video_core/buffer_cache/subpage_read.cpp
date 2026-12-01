// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/buffer_cache/subpage_read.h"

#if defined(_WIN32) && defined(__x86_64__)
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <windows.h>

#include "common/decoder.h"
#include "core/memory.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/perf_stats.h"
#include "video_core/veh_tracker.h"
#endif

namespace VideoCore {

#if defined(_WIN32) && defined(__x86_64__)

namespace {

static_assert(offsetof(CONTEXT, R15) - offsetof(CONTEXT, Rax) == 15 * sizeof(DWORD64),
              "Windows x64 CONTEXT GPR layout mismatch");
static_assert(offsetof(CONTEXT, Xmm15) - offsetof(CONTEXT, Xmm0) == 15 * sizeof(M128A),
              "Windows x64 CONTEXT XMM layout mismatch");

enum class LoadKind : u8 {
    Invalid = 0,
    MovGpr,
    MovZxGpr,
    MovSxGpr,
    MovSseScalar,
    MovSseVec,
    MovSseHalfLo,
    MovSseHalfHi,
    MovSseDdup,
    VMovScalar,
    VMovVec128,
    VMovVec256,
    VMovHalfLo,
    VMovHalfHi,
    VMovDdup,
    VBroadcast,
    CmpMemImm,
    CmpRegMem,
    CmpMemReg,
    TestMemImm,
    TestMemReg,
    AddRegMem,
    SubRegMem,
    AndRegMem,
    OrRegMem,
    XorRegMem,
};

struct DecodedLoad {
    u64 rip{0};
    std::array<u8, 15> code_bytes{};
    u8 len{0};
    LoadKind kind{LoadKind::Invalid};
    u8 access_bytes{0};
    u8 require_align{0};
    u8 dst_reg_idx{0};
    u8 src1_reg_idx{0};
    u16 dst_bits{0};
    bool dst_high8{false};
    u8 base_reg{0xFF};
    u8 index_reg{0xFF};
    u8 scale{1};
    s64 disp{0};
    u64 imm{0};
};

struct alignas(64) RipCacheSlot {
    std::atomic<u64> seq{0};
    DecodedLoad load{};
};

constexpr size_t kRipCacheSize = 64;
std::array<RipCacheSlot, kRipCacheSize> g_rip_cache{};

struct UnsupportedOpSlot {
    std::atomic<u64> rip{0};
    std::atomic<u32> count{0};
    std::atomic<u8> reason{0};
};

constexpr size_t kUnsupportedOpSlots = 4;
std::array<UnsupportedOpSlot, kUnsupportedOpSlots> g_unsupported_ops{};

constexpr u8 kRegNone = 0xFF;
constexpr u8 kRegRip = 0xFE;

bool DecodeGpr64OrRip(ZydisRegister reg, u8& out_idx) noexcept {
    switch (reg) {
    case ZYDIS_REGISTER_NONE:
        out_idx = kRegNone;
        return true;
    case ZYDIS_REGISTER_RIP:
        out_idx = kRegRip;
        return true;
    case ZYDIS_REGISTER_RAX: out_idx = 0; return true;
    case ZYDIS_REGISTER_RCX: out_idx = 1; return true;
    case ZYDIS_REGISTER_RDX: out_idx = 2; return true;
    case ZYDIS_REGISTER_RBX: out_idx = 3; return true;
    case ZYDIS_REGISTER_RSP: out_idx = 4; return true;
    case ZYDIS_REGISTER_RBP: out_idx = 5; return true;
    case ZYDIS_REGISTER_RSI: out_idx = 6; return true;
    case ZYDIS_REGISTER_RDI: out_idx = 7; return true;
    case ZYDIS_REGISTER_R8:  out_idx = 8; return true;
    case ZYDIS_REGISTER_R9:  out_idx = 9; return true;
    case ZYDIS_REGISTER_R10: out_idx = 10; return true;
    case ZYDIS_REGISTER_R11: out_idx = 11; return true;
    case ZYDIS_REGISTER_R12: out_idx = 12; return true;
    case ZYDIS_REGISTER_R13: out_idx = 13; return true;
    case ZYDIS_REGISTER_R14: out_idx = 14; return true;
    case ZYDIS_REGISTER_R15: out_idx = 15; return true;
    default:
        return false;
    }
}

bool DecodeGprDest(ZydisRegister reg, u8& out_idx, u16& out_bits, bool& out_high8) noexcept {
    out_high8 = false;
    switch (reg) {
    case ZYDIS_REGISTER_RAX: out_idx = 0;  out_bits = 64; return true;
    case ZYDIS_REGISTER_RCX: out_idx = 1;  out_bits = 64; return true;
    case ZYDIS_REGISTER_RDX: out_idx = 2;  out_bits = 64; return true;
    case ZYDIS_REGISTER_RBX: out_idx = 3;  out_bits = 64; return true;
    case ZYDIS_REGISTER_RSP: out_idx = 4;  out_bits = 64; return true;
    case ZYDIS_REGISTER_RBP: out_idx = 5;  out_bits = 64; return true;
    case ZYDIS_REGISTER_RSI: out_idx = 6;  out_bits = 64; return true;
    case ZYDIS_REGISTER_RDI: out_idx = 7;  out_bits = 64; return true;
    case ZYDIS_REGISTER_R8:  out_idx = 8;  out_bits = 64; return true;
    case ZYDIS_REGISTER_R9:  out_idx = 9;  out_bits = 64; return true;
    case ZYDIS_REGISTER_R10: out_idx = 10; out_bits = 64; return true;
    case ZYDIS_REGISTER_R11: out_idx = 11; out_bits = 64; return true;
    case ZYDIS_REGISTER_R12: out_idx = 12; out_bits = 64; return true;
    case ZYDIS_REGISTER_R13: out_idx = 13; out_bits = 64; return true;
    case ZYDIS_REGISTER_R14: out_idx = 14; out_bits = 64; return true;
    case ZYDIS_REGISTER_R15: out_idx = 15; out_bits = 64; return true;

    case ZYDIS_REGISTER_EAX:  out_idx = 0;  out_bits = 32; return true;
    case ZYDIS_REGISTER_ECX:  out_idx = 1;  out_bits = 32; return true;
    case ZYDIS_REGISTER_EDX:  out_idx = 2;  out_bits = 32; return true;
    case ZYDIS_REGISTER_EBX:  out_idx = 3;  out_bits = 32; return true;
    case ZYDIS_REGISTER_ESP:  out_idx = 4;  out_bits = 32; return true;
    case ZYDIS_REGISTER_EBP:  out_idx = 5;  out_bits = 32; return true;
    case ZYDIS_REGISTER_ESI:  out_idx = 6;  out_bits = 32; return true;
    case ZYDIS_REGISTER_EDI:  out_idx = 7;  out_bits = 32; return true;
    case ZYDIS_REGISTER_R8D:  out_idx = 8;  out_bits = 32; return true;
    case ZYDIS_REGISTER_R9D:  out_idx = 9;  out_bits = 32; return true;
    case ZYDIS_REGISTER_R10D: out_idx = 10; out_bits = 32; return true;
    case ZYDIS_REGISTER_R11D: out_idx = 11; out_bits = 32; return true;
    case ZYDIS_REGISTER_R12D: out_idx = 12; out_bits = 32; return true;
    case ZYDIS_REGISTER_R13D: out_idx = 13; out_bits = 32; return true;
    case ZYDIS_REGISTER_R14D: out_idx = 14; out_bits = 32; return true;
    case ZYDIS_REGISTER_R15D: out_idx = 15; out_bits = 32; return true;

    case ZYDIS_REGISTER_AX:   out_idx = 0;  out_bits = 16; return true;
    case ZYDIS_REGISTER_CX:   out_idx = 1;  out_bits = 16; return true;
    case ZYDIS_REGISTER_DX:   out_idx = 2;  out_bits = 16; return true;
    case ZYDIS_REGISTER_BX:   out_idx = 3;  out_bits = 16; return true;
    case ZYDIS_REGISTER_SP:   out_idx = 4;  out_bits = 16; return true;
    case ZYDIS_REGISTER_BP:   out_idx = 5;  out_bits = 16; return true;
    case ZYDIS_REGISTER_SI:   out_idx = 6;  out_bits = 16; return true;
    case ZYDIS_REGISTER_DI:   out_idx = 7;  out_bits = 16; return true;
    case ZYDIS_REGISTER_R8W:  out_idx = 8;  out_bits = 16; return true;
    case ZYDIS_REGISTER_R9W:  out_idx = 9;  out_bits = 16; return true;
    case ZYDIS_REGISTER_R10W: out_idx = 10; out_bits = 16; return true;
    case ZYDIS_REGISTER_R11W: out_idx = 11; out_bits = 16; return true;
    case ZYDIS_REGISTER_R12W: out_idx = 12; out_bits = 16; return true;
    case ZYDIS_REGISTER_R13W: out_idx = 13; out_bits = 16; return true;
    case ZYDIS_REGISTER_R14W: out_idx = 14; out_bits = 16; return true;
    case ZYDIS_REGISTER_R15W: out_idx = 15; out_bits = 16; return true;

    case ZYDIS_REGISTER_AL:   out_idx = 0;  out_bits = 8; return true;
    case ZYDIS_REGISTER_CL:   out_idx = 1;  out_bits = 8; return true;
    case ZYDIS_REGISTER_DL:   out_idx = 2;  out_bits = 8; return true;
    case ZYDIS_REGISTER_BL:   out_idx = 3;  out_bits = 8; return true;
    case ZYDIS_REGISTER_SPL:  out_idx = 4;  out_bits = 8; return true;
    case ZYDIS_REGISTER_BPL:  out_idx = 5;  out_bits = 8; return true;
    case ZYDIS_REGISTER_SIL:  out_idx = 6;  out_bits = 8; return true;
    case ZYDIS_REGISTER_DIL:  out_idx = 7;  out_bits = 8; return true;
    case ZYDIS_REGISTER_R8B:  out_idx = 8;  out_bits = 8; return true;
    case ZYDIS_REGISTER_R9B:  out_idx = 9;  out_bits = 8; return true;
    case ZYDIS_REGISTER_R10B: out_idx = 10; out_bits = 8; return true;
    case ZYDIS_REGISTER_R11B: out_idx = 11; out_bits = 8; return true;
    case ZYDIS_REGISTER_R12B: out_idx = 12; out_bits = 8; return true;
    case ZYDIS_REGISTER_R13B: out_idx = 13; out_bits = 8; return true;
    case ZYDIS_REGISTER_R14B: out_idx = 14; out_bits = 8; return true;
    case ZYDIS_REGISTER_R15B: out_idx = 15; out_bits = 8; return true;

    case ZYDIS_REGISTER_AH: out_idx = 0; out_bits = 8; out_high8 = true; return true;
    case ZYDIS_REGISTER_CH: out_idx = 1; out_bits = 8; out_high8 = true; return true;
    case ZYDIS_REGISTER_DH: out_idx = 2; out_bits = 8; out_high8 = true; return true;
    case ZYDIS_REGISTER_BH: out_idx = 3; out_bits = 8; out_high8 = true; return true;
    default:
        return false;
    }
}

bool DecodeSimdDest(ZydisRegister reg, u8& out_idx, u16& out_bits) noexcept {
    switch (reg) {
    case ZYDIS_REGISTER_XMM0:  out_idx = 0;  out_bits = 128; return true;
    case ZYDIS_REGISTER_XMM1:  out_idx = 1;  out_bits = 128; return true;
    case ZYDIS_REGISTER_XMM2:  out_idx = 2;  out_bits = 128; return true;
    case ZYDIS_REGISTER_XMM3:  out_idx = 3;  out_bits = 128; return true;
    case ZYDIS_REGISTER_XMM4:  out_idx = 4;  out_bits = 128; return true;
    case ZYDIS_REGISTER_XMM5:  out_idx = 5;  out_bits = 128; return true;
    case ZYDIS_REGISTER_XMM6:  out_idx = 6;  out_bits = 128; return true;
    case ZYDIS_REGISTER_XMM7:  out_idx = 7;  out_bits = 128; return true;
    case ZYDIS_REGISTER_XMM8:  out_idx = 8;  out_bits = 128; return true;
    case ZYDIS_REGISTER_XMM9:  out_idx = 9;  out_bits = 128; return true;
    case ZYDIS_REGISTER_XMM10: out_idx = 10; out_bits = 128; return true;
    case ZYDIS_REGISTER_XMM11: out_idx = 11; out_bits = 128; return true;
    case ZYDIS_REGISTER_XMM12: out_idx = 12; out_bits = 128; return true;
    case ZYDIS_REGISTER_XMM13: out_idx = 13; out_bits = 128; return true;
    case ZYDIS_REGISTER_XMM14: out_idx = 14; out_bits = 128; return true;
    case ZYDIS_REGISTER_XMM15: out_idx = 15; out_bits = 128; return true;

    case ZYDIS_REGISTER_YMM0:  out_idx = 0;  out_bits = 256; return true;
    case ZYDIS_REGISTER_YMM1:  out_idx = 1;  out_bits = 256; return true;
    case ZYDIS_REGISTER_YMM2:  out_idx = 2;  out_bits = 256; return true;
    case ZYDIS_REGISTER_YMM3:  out_idx = 3;  out_bits = 256; return true;
    case ZYDIS_REGISTER_YMM4:  out_idx = 4;  out_bits = 256; return true;
    case ZYDIS_REGISTER_YMM5:  out_idx = 5;  out_bits = 256; return true;
    case ZYDIS_REGISTER_YMM6:  out_idx = 6;  out_bits = 256; return true;
    case ZYDIS_REGISTER_YMM7:  out_idx = 7;  out_bits = 256; return true;
    case ZYDIS_REGISTER_YMM8:  out_idx = 8;  out_bits = 256; return true;
    case ZYDIS_REGISTER_YMM9:  out_idx = 9;  out_bits = 256; return true;
    case ZYDIS_REGISTER_YMM10: out_idx = 10; out_bits = 256; return true;
    case ZYDIS_REGISTER_YMM11: out_idx = 11; out_bits = 256; return true;
    case ZYDIS_REGISTER_YMM12: out_idx = 12; out_bits = 256; return true;
    case ZYDIS_REGISTER_YMM13: out_idx = 13; out_bits = 256; return true;
    case ZYDIS_REGISTER_YMM14: out_idx = 14; out_bits = 256; return true;
    case ZYDIS_REGISTER_YMM15: out_idx = 15; out_bits = 256; return true;
    default:
        return false;
    }
}

void RecordUnsupportedOp(u64 rip, u8 reason) noexcept {
    for (auto& slot : g_unsupported_ops) {
        const u64 cur = slot.rip.load(std::memory_order_acquire);
        if (cur == rip) {
            slot.count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (cur == 0) {
            u64 expected = 0;
            if (slot.rip.compare_exchange_strong(expected, rip, std::memory_order_acq_rel)) {
                slot.reason.store(reason, std::memory_order_relaxed);
                slot.count.store(1, std::memory_order_release);
                return;
            }
            if (expected == rip) {
                slot.count.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    }
}

void LogUnsupportedOnce(u64 rip, const ZydisDecodedInstruction* instr,
                        const ZydisDecodedOperand* ops, ZyanStatus status) noexcept {
    static std::array<std::atomic<u64>, 8> seen_rips{};
    static std::atomic<u32> count{0};
    for (auto& slot : seen_rips) {
        const u64 cur = slot.load(std::memory_order_relaxed);
        if (cur == rip) {
            return;
        }
        if (cur == 0) {
            u64 expected = 0;
            if (slot.compare_exchange_strong(expected, rip, std::memory_order_relaxed)) {
                const u32 n = count.fetch_add(1, std::memory_order_relaxed);
                if (n < 8) {
                    if (ZYAN_SUCCESS(status) && instr && ops) {
                        std::string text =
                            Common::Decoder::Instance()->disassembleInst(*const_cast<ZydisDecodedInstruction*>(instr),
                                                                         const_cast<ZydisDecodedOperand*>(ops), rip);
                        std::fprintf(stderr, "[Perf] SUBPAGE unsupported (%s) at %s\n",
                                     text.c_str(), FormatGuestRip(rip).c_str());
                    } else {
                        std::fprintf(stderr, "[Perf] SUBPAGE decode failed status=%#x at %s\n",
                                     static_cast<unsigned>(status), FormatGuestRip(rip).c_str());
                    }
                    std::fflush(stderr);
                }
                return;
            }
            if (expected == rip) {
                return;
            }
        }
    }
}

bool DecodePureLoadInstruction(u64 rip, DecodedLoad& out, bool perf_log) noexcept {
    ZydisDecodedInstruction instr{};
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
    const ZyanStatus st = Common::Decoder::Instance()->decodeInstruction(
        instr, ops, reinterpret_cast<void*>(rip), 15);
    if (!ZYAN_SUCCESS(st)) {
        if (perf_log) {
            LogUnsupportedOnce(rip, nullptr, nullptr, st);
        }
        return false;
    }

    const auto fail_log = [&]() {
        if (perf_log) {
            LogUnsupportedOnce(rip, &instr, ops, st);
        }
        return false;
    };

    constexpr ZydisInstructionAttributes kDisallowedAttribs =
        ZYDIS_ATTRIB_HAS_LOCK | ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE |
        ZYDIS_ATTRIB_HAS_REPNE | ZYDIS_ATTRIB_HAS_BND | ZYDIS_ATTRIB_HAS_XACQUIRE |
        ZYDIS_ATTRIB_HAS_XRELEASE | ZYDIS_ATTRIB_HAS_SEGMENT_FS | ZYDIS_ATTRIB_HAS_SEGMENT_GS;
    if ((instr.attributes & kDisallowedAttribs) != 0 || instr.address_width != 64 ||
        (instr.operand_count_visible != 2 && instr.operand_count_visible != 3) ||
        instr.length == 0 || instr.length > 15) {
        return fail_log();
    }
    if (instr.encoding != ZYDIS_INSTRUCTION_ENCODING_LEGACY &&
        instr.encoding != ZYDIS_INSTRUCTION_ENCODING_VEX) {
        return fail_log();
    }
    u8 src1_idx = 0;
    u16 src1_bits = 0;
    const ZydisDecodedOperand* mem_op = nullptr;
    const ZydisDecodedOperand* other_op = nullptr;
    bool mem_is_op0 = false;
    const bool is_cmp_or_test =
        instr.mnemonic == ZYDIS_MNEMONIC_CMP || instr.mnemonic == ZYDIS_MNEMONIC_TEST;
    if (is_cmp_or_test) {
        if (instr.encoding != ZYDIS_INSTRUCTION_ENCODING_LEGACY ||
            instr.operand_count_visible != 2) {
            return fail_log();
        }
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY && ops[1].type != ZYDIS_OPERAND_TYPE_MEMORY) {
            mem_is_op0 = true;
            mem_op = &ops[0];
            other_op = &ops[1];
        } else if (ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                   ops[0].type != ZYDIS_OPERAND_TYPE_MEMORY) {
            mem_is_op0 = false;
            mem_op = &ops[1];
            other_op = &ops[0];
        } else {
            return fail_log();
        }
        if (other_op->actions != ZYDIS_OPERAND_ACTION_READ ||
            (other_op->type != ZYDIS_OPERAND_TYPE_REGISTER &&
             !(mem_is_op0 && other_op->type == ZYDIS_OPERAND_TYPE_IMMEDIATE))) {
            return fail_log();
        }
    } else {
        if (ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER) {
            return fail_log();
        }
        if (instr.operand_count_visible == 2) {
            if (ops[0].actions != ZYDIS_OPERAND_ACTION_WRITE &&
                ops[0].actions != ZYDIS_OPERAND_ACTION_READWRITE) {
                return fail_log();
            }
            mem_op = &ops[1];
        } else {
            if (instr.encoding != ZYDIS_INSTRUCTION_ENCODING_VEX ||
                ops[0].actions != ZYDIS_OPERAND_ACTION_WRITE ||
                ops[1].type != ZYDIS_OPERAND_TYPE_REGISTER ||
                ops[1].actions != ZYDIS_OPERAND_ACTION_READ ||
                !DecodeSimdDest(ops[1].reg.value, src1_idx, src1_bits) || src1_bits != 128) {
                return fail_log();
            }
            mem_op = &ops[2];
        }
    }

    if (mem_op->type != ZYDIS_OPERAND_TYPE_MEMORY ||
        mem_op->actions != ZYDIS_OPERAND_ACTION_READ ||
        mem_op->mem.type != ZYDIS_MEMOP_TYPE_MEM ||
        (mem_op->mem.segment != ZYDIS_REGISTER_DS && mem_op->mem.segment != ZYDIS_REGISTER_SS &&
         mem_op->mem.segment != ZYDIS_REGISTER_NONE)) {
        return fail_log();
    }
    if ((mem_op->size % 8) != 0) {
        return fail_log();
    }
    const u32 mem_bytes = mem_op->size / 8;
    if (mem_bytes != 1 && mem_bytes != 2 && mem_bytes != 4 && mem_bytes != 8 && mem_bytes != 16 &&
        mem_bytes != 32) {
        return fail_log();
    }

    u8 base_idx = kRegNone;
    u8 index_idx = kRegNone;
    if (!DecodeGpr64OrRip(mem_op->mem.base, base_idx) ||
        !DecodeGpr64OrRip(mem_op->mem.index, index_idx) || index_idx == kRegRip) {
        return fail_log();
    }
    const u8 scale = mem_op->mem.scale != 0 ? mem_op->mem.scale : 1;

    const bool two_op_pure_write =
        instr.operand_count_visible == 2 && ops[0].actions == ZYDIS_OPERAND_ACTION_WRITE;
    const bool two_op_rw_ok =
        instr.operand_count_visible == 2 &&
        (ops[0].actions == ZYDIS_OPERAND_ACTION_WRITE ||
         ops[0].actions == ZYDIS_OPERAND_ACTION_READWRITE);

    LoadKind kind = LoadKind::Invalid;
    u8 dst_idx = 0;
    u16 dst_bits = 0;
    bool dst_high8 = false;
    u8 require_align = 0;
    u64 imm_val = 0;

    switch (instr.mnemonic) {
    case ZYDIS_MNEMONIC_MOV:
        if (two_op_pure_write && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_LEGACY &&
            DecodeGprDest(ops[0].reg.value, dst_idx, dst_bits, dst_high8) &&
            dst_bits == mem_bytes * 8) {
            kind = LoadKind::MovGpr;
        }
        break;
    case ZYDIS_MNEMONIC_MOVZX:
        if (two_op_pure_write && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_LEGACY &&
            DecodeGprDest(ops[0].reg.value, dst_idx, dst_bits, dst_high8) && !dst_high8 &&
            (mem_bytes == 1 || mem_bytes == 2) && dst_bits > mem_bytes * 8) {
            kind = LoadKind::MovZxGpr;
        }
        break;
    case ZYDIS_MNEMONIC_MOVSX:
    case ZYDIS_MNEMONIC_MOVSXD:
        if (two_op_pure_write && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_LEGACY &&
            DecodeGprDest(ops[0].reg.value, dst_idx, dst_bits, dst_high8) && !dst_high8 &&
            (mem_bytes == 1 || mem_bytes == 2 || mem_bytes == 4) && dst_bits > mem_bytes * 8) {
            kind = LoadKind::MovSxGpr;
        }
        break;
    case ZYDIS_MNEMONIC_MOVSS:
    case ZYDIS_MNEMONIC_MOVSD:
    case ZYDIS_MNEMONIC_MOVD:
    case ZYDIS_MNEMONIC_MOVQ:
        if (two_op_pure_write && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_LEGACY &&
            DecodeSimdDest(ops[0].reg.value, dst_idx, dst_bits) && dst_bits == 128 &&
            (mem_bytes == 4 || mem_bytes == 8)) {
            kind = LoadKind::MovSseScalar;
        }
        break;
    case ZYDIS_MNEMONIC_MOVAPS:
    case ZYDIS_MNEMONIC_MOVAPD:
    case ZYDIS_MNEMONIC_MOVDQA:
    case ZYDIS_MNEMONIC_MOVNTDQA:
        require_align = 16;
        [[fallthrough]];
    case ZYDIS_MNEMONIC_MOVUPS:
    case ZYDIS_MNEMONIC_MOVUPD:
    case ZYDIS_MNEMONIC_MOVDQU:
    case ZYDIS_MNEMONIC_LDDQU:
        if (two_op_pure_write && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_LEGACY &&
            DecodeSimdDest(ops[0].reg.value, dst_idx, dst_bits) && dst_bits == 128 &&
            mem_bytes == 16) {
            kind = LoadKind::MovSseVec;
        }
        break;
    case ZYDIS_MNEMONIC_MOVLPS:
    case ZYDIS_MNEMONIC_MOVLPD:
        if (two_op_rw_ok && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_LEGACY &&
            DecodeSimdDest(ops[0].reg.value, dst_idx, dst_bits) && dst_bits == 128 &&
            mem_bytes == 8) {
            kind = LoadKind::MovSseHalfLo;
        }
        break;
    case ZYDIS_MNEMONIC_MOVHPS:
    case ZYDIS_MNEMONIC_MOVHPD:
        if (two_op_rw_ok && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_LEGACY &&
            DecodeSimdDest(ops[0].reg.value, dst_idx, dst_bits) && dst_bits == 128 &&
            mem_bytes == 8) {
            kind = LoadKind::MovSseHalfHi;
        }
        break;
    case ZYDIS_MNEMONIC_MOVDDUP:
        if (two_op_pure_write && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_LEGACY &&
            DecodeSimdDest(ops[0].reg.value, dst_idx, dst_bits) && dst_bits == 128 &&
            mem_bytes == 8) {
            kind = LoadKind::MovSseDdup;
        }
        break;
    case ZYDIS_MNEMONIC_VMOVSS:
    case ZYDIS_MNEMONIC_VMOVSD:
    case ZYDIS_MNEMONIC_VMOVD:
    case ZYDIS_MNEMONIC_VMOVQ:
        if (two_op_pure_write && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_VEX &&
            DecodeSimdDest(ops[0].reg.value, dst_idx, dst_bits) && dst_bits == 128 &&
            (mem_bytes == 4 || mem_bytes == 8)) {
            kind = LoadKind::VMovScalar;
        }
        break;
    case ZYDIS_MNEMONIC_VMOVAPS:
    case ZYDIS_MNEMONIC_VMOVAPD:
    case ZYDIS_MNEMONIC_VMOVDQA:
    case ZYDIS_MNEMONIC_VMOVNTDQA:
        require_align = static_cast<u8>(mem_bytes);
        [[fallthrough]];
    case ZYDIS_MNEMONIC_VMOVUPS:
    case ZYDIS_MNEMONIC_VMOVUPD:
    case ZYDIS_MNEMONIC_VMOVDQU:
    case ZYDIS_MNEMONIC_VLDDQU:
        if (two_op_pure_write && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_VEX &&
            DecodeSimdDest(ops[0].reg.value, dst_idx, dst_bits)) {
            if (dst_bits == 128 && mem_bytes == 16) {
                kind = LoadKind::VMovVec128;
            } else if (dst_bits == 256 && mem_bytes == 32) {
                kind = LoadKind::VMovVec256;
            }
        }
        break;
    case ZYDIS_MNEMONIC_VMOVLPS:
    case ZYDIS_MNEMONIC_VMOVLPD:
        if (instr.operand_count_visible == 3 && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_VEX &&
            DecodeSimdDest(ops[0].reg.value, dst_idx, dst_bits) && dst_bits == 128 &&
            mem_bytes == 8) {
            kind = LoadKind::VMovHalfLo;
        }
        break;
    case ZYDIS_MNEMONIC_VMOVHPS:
    case ZYDIS_MNEMONIC_VMOVHPD:
        if (instr.operand_count_visible == 3 && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_VEX &&
            DecodeSimdDest(ops[0].reg.value, dst_idx, dst_bits) && dst_bits == 128 &&
            mem_bytes == 8) {
            kind = LoadKind::VMovHalfHi;
        }
        break;
    case ZYDIS_MNEMONIC_VMOVDDUP:
        if (two_op_pure_write && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_VEX &&
            DecodeSimdDest(ops[0].reg.value, dst_idx, dst_bits) &&
            ((dst_bits == 128 && mem_bytes == 8) || (dst_bits == 256 && mem_bytes == 32))) {
            kind = LoadKind::VMovDdup;
        }
        break;
    case ZYDIS_MNEMONIC_VBROADCASTSS:
        if (two_op_pure_write && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_VEX &&
            DecodeSimdDest(ops[0].reg.value, dst_idx, dst_bits) && mem_bytes == 4 &&
            (dst_bits == 128 || dst_bits == 256)) {
            kind = LoadKind::VBroadcast;
        }
        break;
    case ZYDIS_MNEMONIC_VBROADCASTSD:
        if (two_op_pure_write && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_VEX &&
            DecodeSimdDest(ops[0].reg.value, dst_idx, dst_bits) && dst_bits == 256 &&
            mem_bytes == 8) {
            kind = LoadKind::VBroadcast;
        }
        break;
    case ZYDIS_MNEMONIC_CMP:
        if (mem_bytes == 1 || mem_bytes == 2 || mem_bytes == 4 || mem_bytes == 8) {
            if (other_op->type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                imm_val = other_op->imm.is_signed ? static_cast<u64>(other_op->imm.value.s)
                                                  : other_op->imm.value.u;
                dst_bits = static_cast<u16>(mem_bytes * 8);
                kind = LoadKind::CmpMemImm;
            } else if (DecodeGprDest(other_op->reg.value, dst_idx, dst_bits, dst_high8) &&
                       dst_bits == mem_bytes * 8) {
                kind = mem_is_op0 ? LoadKind::CmpMemReg : LoadKind::CmpRegMem;
            }
        }
        break;
    case ZYDIS_MNEMONIC_TEST:
        if (mem_bytes == 1 || mem_bytes == 2 || mem_bytes == 4 || mem_bytes == 8) {
            if (other_op->type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                imm_val = other_op->imm.is_signed ? static_cast<u64>(other_op->imm.value.s)
                                                  : other_op->imm.value.u;
                dst_bits = static_cast<u16>(mem_bytes * 8);
                kind = LoadKind::TestMemImm;
            } else if (DecodeGprDest(other_op->reg.value, dst_idx, dst_bits, dst_high8) &&
                       dst_bits == mem_bytes * 8) {
                kind = LoadKind::TestMemReg;
            }
        }
        break;
    case ZYDIS_MNEMONIC_ADD:
    case ZYDIS_MNEMONIC_SUB:
    case ZYDIS_MNEMONIC_AND:
    case ZYDIS_MNEMONIC_OR:
    case ZYDIS_MNEMONIC_XOR:
        if (two_op_rw_ok && instr.encoding == ZYDIS_INSTRUCTION_ENCODING_LEGACY &&
            DecodeGprDest(ops[0].reg.value, dst_idx, dst_bits, dst_high8) &&
            dst_bits == mem_bytes * 8) {
            switch (instr.mnemonic) {
            case ZYDIS_MNEMONIC_ADD: kind = LoadKind::AddRegMem; break;
            case ZYDIS_MNEMONIC_SUB: kind = LoadKind::SubRegMem; break;
            case ZYDIS_MNEMONIC_AND: kind = LoadKind::AndRegMem; break;
            case ZYDIS_MNEMONIC_OR:  kind = LoadKind::OrRegMem;  break;
            case ZYDIS_MNEMONIC_XOR: kind = LoadKind::XorRegMem; break;
            default: break;
            }
        }
        break;
    default:
        break;
    }

    if (kind == LoadKind::Invalid) {
        return fail_log();
    }

    out = {};
    out.rip = rip;
    out.len = instr.length;
    std::memcpy(out.code_bytes.data(), reinterpret_cast<const void*>(rip), instr.length);
    out.kind = kind;
    out.access_bytes = static_cast<u8>(mem_bytes);
    out.require_align = require_align;
    out.dst_reg_idx = dst_idx;
    out.src1_reg_idx = src1_idx;
    out.dst_bits = dst_bits;
    out.dst_high8 = dst_high8;
    out.base_reg = base_idx;
    out.index_reg = index_idx;
    out.scale = scale;
    out.disp = mem_op->mem.disp.size != 0 ? mem_op->mem.disp.value : 0;
    out.imm = imm_val;
    return true;
}

bool LookupRipCache(u64 rip, DecodedLoad& out) noexcept {
    const auto& slot = g_rip_cache[((rip >> 4) ^ rip) & (kRipCacheSize - 1)];
    for (;;) {
        const u64 s1 = slot.seq.load(std::memory_order_acquire);
        if (s1 & 1ULL) {
            return false;
        }
        DecodedLoad copy = slot.load;
        std::atomic_thread_fence(std::memory_order_acq_rel);
        const u64 s2 = slot.seq.load(std::memory_order_acquire);
        if (s1 != s2) {
            continue;
        }
        if (copy.kind == LoadKind::Invalid || copy.rip != rip || copy.len == 0 || copy.len > 15) {
            return false;
        }
        if (std::memcmp(reinterpret_cast<const void*>(rip), copy.code_bytes.data(), copy.len) != 0) {
            return false;
        }
        out = copy;
        return true;
    }
}

void StoreRipCache(const DecodedLoad& entry) noexcept {
    auto& slot = g_rip_cache[((entry.rip >> 4) ^ entry.rip) & (kRipCacheSize - 1)];
    u64 expected = slot.seq.load(std::memory_order_relaxed);
    if (expected & 1ULL) {
        return;
    }
    if (!slot.seq.compare_exchange_strong(expected, expected + 1, std::memory_order_acq_rel)) {
        return;
    }
    slot.load = entry;
    slot.seq.store(expected + 2, std::memory_order_release);
}

u64 ComputeEffectiveAddress(const CONTEXT* c, const DecodedLoad& d) noexcept {
    const DWORD64* gprs = &c->Rax;
    u64 ea = 0;
    if (d.base_reg == kRegRip) {
        ea += c->Rip + d.len;
    } else if (d.base_reg < 16) {
        ea += gprs[d.base_reg];
    }
    if (d.index_reg < 16) {
        ea += gprs[d.index_reg] * d.scale;
    }
    ea += static_cast<u64>(d.disp);
    return ea;
}

void WriteGprValue(CONTEXT* c, const DecodedLoad& d, u64 value) noexcept {
    DWORD64& reg = (&c->Rax)[d.dst_reg_idx];
    switch (d.dst_bits) {
    case 64:
        reg = value;
        break;
    case 32:
        reg = static_cast<u32>(value);
        break;
    case 16:
        reg = (reg & ~u64{0xFFFF}) | (value & u64{0xFFFF});
        break;
    case 8:
        if (d.dst_high8) {
            reg = (reg & ~u64{0xFF00}) | ((value & u64{0xFF}) << 8);
        } else {
            reg = (reg & ~u64{0xFF}) | (value & u64{0xFF});
        }
        break;
    default:
        break;
    }
}

u64 ReadGprValue(const CONTEXT* c, const DecodedLoad& d) noexcept {
    const DWORD64 reg = (&c->Rax)[d.dst_reg_idx];
    switch (d.dst_bits) {
    case 64:
        return reg;
    case 32:
        return static_cast<u32>(reg);
    case 16:
        return reg & u64{0xFFFF};
    case 8:
        return d.dst_high8 ? ((reg >> 8) & u64{0xFF}) : (reg & u64{0xFF});
    default:
        return 0;
    }
}

constexpr DWORD kArithFlagsMask = 0x08D5u;

u64 ComputeAddAndFlags(CONTEXT* c, u64 lhs, u64 rhs, u32 bits) noexcept {
    const u64 mask = (bits == 64) ? ~u64{0} : ((u64{1} << bits) - 1ULL);
    const u64 sign = u64{1} << (bits - 1);
    const u64 a = lhs & mask;
    const u64 b = rhs & mask;
    const u64 res = (a + b) & mask;
    DWORD f = 0;
    if (res < a) {
        f |= (1u << 0);
    }
    if ((std::popcount(static_cast<u8>(res)) & 1) == 0) {
        f |= (1u << 2);
    }
    if (((a ^ b ^ res) & 0x10u) != 0) {
        f |= (1u << 4);
    }
    if (res == 0) {
        f |= (1u << 6);
    }
    if ((res & sign) != 0) {
        f |= (1u << 7);
    }
    if (((~(a ^ b) & (a ^ res)) & sign) != 0) {
        f |= (1u << 11);
    }
    c->EFlags = (c->EFlags & ~kArithFlagsMask) | f;
    return res;
}

u64 ComputeSubAndFlags(CONTEXT* c, u64 lhs, u64 rhs, u32 bits) noexcept {
    const u64 mask = (bits == 64) ? ~u64{0} : ((u64{1} << bits) - 1ULL);
    const u64 sign = u64{1} << (bits - 1);
    const u64 a = lhs & mask;
    const u64 b = rhs & mask;
    const u64 res = (a - b) & mask;
    DWORD f = 0;
    if (a < b) {
        f |= (1u << 0);
    }
    if ((std::popcount(static_cast<u8>(res)) & 1) == 0) {
        f |= (1u << 2);
    }
    if (((a ^ b ^ res) & 0x10u) != 0) {
        f |= (1u << 4);
    }
    if (res == 0) {
        f |= (1u << 6);
    }
    if ((res & sign) != 0) {
        f |= (1u << 7);
    }
    if ((((a ^ b) & (a ^ res)) & sign) != 0) {
        f |= (1u << 11);
    }
    c->EFlags = (c->EFlags & ~kArithFlagsMask) | f;
    return res;
}

u64 ComputeLogicAndFlags(CONTEXT* c, u64 raw_res, u32 bits) noexcept {
    const u64 mask = (bits == 64) ? ~u64{0} : ((u64{1} << bits) - 1ULL);
    const u64 sign = u64{1} << (bits - 1);
    const u64 res = raw_res & mask;
    DWORD f = 0;
    if ((std::popcount(static_cast<u8>(res)) & 1) == 0) {
        f |= (1u << 2);
    }
    if (res == 0) {
        f |= (1u << 6);
    }
    if ((res & sign) != 0) {
        f |= (1u << 7);
    }
    c->EFlags = (c->EFlags & ~kArithFlagsMask) | f;
    return res;
}

bool IsVexKind(LoadKind kind) noexcept {
    switch (kind) {
    case LoadKind::VMovScalar:
    case LoadKind::VMovVec128:
    case LoadKind::VMovVec256:
    case LoadKind::VMovHalfLo:
    case LoadKind::VMovHalfHi:
    case LoadKind::VMovDdup:
    case LoadKind::VBroadcast:
        return true;
    default:
        return false;
    }
}

bool PrepareAvxWrite(CONTEXT* c, bool writes_ymm_hi, M128A*& out_ymm_hi) noexcept {
    out_ymm_hi = nullptr;
    DWORD64 fmask = 0;
    if (!GetXStateFeaturesMask(c, &fmask)) {
        return false;
    }
    if ((fmask & XSTATE_MASK_AVX) == 0) {
        if (!writes_ymm_hi) {
            return true;
        }
        DWORD xlen = 0;
        auto* hi = static_cast<M128A*>(LocateXStateFeature(c, XSTATE_AVX, &xlen));
        if (!hi || xlen < 16 * sizeof(M128A)) {
            return false;
        }
        if (!SetXStateFeaturesMask(c, fmask | XSTATE_MASK_AVX)) {
            return false;
        }
        std::memset(hi, 0, 16 * sizeof(M128A));
        out_ymm_hi = hi;
        return true;
    }
    DWORD xlen = 0;
    auto* hi = static_cast<M128A*>(LocateXStateFeature(c, XSTATE_AVX, &xlen));
    if (!hi || xlen < 16 * sizeof(M128A)) {
        return false;
    }
    out_ymm_hi = hi;
    return true;
}

void ZeroYmmHi(M128A* ymm_hi, u8 reg_idx) noexcept {
    if (ymm_hi) {
        std::memset(&ymm_hi[reg_idx], 0, sizeof(M128A));
    }
}

} // namespace

bool TryEmulateDisjointRead(void* context, VAddr fault_addr, BufferCache& buffer_cache,
                            Core::MemoryManager& memory, bool perf_log) noexcept {
    if (!context) {
        return false;
    }
    const VAddr page = fault_addr & ~SubpageWatchTable::kPageMask;
    if (!buffer_cache.HasSubpageWatch(page)) {
        return false;
    }
    auto* ep = static_cast<EXCEPTION_POINTERS*>(context);
    PCONTEXT c = ep ? ep->ContextRecord : nullptr;
    if (!c) {
        return false;
    }

    DecodedLoad load{};
    if (LookupRipCache(c->Rip, load)) {
        g_perf_stats.rb_subpage_cache_hit.fetch_add(1, std::memory_order_relaxed);
    } else {
        if (!DecodePureLoadInstruction(c->Rip, load, perf_log)) {
            g_perf_stats.rb_subpage_fb_op.fetch_add(1, std::memory_order_relaxed);
            if (perf_log) {
                RecordUnsupportedOp(c->Rip, 'o');
            }
            return false;
        }
        StoreRipCache(load);
    }

    const u64 ea = ComputeEffectiveAddress(c, load);
    if ((ea & ~SubpageWatchTable::kPageMask) != page ||
        (ea & SubpageWatchTable::kPageMask) + load.access_bytes > SubpageWatchTable::kPageSize) {
        g_perf_stats.rb_subpage_fb_op.fetch_add(1, std::memory_order_relaxed);
        if (perf_log) {
            RecordUnsupportedOp(c->Rip, 's');
        }
        return false;
    }
    if (load.require_align != 0 && (ea & (load.require_align - 1)) != 0) {
        g_perf_stats.rb_subpage_fb_op.fetch_add(1, std::memory_order_relaxed);
        if (perf_log) {
            RecordUnsupportedOp(c->Rip, 'a');
        }
        return false;
    }

    M128A* ymm_hi = nullptr;
    if (IsVexKind(load.kind)) {
        const bool writes_hi = load.dst_bits == 256;
        if (!PrepareAvxWrite(c, writes_hi, ymm_hi)) {
            g_perf_stats.rb_subpage_fb_op.fetch_add(1, std::memory_order_relaxed);
            if (perf_log) {
                RecordUnsupportedOp(c->Rip, 'x');
            }
            return false;
        }
    }

    const auto qres = buffer_cache.QuerySubpageDisjointRead(ea, load.access_bytes, page);
    switch (qres) {
    case SubpageWatchTable::QueryResult::NotWatched:
        return false;
    case SubpageWatchTable::QueryResult::OverlapsDirty:
        g_perf_stats.rb_subpage_fb_ovlp.fetch_add(1, std::memory_order_relaxed);
        return false;
    case SubpageWatchTable::QueryResult::PendingOrBusy:
    case SubpageWatchTable::QueryResult::StreakLimit:
        g_perf_stats.rb_subpage_fb_busy.fetch_add(1, std::memory_order_relaxed);
        return false;
    case SubpageWatchTable::QueryResult::DisjointOk:
        break;
    }

    alignas(32) std::array<u8, 32> buf{};
    memory.ReadBacking(ea, buf.data(), load.access_bytes);

    switch (load.kind) {
    case LoadKind::MovGpr:
    case LoadKind::MovZxGpr: {
        u64 val = 0;
        std::memcpy(&val, buf.data(), load.access_bytes);
        WriteGprValue(c, load, val);
        break;
    }
    case LoadKind::MovSxGpr: {
        s64 sval = 0;
        if (load.access_bytes == 1) {
            sval = static_cast<s8>(buf[0]);
        } else if (load.access_bytes == 2) {
            s16 tmp = 0;
            std::memcpy(&tmp, buf.data(), sizeof(tmp));
            sval = tmp;
        } else {
            s32 tmp = 0;
            std::memcpy(&tmp, buf.data(), sizeof(tmp));
            sval = tmp;
        }
        WriteGprValue(c, load, static_cast<u64>(sval));
        break;
    }
    case LoadKind::MovSseScalar: {
        M128A& xmm = (&c->Xmm0)[load.dst_reg_idx];
        std::memset(&xmm, 0, sizeof(xmm));
        std::memcpy(&xmm, buf.data(), load.access_bytes);
        break;
    }
    case LoadKind::MovSseVec: {
        M128A& xmm = (&c->Xmm0)[load.dst_reg_idx];
        std::memcpy(&xmm, buf.data(), 16);
        break;
    }
    case LoadKind::MovSseHalfLo: {
        M128A& xmm = (&c->Xmm0)[load.dst_reg_idx];
        std::memcpy(&xmm.Low, buf.data(), 8);
        break;
    }
    case LoadKind::MovSseHalfHi: {
        M128A& xmm = (&c->Xmm0)[load.dst_reg_idx];
        std::memcpy(&xmm.High, buf.data(), 8);
        break;
    }
    case LoadKind::MovSseDdup: {
        M128A& xmm = (&c->Xmm0)[load.dst_reg_idx];
        std::memcpy(&xmm.Low, buf.data(), 8);
        std::memcpy(&xmm.High, buf.data(), 8);
        break;
    }
    case LoadKind::VMovScalar: {
        M128A& xmm = (&c->Xmm0)[load.dst_reg_idx];
        std::memset(&xmm, 0, sizeof(xmm));
        std::memcpy(&xmm, buf.data(), load.access_bytes);
        ZeroYmmHi(ymm_hi, load.dst_reg_idx);
        break;
    }
    case LoadKind::VMovVec128: {
        M128A& xmm = (&c->Xmm0)[load.dst_reg_idx];
        std::memcpy(&xmm, buf.data(), 16);
        ZeroYmmHi(ymm_hi, load.dst_reg_idx);
        break;
    }
    case LoadKind::VMovVec256: {
        M128A& xmm = (&c->Xmm0)[load.dst_reg_idx];
        std::memcpy(&xmm, buf.data(), 16);
        std::memcpy(&ymm_hi[load.dst_reg_idx], buf.data() + 16, 16);
        break;
    }
    case LoadKind::VMovHalfLo: {
        const M128A src1 = (&c->Xmm0)[load.src1_reg_idx];
        M128A& xmm = (&c->Xmm0)[load.dst_reg_idx];
        std::memcpy(&xmm.Low, buf.data(), 8);
        xmm.High = src1.High;
        ZeroYmmHi(ymm_hi, load.dst_reg_idx);
        break;
    }
    case LoadKind::VMovHalfHi: {
        const M128A src1 = (&c->Xmm0)[load.src1_reg_idx];
        M128A& xmm = (&c->Xmm0)[load.dst_reg_idx];
        xmm.Low = src1.Low;
        std::memcpy(&xmm.High, buf.data(), 8);
        ZeroYmmHi(ymm_hi, load.dst_reg_idx);
        break;
    }
    case LoadKind::VMovDdup: {
        M128A& xmm = (&c->Xmm0)[load.dst_reg_idx];
        std::memcpy(&xmm.Low, buf.data(), 8);
        std::memcpy(&xmm.High, buf.data(), 8);
        if (load.dst_bits == 256) {
            std::memcpy(&ymm_hi[load.dst_reg_idx].Low, buf.data() + 16, 8);
            std::memcpy(&ymm_hi[load.dst_reg_idx].High, buf.data() + 16, 8);
        } else {
            ZeroYmmHi(ymm_hi, load.dst_reg_idx);
        }
        break;
    }
    case LoadKind::VBroadcast: {
        M128A& xmm = (&c->Xmm0)[load.dst_reg_idx];
        auto* dst_lo = reinterpret_cast<u8*>(&xmm);
        for (size_t off = 0; off < 16; off += load.access_bytes) {
            std::memcpy(dst_lo + off, buf.data(), load.access_bytes);
        }
        if (load.dst_bits == 256) {
            auto* dst_hi = reinterpret_cast<u8*>(&ymm_hi[load.dst_reg_idx]);
            for (size_t off = 0; off < 16; off += load.access_bytes) {
                std::memcpy(dst_hi + off, buf.data(), load.access_bytes);
            }
        } else {
            ZeroYmmHi(ymm_hi, load.dst_reg_idx);
        }
        break;
    }
    case LoadKind::CmpMemImm:
    case LoadKind::CmpRegMem:
    case LoadKind::CmpMemReg: {
        u64 mem_val = 0;
        std::memcpy(&mem_val, buf.data(), load.access_bytes);
        const u64 other_val =
            (load.kind == LoadKind::CmpMemImm) ? load.imm : ReadGprValue(c, load);
        const u64 lhs = (load.kind == LoadKind::CmpRegMem) ? other_val : mem_val;
        const u64 rhs = (load.kind == LoadKind::CmpRegMem) ? mem_val : other_val;
        ComputeSubAndFlags(c, lhs, rhs, static_cast<u32>(load.access_bytes) * 8);
        break;
    }
    case LoadKind::TestMemImm:
    case LoadKind::TestMemReg: {
        u64 mem_val = 0;
        std::memcpy(&mem_val, buf.data(), load.access_bytes);
        const u64 other_val =
            (load.kind == LoadKind::TestMemImm) ? load.imm : ReadGprValue(c, load);
        ComputeLogicAndFlags(c, mem_val & other_val, static_cast<u32>(load.access_bytes) * 8);
        break;
    }
    case LoadKind::AddRegMem:
    case LoadKind::SubRegMem:
    case LoadKind::AndRegMem:
    case LoadKind::OrRegMem:
    case LoadKind::XorRegMem: {
        u64 mem_val = 0;
        std::memcpy(&mem_val, buf.data(), load.access_bytes);
        const u64 reg_val = ReadGprValue(c, load);
        const u32 bits = static_cast<u32>(load.access_bytes) * 8;
        u64 res = 0;
        if (load.kind == LoadKind::AddRegMem) {
            res = ComputeAddAndFlags(c, reg_val, mem_val, bits);
        } else if (load.kind == LoadKind::SubRegMem) {
            res = ComputeSubAndFlags(c, reg_val, mem_val, bits);
        } else {
            const u64 raw = (load.kind == LoadKind::AndRegMem)
                                ? (reg_val & mem_val)
                                : (load.kind == LoadKind::OrRegMem ? (reg_val | mem_val)
                                                                   : (reg_val ^ mem_val));
            res = ComputeLogicAndFlags(c, raw, bits);
        }
        WriteGprValue(c, load, res);
        break;
    }
    case LoadKind::Invalid:
        return false;
    }

    c->Rip += load.len;
    g_perf_stats.rb_subpage_ok.fetch_add(1, std::memory_order_relaxed);
    return true;
}

std::string DrainSubpageOpPerfSummary() {
    std::string out;
    for (auto& slot : g_unsupported_ops) {
        const u64 rip = slot.rip.load(std::memory_order_acquire);
        if (rip == 0) {
            continue;
        }
        const u32 cnt = slot.count.exchange(0, std::memory_order_relaxed);
        const u8 reason = slot.reason.exchange(0, std::memory_order_relaxed);
        slot.rip.store(0, std::memory_order_release);
        if (cnt == 0) {
            continue;
        }
        std::string detail;
        if (reason == 'o') {
            ZydisDecodedInstruction instr{};
            ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
            const ZyanStatus st = Common::Decoder::Instance()->decodeInstruction(
                instr, ops, reinterpret_cast<void*>(rip), 15);
            if (ZYAN_SUCCESS(st)) {
                detail = Common::Decoder::Instance()->disassembleInst(instr, ops, rip);
            } else {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "dec=%#x", static_cast<unsigned>(st));
                detail = buf;
            }
        } else if (reason == 's') {
            detail = "span";
        } else if (reason == 'a') {
            detail = "align";
        } else if (reason == 'x') {
            detail = "xstate";
        } else {
            detail = "unk";
        }
        if (!out.empty()) {
            out += ' ';
        }
        out += FormatGuestRip(rip);
        out += '(';
        out += detail;
        out += ")=";
        out += std::to_string(cnt);
    }
    return out;
}

#else

bool TryEmulateDisjointRead(void*, VAddr, BufferCache&, Core::MemoryManager&, bool) noexcept {
    return false;
}

std::string DrainSubpageOpPerfSummary() {
    return {};
}

#endif

} // namespace VideoCore
