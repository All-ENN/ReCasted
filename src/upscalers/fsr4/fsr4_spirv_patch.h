// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: MIT
//
// Runtime SPIR-V fallback patcher for AMD FSR 4.1.2 INT8 on legacy GPUs that
// lack shaderFloat16 (e.g., NVIDIA Pascal GTX 10xx) and/or
// VK_KHR_compute_shader_derivatives. Strictly scoped:
//   - Only promotes Float16 -> Float32 when Float16 is used purely in local
//     scalar/vector ALU (no pointers, storage buffers, images, variables,
//     loads/stores, or bitcasts).
//   - Only strips ComputeDerivativeGroupLinearKHR /
//     ComputeDerivativeGroupQuadsKHR when the module contains zero DPdx/DPdy/
//     Fwidth/implicit-LOD instructions (only OpGroupNonUniformQuadSwap).
// If any safety invariant fails, returns false and leaves the caller's bytes
// untouched.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rc::fsr4_patch {

struct PatchStats {
    bool stripped_fp16{false};
    bool stripped_deriv{false};
    uint32_t constants_promoted{0};
    uint32_t fconverts_elided{0};
};

inline bool IsModified(const PatchStats& s) {
    return s.stripped_fp16 || s.stripped_deriv;
}

inline uint32_t HalfToFloatBits(uint16_t h) {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;

    if (exp == 0) {
        if (mant == 0) {
            return sign;
        }
        // Subnormal binary16 -> normalized binary32.
        exp = 1;
        while ((mant & 0x0400u) == 0) {
            mant <<= 1;
            --exp;
        }
        mant &= 0x03FFu;
        return sign | ((exp + 112u) << 23) | (mant << 13);
    }
    if (exp == 0x1Fu) {
        return sign | 0x7F800000u | (mant << 13);
    }
    return sign | ((exp + 112u) << 23) | (mant << 13);
}

namespace detail {

constexpr uint32_t kSpirvMagic = 0x07230203u;

// Opcodes
constexpr uint16_t kOpName = 5;
constexpr uint16_t kOpMemberName = 6;
constexpr uint16_t kOpExtension = 10;
constexpr uint16_t kOpExtInst = 12;
constexpr uint16_t kOpExecutionMode = 16;
constexpr uint16_t kOpCapability = 17;
constexpr uint16_t kOpTypeFloat = 22;
constexpr uint16_t kOpTypeVector = 23;
constexpr uint16_t kOpConstant = 43;
constexpr uint16_t kOpConstantComposite = 44;
constexpr uint16_t kOpFunction = 54;
constexpr uint16_t kOpCopyObject = 83;
constexpr uint16_t kOpDecorate = 71;
constexpr uint16_t kOpMemberDecorate = 72;
constexpr uint16_t kOpVectorShuffle = 79;
constexpr uint16_t kOpCompositeConstruct = 80;
constexpr uint16_t kOpCompositeExtract = 81;
constexpr uint16_t kOpImageSampleImplicitLod = 87;
constexpr uint16_t kOpImageSampleDrefImplicitLod = 89;
constexpr uint16_t kOpImageSampleProjImplicitLod = 91;
constexpr uint16_t kOpImageSampleProjDrefImplicitLod = 93;
constexpr uint16_t kOpImageQueryLod = 105;
constexpr uint16_t kOpFConvert = 115;
constexpr uint16_t kOpFNegate = 127;
constexpr uint16_t kOpFAdd = 129;
constexpr uint16_t kOpFSub = 131;
constexpr uint16_t kOpFMul = 133;
constexpr uint16_t kOpSelect = 169;
constexpr uint16_t kOpDPdx = 207;
constexpr uint16_t kOpDPdy = 208;
constexpr uint16_t kOpFwidth = 209;
constexpr uint16_t kOpDPdxFine = 210;
constexpr uint16_t kOpDPdyFine = 211;
constexpr uint16_t kOpFwidthFine = 212;
constexpr uint16_t kOpDPdxCoarse = 213;
constexpr uint16_t kOpDPdyCoarse = 214;
constexpr uint16_t kOpFwidthCoarse = 215;

// Capabilities (verified against unified1/spirv.h)
constexpr uint32_t kCapFloat16 = 9;
constexpr uint32_t kCapDerivGroupQuadsKHR = 5288;
constexpr uint32_t kCapDerivGroupLinearKHR = 5350;

// Execution modes (verified against unified1/spirv.h)
constexpr uint32_t kExecModeDerivGroupQuadsKHR = 5289;
constexpr uint32_t kExecModeDerivGroupLinearKHR = 5290;

inline bool IsRealDerivativeOp(uint16_t op) {
    switch (op) {
    case kOpDPdx:
    case kOpDPdy:
    case kOpFwidth:
    case kOpDPdxFine:
    case kOpDPdyFine:
    case kOpFwidthFine:
    case kOpDPdxCoarse:
    case kOpDPdyCoarse:
    case kOpFwidthCoarse:
    case kOpImageSampleImplicitLod:
    case kOpImageSampleDrefImplicitLod:
    case kOpImageSampleProjImplicitLod:
    case kOpImageSampleProjDrefImplicitLod:
    case kOpImageQueryLod:
        return true;
    default:
        return false;
    }
}

inline bool IsAllowedHalfOp(uint16_t op) {
    switch (op) {
    case kOpName:
    case kOpMemberName:
    case kOpDecorate:
    case kOpMemberDecorate:
    case kOpTypeFloat:
    case kOpTypeVector:
    case kOpConstant:
    case kOpConstantComposite:
    case kOpFConvert:
    case kOpFNegate:
    case kOpFAdd:
    case kOpFSub:
    case kOpFMul:
    case kOpSelect:
    case kOpCompositeConstruct:
    case kOpCompositeExtract:
    case kOpVectorShuffle:
    case kOpCopyObject:
        return true;
    default:
        return false;
    }
}

inline bool IsDerivCap(uint32_t cap) {
    return cap == kCapDerivGroupQuadsKHR || cap == kCapDerivGroupLinearKHR;
}

inline bool IsDerivExecMode(uint32_t mode) {
    return mode == kExecModeDerivGroupQuadsKHR || mode == kExecModeDerivGroupLinearKHR;
}

inline bool ExtNameEquals(const uint32_t* inst, uint16_t wc, const char* target) {
    if (wc < 2) return false;
    const char* s = reinterpret_cast<const char*>(inst + 1);
    const size_t max_len = static_cast<size_t>(wc - 1) * 4u;
    const size_t tlen = std::strlen(target);
    if (tlen >= max_len) return false;
    return std::memcmp(s, target, tlen) == 0 && s[tlen] == '\0';
}

inline bool IsTypedResultOp(uint16_t op) {
    switch (op) {
    case kOpConstant:
    case kOpConstantComposite:
    case kOpFConvert:
    case kOpFNegate:
    case kOpFAdd:
    case kOpFSub:
    case kOpFMul:
    case kOpSelect:
    case kOpCompositeConstruct:
    case kOpCompositeExtract:
    case kOpVectorShuffle:
    case kOpCopyObject:
        return true;
    default:
        return false;
    }
}

} // namespace detail

inline bool PatchFsr4Spirv(const uint32_t* words, size_t size_bytes, bool patch_fp16,
                           bool strip_deriv, std::vector<uint32_t>& out_words,
                           PatchStats* out_stats, std::string* out_error) {
    using namespace detail;
    PatchStats stats{};
    if (!words || size_bytes < 20u || (size_bytes % 4u) != 0u || words[0] != kSpirvMagic) {
        if (out_error) *out_error = "Invalid SPIR-V header";
        return false;
    }
    const size_t total_words = size_bytes / 4u;

    bool has_fp16_cap = false;
    bool has_fp64_type = false;
    bool has_deriv_cap = false;
    bool has_deriv_op = false;
    bool in_func = false;

    uint32_t float_id = 0;
    size_t float_pos = 0;
    uint32_t half_id = 0;
    size_t half_pos = 0;
    bool float_seen_before_half = false;

    // vector count (2..4) -> type id
    std::unordered_map<uint32_t, uint32_t> float_vec_id;
    std::unordered_map<uint32_t, uint32_t> half_vec_id;
    std::unordered_map<uint32_t, uint32_t> id_to_type;

    // Pass 1: discover capabilities, float/half types, and check derivative safety.
    for (size_t i = 5; i < total_words;) {
        const uint32_t header = words[i];
        const uint16_t wc = static_cast<uint16_t>(header >> 16);
        const uint16_t op = static_cast<uint16_t>(header & 0xFFFFu);
        if (wc == 0 || i + wc > total_words) {
            if (out_error) *out_error = "Corrupt SPIR-V instruction length";
            return false;
        }
        if (op == kOpFunction) in_func = true;

        if (!in_func) {
            if (op == kOpCapability && wc >= 2) {
                const uint32_t cap = words[i + 1];
                if (cap == kCapFloat16) has_fp16_cap = true;
                if (IsDerivCap(cap)) has_deriv_cap = true;
            } else if (op == kOpTypeFloat && wc == 3) {
                if (words[i + 2] == 32u) {
                    if (float_id != 0) {
                        if (out_error) *out_error = "Duplicate OpTypeFloat 32";
                        return false;
                    }
                    float_id = words[i + 1];
                    float_pos = i;
                } else if (words[i + 2] == 64u) {
                    has_fp64_type = true;
                } else if (words[i + 2] == 16u) {
                    if (half_id != 0) {
                        if (out_error) *out_error = "Duplicate OpTypeFloat 16";
                        return false;
                    }
                    half_id = words[i + 1];
                    half_pos = i;
                    float_seen_before_half = (float_id != 0);
                }
            } else if (op == kOpTypeVector && wc == 4) {
                if (float_id != 0 && words[i + 2] == float_id) {
                    float_vec_id[words[i + 3]] = words[i + 1];
                } else if (half_id != 0 && words[i + 2] == half_id) {
                    half_vec_id[words[i + 3]] = words[i + 1];
                }
            }
        }
        if (IsRealDerivativeOp(op)) {
            has_deriv_op = true;
        }
        i += wc;
    }

    const bool do_fp16 = patch_fp16 && (has_fp16_cap || half_id != 0);
    const bool do_deriv = strip_deriv && has_deriv_cap;
    if (do_fp16 && has_fp64_type) {
        if (out_error) *out_error = "Module mixes Float16 and Float64; refusing to rewrite OpFConvert";
        return false;
    }
    if (do_deriv && has_deriv_op) {
        if (out_error) *out_error = "Module uses real DPdx/DPdy/implicit-LOD ops; cannot strip derivatives";
        return false;
    }
    if (!do_fp16 && !do_deriv) {
        if (out_stats) *out_stats = stats;
        return true;
    }

    std::unordered_map<uint32_t, uint32_t> type_remap;
    std::unordered_set<uint32_t> removed_type_ids;
    std::unordered_set<uint32_t> half_type_ids;
    std::unordered_set<uint32_t> half_value_ids;
    uint32_t move_float_to_pos = 0; // non-zero when half_id appeared before float_id
    bool emit_float_at_half_pos = false;

    if (do_fp16 && half_id != 0) {
        if (float_id == 0) {
            // Convert the single OpTypeFloat 16 into OpTypeFloat 32 in place.
            float_id = half_id;
        } else {
            type_remap[half_id] = float_id;
            removed_type_ids.insert(half_id);
            half_type_ids.insert(half_id);
            if (!float_seen_before_half && half_pos < float_pos) {
                emit_float_at_half_pos = true;
                move_float_to_pos = float_id;
            }
        }
        for (const auto& [count, vid] : half_vec_id) {
            half_type_ids.insert(vid);
            auto it = float_vec_id.find(count);
            if (it != float_vec_id.end()) {
                type_remap[vid] = it->second;
                removed_type_ids.insert(vid);
            }
            // Otherwise we rewrite this OpTypeVector's component type in place.
        }
    }

    // Pass 2: verify every instruction touching a half type or half value is whitelisted,
    // and record result_id -> original result_type_id for OpFConvert elision.
    if (do_fp16 && half_id != 0) {
        // Re-scan vectors in case half_vec appeared before float_vec in an odd module.
        for (size_t i = 5; i < total_words;) {
            const uint16_t wc = static_cast<uint16_t>(words[i] >> 16);
            const uint16_t op = static_cast<uint16_t>(words[i] & 0xFFFFu);
            if (op == kOpTypeVector && wc == 4 && words[i + 2] == half_id) {
                if (!half_vec_id.count(words[i + 3])) {
                    half_vec_id[words[i + 3]] = words[i + 1];
                    half_type_ids.insert(words[i + 1]);
                    auto it = float_vec_id.find(words[i + 3]);
                    if (it != float_vec_id.end()) {
                        type_remap[words[i + 1]] = it->second;
                        removed_type_ids.insert(words[i + 1]);
                    }
                }
            }
            if (IsTypedResultOp(op) && wc >= 3) {
                id_to_type[words[i + 2]] = words[i + 1];
                if (half_type_ids.count(words[i + 1])) {
                    half_value_ids.insert(words[i + 2]);
                }
            }
            // Safety check for non-whitelisted opcodes.
            if (!IsAllowedHalfOp(op)) {
                if (op == kOpCapability || op == kOpExtension || op == kOpExecutionMode ||
                    op == 11 /*OpExtInstImport*/ || op == 14 /*OpMemoryModel*/ ||
                    op == 15 /*OpEntryPoint*/ || op == 3 /*OpSource*/ ||
                    op == 7 /*OpString*/ || op == 8 /*OpLine*/ || op == 19 /*OpNoLine*/) {
                    i += wc;
                    continue;
                }
                for (uint16_t k = 1; k < wc; ++k) {
                    // Word 4 of OpExtInst is a literal instruction number, not an SSA ID.
                    if (op == kOpExtInst && k == 4) {
                        continue;
                    }
                    const uint32_t operand = words[i + k];
                    if (half_type_ids.count(operand) || half_value_ids.count(operand)) {
                        if (out_error) {
                            *out_error = "Unsupported opcode " + std::to_string(op) +
                                         " uses Float16 type/value";
                        }
                        return false;
                    }
                }
            }
            i += wc;
        }
    }

    auto remap_type = [&](uint32_t t) -> uint32_t {
        auto it = type_remap.find(t);
        return (it != type_remap.end()) ? it->second : t;
    };

    // Pass 3: emit rewritten SPIR-V.
    out_words.clear();
    out_words.reserve(total_words);
    out_words.insert(out_words.end(), words, words + 5);

    for (size_t i = 5; i < total_words;) {
        const uint32_t header = words[i];
        const uint16_t wc = static_cast<uint16_t>(header >> 16);
        const uint16_t op = static_cast<uint16_t>(header & 0xFFFFu);

        if (do_fp16 && op == kOpCapability && wc >= 2 && words[i + 1] == kCapFloat16) {
            stats.stripped_fp16 = true;
            i += wc;
            continue;
        }
        if (do_deriv && op == kOpCapability && wc >= 2 && IsDerivCap(words[i + 1])) {
            stats.stripped_deriv = true;
            i += wc;
            continue;
        }
        if (do_deriv && op == kOpExtension &&
            ExtNameEquals(words + i, wc, "SPV_KHR_compute_shader_derivatives")) {
            stats.stripped_deriv = true;
            i += wc;
            continue;
        }
        if (do_deriv && op == kOpExecutionMode && wc >= 3 && IsDerivExecMode(words[i + 2])) {
            stats.stripped_deriv = true;
            i += wc;
            continue;
        }
        if (do_fp16 && (op == kOpName || op == kOpDecorate) && wc >= 2 &&
            removed_type_ids.count(words[i + 1])) {
            i += wc;
            continue;
        }
        if (do_fp16 && op == kOpTypeFloat && wc == 3) {
            if (words[i + 2] == 16u) {
                if (emit_float_at_half_pos) {
                    out_words.push_back((3u << 16) | kOpTypeFloat);
                    out_words.push_back(float_id);
                    out_words.push_back(32u);
                } else if (float_id == words[i + 1]) {
                    out_words.push_back((3u << 16) | kOpTypeFloat);
                    out_words.push_back(float_id);
                    out_words.push_back(32u);
                }
                stats.stripped_fp16 = true;
                i += wc;
                continue;
            }
            if (emit_float_at_half_pos && words[i + 1] == move_float_to_pos) {
                i += wc;
                continue;
            }
        }
        if (do_fp16 && op == kOpTypeVector && wc == 4 && removed_type_ids.count(words[i + 1])) {
            i += wc;
            continue;
        }
        if (do_fp16 && op == kOpTypeVector && wc == 4 && words[i + 2] == half_id) {
            out_words.push_back(header);
            out_words.push_back(words[i + 1]);
            out_words.push_back(float_id);
            out_words.push_back(words[i + 3]);
            i += wc;
            continue;
        }
        if (do_fp16 && op == kOpConstant && wc == 4 && words[i + 1] == half_id) {
            const uint16_t hbits = static_cast<uint16_t>(words[i + 3] & 0xFFFFu);
            out_words.push_back(header);
            out_words.push_back(float_id);
            out_words.push_back(words[i + 2]);
            out_words.push_back(HalfToFloatBits(hbits));
            ++stats.constants_promoted;
            i += wc;
            continue;
        }
        if (do_fp16 && op == kOpFConvert && wc == 4) {
            // With Float16 eliminated and no Float64 present, every OpFConvert
            // in the module maps FP32 (or vNfloat) to the same FP32 type.
            const uint32_t dst_t = remap_type(words[i + 1]);
            out_words.push_back((4u << 16) | kOpCopyObject);
            out_words.push_back(dst_t);
            out_words.push_back(words[i + 2]);
            out_words.push_back(words[i + 3]);
            ++stats.fconverts_elided;
            i += wc;
            continue;
        }

        const size_t base = out_words.size();
        out_words.insert(out_words.end(), words + i, words + i + wc);
        if (do_fp16 && IsTypedResultOp(op) && wc >= 3) {
            out_words[base + 1] = remap_type(out_words[base + 1]);
        }
        i += wc;
    }

    if (out_stats) *out_stats = stats;
    return true;
}

} // namespace rc::fsr4_patch
