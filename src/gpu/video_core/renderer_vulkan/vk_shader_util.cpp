// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/assert.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

namespace {

constexpr u32 kSpvMagic = 0x07230203u;

enum SpvOp : u32 {
    kOpEntryPoint = 15,
    kOpExecutionMode = 16,
    kOpCapability = 17,
    kOpTypeBool = 20,
    kOpTypeInt = 21,
    kOpTypeFloat = 22,
    kOpTypeVector = 23,
    kOpTypePointer = 32,
    kOpConstant = 43,
    kOpFunction = 54,
    kOpVariable = 59,
    kOpLoad = 61,
    kOpAccessChain = 65,
    kOpDecorate = 71,
    kOpMemberDecorate = 72,
    kOpGroupDecorate = 74,
    kOpCompositeExtract = 81,
    kOpConvertFToU = 109,
    kOpBitcast = 124,
    kOpIAdd = 128,
    kOpIMul = 132,
    kOpLogicalNot = 168,
    kOpShiftRightLogical = 194,
    kOpBitwiseXor = 198,
    kOpBitwiseAnd = 199,
    kOpAtomicUMin = 237,
    kOpAtomicUMax = 239,
    kOpPhi = 245,
    kOpSelectionMerge = 247,
    kOpLabel = 248,
    kOpBranch = 249,
    kOpBranchConditional = 250,
    kOpGroupNonUniformElect = 333,
    kOpGroupNonUniformAllEqual = 336,
    kOpGroupNonUniformUMin = 354,
    kOpGroupNonUniformUMax = 357,
};

constexpr u32 kExecModelFragment = 4u;
constexpr u32 kExecModelGLCompute = 5u;
constexpr u32 kStorageInput = 1u;
constexpr u32 kDecorationBuiltIn = 11u;
constexpr u32 kBuiltInFragCoord = 15u;
constexpr u32 kBuiltInHelperInvocation = 23u;
constexpr u32 kBuiltInWorkgroupId = 26u;
constexpr u32 kBuiltInLocalInvocationId = 27u;
constexpr u32 kCapGroupNonUniform = 61u;
constexpr u32 kCapGroupNonUniformVote = 62u;
constexpr u32 kCapGroupNonUniformArithmetic = 63u;
constexpr u32 kScopeSubgroup = 3u;
constexpr u32 kGroupOpReduce = 0u;

struct SpvInst {
    u32 offset;
    u32 count;
    u32 op;
};

struct AddInfo {
    u32 const_sum{0};
    std::vector<u32> leaves;
};

std::atomic<bool> g_atomic_reduce_cs{false};
std::atomic<bool> g_atomic_reduce_fs{false};

bool IsAtomicReduceEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("RC_ATOMIC_REDUCE");
        return !(env && env[0] == '0' && env[1] == '\0');
    }();
    return enabled;
}

bool HasResultId(u32 op, u32 count) noexcept {
    switch (op) {
    case kOpBitcast:
    case kOpIAdd:
    case kOpIMul:
    case kOpAccessChain:
    case kOpAtomicUMin:
    case kOpAtomicUMax:
    case kOpLoad:
    case kOpConvertFToU:
    case kOpBitwiseAnd:
    case kOpBitwiseXor:
    case kOpShiftRightLogical:
    case kOpCompositeExtract:
    case kOpLogicalNot:
    case kOpPhi:
    case 79:  // OpVectorShuffle
    case 80:  // OpCompositeConstruct
    case 202: // OpBitFieldSExtract
    case 203: // OpBitFieldUExtract
    case 110: // OpConvertFToS
    case 12:  // OpExtInst
        return count >= 3;
    default:
        return false;
    }
}

bool GatherThreadDepIds(const std::vector<SpvInst>& insts, std::span<const u32> code,
                        const std::unordered_set<u32>& roots, std::unordered_set<u32>& out_deps) {
    out_deps = roots;
    bool changed = true;
    while (changed) {
        changed = false;
        for (const auto& ins : insts) {
            if (!HasResultId(ins.op, ins.count)) {
                continue;
            }
            const u32 res = code[ins.offset + 2];
            if (out_deps.contains(res)) {
                continue;
            }
            for (u32 k = 3; k < ins.count; ++k) {
                if (out_deps.contains(code[ins.offset + k])) {
                    out_deps.insert(res);
                    changed = true;
                    break;
                }
            }
        }
    }
    return !out_deps.empty();
}

u32 StripBitcast(u32 id, const std::unordered_map<u32, size_t>& def_idx,
                 const std::vector<SpvInst>& insts, std::span<const u32> code) {
    for (int depth = 0; depth < 4; ++depth) {
        auto it = def_idx.find(id);
        if (it == def_idx.end()) {
            break;
        }
        const auto& ins = insts[it->second];
        if (ins.op == kOpBitcast && ins.count == 4) {
            id = code[ins.offset + 3];
            continue;
        }
        break;
    }
    return id;
}

void FlattenAdd(u32 id, AddInfo& info, const std::unordered_map<u32, u32>& u32_consts,
                const std::unordered_map<u32, size_t>& def_idx,
                const std::vector<SpvInst>& insts, std::span<const u32> code, int depth = 0) {
    if (depth > 16) {
        info.leaves.push_back(id);
        return;
    }
    if (auto cit = u32_consts.find(id); cit != u32_consts.end()) {
        info.const_sum += cit->second;
        return;
    }
    if (auto dit = def_idx.find(id); dit != def_idx.end()) {
        const auto& ins = insts[dit->second];
        if (ins.op == kOpIAdd && ins.count == 5) {
            FlattenAdd(code[ins.offset + 3], info, u32_consts, def_idx, insts, code, depth + 1);
            FlattenAdd(code[ins.offset + 4], info, u32_consts, def_idx, insts, code, depth + 1);
            return;
        }
    }
    info.leaves.push_back(id);
}

void EmitWordInst(std::vector<u32>& dst, u32 op, std::initializer_list<u32> words) {
    const u32 count = static_cast<u32>(words.size() + 1);
    dst.push_back((count << 16) | op);
    for (u32 w : words) {
        dst.push_back(w);
    }
}

} // namespace

bool TryRewriteSliceBoundsAtomics(std::span<const u32> code, std::vector<u32>& out,
                                  bool allow_compute, bool allow_fragment) {
    if (!IsAtomicReduceEnabled() || code.size() < 8 || code[0] != kSpvMagic) {
        return false;
    }
    if (!allow_compute && !allow_fragment) {
        return false;
    }

    std::vector<SpvInst> insts;
    insts.reserve(code.size() / 4);
    for (size_t i = 5; i < code.size();) {
        const u32 count = code[i] >> 16;
        const u32 op = code[i] & 0xFFFFu;
        if (count == 0 || i + count > code.size()) {
            return false;
        }
        insts.push_back(SpvInst{static_cast<u32>(i), count, op});
        i += count;
    }

    // First quick reject: must contain both AtomicUMin and AtomicUMax.
    bool has_umin = false;
    bool has_umax = false;
    for (const auto& ins : insts) {
        has_umin |= (ins.op == kOpAtomicUMin);
        has_umax |= (ins.op == kOpAtomicUMax);
    }
    if (!has_umin || !has_umax) {
        return false;
    }

    u32 exec_model = ~0u;
    size_t entry_point_idx = insts.size();
    size_t last_cap_idx = 0;
    size_t last_dec_idx = 0;
    size_t first_func_idx = insts.size();
    bool has_cap_gnu = false;
    bool has_cap_vote = false;
    bool has_cap_arith = false;

    u32 bool_id = 0;
    u32 u32_id = 0;
    u32 f32_id = 0;
    u32 ptr_in_bool_id = 0;
    u32 wg_id_var = 0;
    u32 frag_coord_var = 0;
    u32 local_id_var = 0;
    u32 helper_var = 0;
    std::unordered_map<u32, u32> builtin_of_var;
    std::unordered_map<u32, u32> u32_consts;
    std::unordered_map<u32, u32> const_id_of_u32;
    std::unordered_map<u32, size_t> def_idx;
    std::unordered_map<u32, u32> use_count;

    for (size_t idx = 0; idx < insts.size(); ++idx) {
        const auto& ins = insts[idx];
        const u32* w = code.data() + ins.offset;
        if (ins.op == kOpCapability && ins.count == 2) {
            last_cap_idx = idx + 1;
            has_cap_gnu |= (w[1] == kCapGroupNonUniform);
            has_cap_vote |= (w[1] == kCapGroupNonUniformVote);
            has_cap_arith |= (w[1] == kCapGroupNonUniformArithmetic);
        } else if (ins.op == kOpEntryPoint && ins.count >= 4) {
            if (entry_point_idx != insts.size()) {
                return false; // single entry point expected
            }
            entry_point_idx = idx;
            exec_model = w[1];
        } else if ((ins.op == kOpDecorate || ins.op == kOpMemberDecorate ||
                    ins.op == kOpGroupDecorate) &&
                   first_func_idx == insts.size()) {
            last_dec_idx = idx + 1;
            if (ins.op == kOpDecorate && ins.count >= 4 && w[2] == kDecorationBuiltIn) {
                builtin_of_var[w[1]] = w[3];
            }
        } else if (ins.op == kOpFunction && first_func_idx == insts.size()) {
            first_func_idx = idx;
        } else if (ins.op == kOpTypeBool && ins.count == 2) {
            bool_id = w[1];
        } else if (ins.op == kOpTypeInt && ins.count == 4 && w[2] == 32 && w[3] == 0) {
            u32_id = w[1];
        } else if (ins.op == kOpTypeFloat && ins.count == 3 && w[2] == 32) {
            f32_id = w[1];
        } else if (ins.op == kOpTypePointer && ins.count == 4 && w[2] == kStorageInput &&
                   bool_id != 0 && w[3] == bool_id) {
            ptr_in_bool_id = w[1];
        } else if (ins.op == kOpConstant && ins.count == 4 && u32_id != 0 && w[1] == u32_id) {
            u32_consts[w[2]] = w[3];
            const_id_of_u32.try_emplace(w[3], w[2]);
        } else if (ins.op == kOpVariable && ins.count >= 4 && w[3] == kStorageInput) {
            if (auto it = builtin_of_var.find(w[2]); it != builtin_of_var.end()) {
                if (it->second == kBuiltInWorkgroupId) {
                    wg_id_var = w[2];
                } else if (it->second == kBuiltInFragCoord) {
                    frag_coord_var = w[2];
                } else if (it->second == kBuiltInLocalInvocationId) {
                    local_id_var = w[2];
                } else if (it->second == kBuiltInHelperInvocation) {
                    helper_var = w[2];
                }
            }
        }

        if (first_func_idx != insts.size() && ins.op != kOpFunction && ins.op != kOpLabel) {
            if (HasResultId(ins.op, ins.count)) {
                def_idx[w[2]] = idx;
                for (u32 k = 3; k < ins.count; ++k) {
                    ++use_count[w[k]];
                }
            } else {
                for (u32 k = 1; k < ins.count; ++k) {
                    ++use_count[w[k]];
                }
            }
        }
    }

    const bool is_compute = (exec_model == kExecModelGLCompute);
    const bool is_fragment = (exec_model == kExecModelFragment);
    if ((is_compute && (!allow_compute || !wg_id_var || !local_id_var)) ||
        (is_fragment && (!allow_fragment || !frag_coord_var || !f32_id)) ||
        (!is_compute && !is_fragment) || !bool_id || !u32_id ||
        first_func_idx == insts.size() || entry_point_idx == insts.size()) {
        return false;
    }

    std::unordered_set<u32> thread_roots;
    if (is_compute) {
        thread_roots.insert(local_id_var);
    } else {
        thread_roots.insert(frag_coord_var);
    }
    std::unordered_set<u32> thread_deps;
    GatherThreadDepIds(insts, code, thread_roots, thread_deps);

    struct MatchedGroup {
        size_t block_label_idx;
        u32 block_label_id;
        size_t insert_after_idx; // index of the 6th atomic
        std::array<size_t, 6> atomic_indices;
        std::array<u32, 6> orig_elem_ids;
        u32 ssbo_var;
        u32 ssbo_idx0;
        u32 ptr_type;
        u32 scope_id;
        u32 sem_id;
        u32 slice_id;
        u32 slice_mul_384_id;
        u32 buf_off_id;
        u32 base_off; // 0 or 384
        std::array<u32, 3> vals;
    };

    struct AtomicCand {
        size_t idx;
        bool is_max;
        u32 ssbo_var;
        u32 ssbo_idx0;
        u32 ptr_type;
        u32 scope_id;
        u32 sem_id;
        u32 elem_id;
        u32 val_id;
        u32 canonical_val;
        AddInfo add;
    };

    std::vector<MatchedGroup> groups;
    std::unordered_set<size_t> remove_indices;

    // Scan basic blocks inside functions.
    size_t cur_label_idx = insts.size();
    u32 cur_label_id = 0;
    std::vector<AtomicCand> block_atomics;

    auto flush_block = [&] {
        if (block_atomics.size() < 6) {
            block_atomics.clear();
            return;
        }
        std::vector<bool> used(block_atomics.size(), false);
        for (size_t i = 0; i < block_atomics.size(); ++i) {
            if (used[i]) {
                continue;
            }
            const auto& a0 = block_atomics[i];
            if (a0.is_max) {
                continue;
            }
            // Try matching a group with same ssbo/leaves and offsets B+{0,64,128,192,256,320}.
            const u32 base_off = a0.add.const_sum;
            if (base_off != 0 && base_off != 384) {
                continue;
            }
            std::array<int, 6> slots = {-1, -1, -1, -1, -1, -1};
            slots[0] = static_cast<int>(i);
            for (size_t j = 0; j < block_atomics.size(); ++j) {
                if (used[j] || j == i) {
                    continue;
                }
                const auto& aj = block_atomics[j];
                if (aj.ssbo_var != a0.ssbo_var || aj.ssbo_idx0 != a0.ssbo_idx0 ||
                    aj.ptr_type != a0.ptr_type || aj.scope_id != a0.scope_id ||
                    aj.sem_id != a0.sem_id || aj.add.leaves != a0.add.leaves) {
                    continue;
                }
                if (aj.add.const_sum < base_off) {
                    continue;
                }
                const u32 rel = aj.add.const_sum - base_off;
                int slot = -1;
                if (!aj.is_max && rel == 0) slot = 0;
                else if (!aj.is_max && rel == 64) slot = 1;
                else if (!aj.is_max && rel == 128) slot = 2;
                else if (aj.is_max && rel == 192) slot = 3;
                else if (aj.is_max && rel == 256) slot = 4;
                else if (aj.is_max && rel == 320) slot = 5;
                if (slot >= 0 && slots[slot] == -1) {
                    slots[slot] = static_cast<int>(j);
                }
            }
            bool complete = true;
            for (int s : slots) {
                if (s < 0) {
                    complete = false;
                    break;
                }
            }
            if (!complete) {
                continue;
            }
            // Min/Max value triples must match (up to bitcast aliases).
            bool vals_match = true;
            for (int k = 0; k < 3; ++k) {
                if (block_atomics[slots[k]].canonical_val !=
                    block_atomics[slots[k + 3]].canonical_val) {
                    vals_match = false;
                    break;
                }
            }
            if (!vals_match) {
                continue;
            }
            // Identify exact slice_mul_384 term and uniform buf_off term among leaves.
            u32 slice_id = 0;
            u32 slice_mul_384 = 0;
            std::vector<u32> other_non_thread;
            for (u32 leaf : a0.add.leaves) {
                bool is_mul384 = false;
                if (auto dit = def_idx.find(leaf); dit != def_idx.end()) {
                    const auto& lins = insts[dit->second];
                    if (lins.op == kOpIMul && lins.count == 5) {
                        const u32 lhs = code[lins.offset + 3];
                        const u32 rhs = code[lins.offset + 4];
                        auto cl = u32_consts.find(lhs);
                        auto cr = u32_consts.find(rhs);
                        if (cr != u32_consts.end() && cr->second == 384) {
                            slice_id = lhs;
                            slice_mul_384 = leaf;
                            is_mul384 = true;
                        } else if (cl != u32_consts.end() && cl->second == 384) {
                            slice_id = rhs;
                            slice_mul_384 = leaf;
                            is_mul384 = true;
                        }
                    }
                }
                if (!is_mul384 && !thread_deps.contains(leaf)) {
                    other_non_thread.push_back(leaf);
                }
            }
            if (!slice_id || !slice_mul_384 || other_non_thread.size() != 1) {
                continue;
            }

            MatchedGroup g{};
            g.block_label_idx = cur_label_idx;
            g.block_label_id = cur_label_id;
            g.insert_after_idx = 0;
            g.ssbo_var = a0.ssbo_var;
            g.ssbo_idx0 = a0.ssbo_idx0;
            g.ptr_type = a0.ptr_type;
            g.scope_id = a0.scope_id;
            g.sem_id = a0.sem_id;
            g.slice_id = slice_id;
            g.slice_mul_384_id = slice_mul_384;
            g.buf_off_id = other_non_thread[0];
            g.base_off = base_off;
            for (int k = 0; k < 6; ++k) {
                const auto& ak = block_atomics[slots[k]];
                g.atomic_indices[k] = ak.idx;
                g.orig_elem_ids[k] = ak.elem_id;
                g.insert_after_idx = std::max(g.insert_after_idx, ak.idx);
                remove_indices.insert(ak.idx);
                used[slots[k]] = true;
            }
            for (int k = 0; k < 3; ++k) {
                g.vals[k] = block_atomics[slots[k]].val_id;
            }
            groups.push_back(g);
        }
        block_atomics.clear();
    };

    for (size_t idx = first_func_idx; idx < insts.size(); ++idx) {
        const auto& ins = insts[idx];
        const u32* w = code.data() + ins.offset;
        if (ins.op == kOpLabel && ins.count == 2) {
            flush_block();
            cur_label_idx = idx;
            cur_label_id = w[1];
            continue;
        }
        if (ins.op == kOpAtomicUMin || ins.op == kOpAtomicUMax) {
            if (ins.count != 7 || w[1] != u32_id) {
                continue;
            }
            // Atomic return value must be unused.
            if (auto uit = use_count.find(w[2]); uit != use_count.end() && uit->second > 0) {
                continue;
            }
            auto ptr_it = def_idx.find(w[3]);
            if (ptr_it == def_idx.end()) {
                continue;
            }
            const auto& pins = insts[ptr_it->second];
            if (pins.op != kOpAccessChain || pins.count != 6) {
                continue;
            }
            const u32* pw = code.data() + pins.offset;
            AddInfo add{};
            FlattenAdd(pw[5], add, u32_consts, def_idx, insts, code);
            std::sort(add.leaves.begin(), add.leaves.end());
            block_atomics.push_back(AtomicCand{
                .idx = idx,
                .is_max = (ins.op == kOpAtomicUMax),
                .ssbo_var = pw[3],
                .ssbo_idx0 = pw[4],
                .ptr_type = pw[1],
                .scope_id = w[4],
                .sem_id = w[5],
                .elem_id = w[6],
                .val_id = w[6],
                .canonical_val = StripBitcast(w[6], def_idx, insts, code),
                .add = std::move(add),
            });
            block_atomics.back().elem_id = pw[5];
        }
    }
    flush_block();

    if (groups.empty()) {
        return false;
    }

    // Also locate existing vector types we need for wg_id / frag_coord.
    u32 u32vec3_id = 0;
    u32 f32vec4_id = 0;
    for (const auto& ins : insts) {
        if (ins.op == kOpTypeVector && ins.count == 4) {
            const u32* w = code.data() + ins.offset;
            if (w[2] == u32_id && w[3] == 3) {
                u32vec3_id = w[1];
            } else if (f32_id != 0 && w[2] == f32_id && w[3] == 4) {
                f32vec4_id = w[1];
            }
        }
    }
    if ((is_compute && !u32vec3_id) || (is_fragment && !f32vec4_id)) {
        return false;
    }

    u32 next_id = code[3];
    auto alloc_id = [&]() { return next_id++; };

    std::vector<u32> extra_decls;
    auto ensure_u32_const = [&](u32 val) -> u32 {
        if (auto it = const_id_of_u32.find(val); it != const_id_of_u32.end()) {
            return it->second;
        }
        const u32 cid = alloc_id();
        const_id_of_u32[val] = cid;
        EmitWordInst(extra_decls, kOpConstant, {u32_id, cid, val});
        return cid;
    };

    const u32 c_scope_sg = ensure_u32_const(kScopeSubgroup);
    const u32 c_7 = ensure_u32_const(7u);
    const u32 c_13 = ensure_u32_const(13u);
    const u32 c_63 = ensure_u32_const(63u);
    const u32 c_2 = is_fragment ? ensure_u32_const(2u) : 0;

    std::array<std::array<u32, 6>, 2> off_consts{};
    for (const auto& g : groups) {
        const size_t bi = (g.base_off == 384) ? 1 : 0;
        static constexpr std::array<u32, 6> kRel = {0, 64, 128, 192, 256, 320};
        for (size_t k = 0; k < 6; ++k) {
            off_consts[bi][k] = ensure_u32_const(g.base_off + kRel[k]);
        }
    }

    bool need_helper_decl = false;
    bool need_helper_ptr = false;
    if (is_fragment && !helper_var) {
        need_helper_decl = true;
        if (!ptr_in_bool_id) {
            ptr_in_bool_id = alloc_id();
            need_helper_ptr = true;
        }
        helper_var = alloc_id();
        if (need_helper_ptr) {
            EmitWordInst(extra_decls, kOpTypePointer, {ptr_in_bool_id, kStorageInput, bool_id});
        }
        EmitWordInst(extra_decls, kOpVariable, {ptr_in_bool_id, helper_var, kStorageInput});
    }

    std::unordered_map<size_t, const MatchedGroup*> insert_map;
    std::unordered_map<u32, u32> block_exit_rename;
    std::unordered_map<size_t, u32> group_merge_id;
    for (size_t gi = 0; gi < groups.size(); ++gi) {
        insert_map[groups[gi].insert_after_idx] = &groups[gi];
        const u32 merge_lbl = alloc_id();
        group_merge_id[groups[gi].insert_after_idx] = merge_lbl;
        block_exit_rename[groups[gi].block_label_id] = merge_lbl;
    }

    out.clear();
    out.reserve(code.size() + groups.size() * 220 + 64);
    out.insert(out.end(), code.begin(), code.begin() + 5);

    for (size_t idx = 0; idx < insts.size(); ++idx) {
        const auto& ins = insts[idx];
        const u32* w = code.data() + ins.offset;

        if (idx == last_cap_idx) {
            if (!has_cap_gnu) {
                EmitWordInst(out, kOpCapability, {kCapGroupNonUniform});
            }
            if (!has_cap_vote) {
                EmitWordInst(out, kOpCapability, {kCapGroupNonUniformVote});
            }
            if (!has_cap_arith) {
                EmitWordInst(out, kOpCapability, {kCapGroupNonUniformArithmetic});
            }
        }
        if (idx == last_dec_idx && need_helper_decl) {
            EmitWordInst(out, kOpDecorate, {helper_var, kDecorationBuiltIn, kBuiltInHelperInvocation});
        }
        if (idx == first_func_idx) {
            out.insert(out.end(), extra_decls.begin(), extra_decls.end());
        }

        if (idx == entry_point_idx && need_helper_decl) {
            const u32 new_count = ins.count + 1;
            out.push_back((new_count << 16) | ins.op);
            out.insert(out.end(), w + 1, w + ins.count);
            out.push_back(helper_var);
            continue;
        }

        if (remove_indices.contains(idx)) {
            if (auto it = insert_map.find(idx); it == insert_map.end()) {
                continue;
            }
        } else {
            if (ins.op == kOpPhi && ins.count >= 5) {
                out.push_back(w[0]);
                out.push_back(w[1]);
                out.push_back(w[2]);
                for (u32 k = 3; k + 1 < ins.count; k += 2) {
                    out.push_back(w[k]);
                    u32 pred = w[k + 1];
                    while (true) {
                        auto rit = block_exit_rename.find(pred);
                        if (rit == block_exit_rename.end()) {
                            break;
                        }
                        pred = rit->second;
                    }
                    out.push_back(pred);
                }
                continue;
            }
            out.insert(out.end(), w, w + ins.count);
        }

        if (auto it = insert_map.find(idx); it != insert_map.end()) {
            const MatchedGroup& g = *it->second;
            const u32 merge_lbl = group_merge_id[idx];
            const size_t bi = (g.base_off == 384) ? 1 : 0;

            u32 inner_lbl = 0;
            u32 outer_end_lbl = merge_lbl;
            if (is_fragment) {
                inner_lbl = alloc_id();
                const u32 is_helper = alloc_id();
                const u32 not_helper = alloc_id();
                EmitWordInst(out, kOpLoad, {bool_id, is_helper, helper_var});
                EmitWordInst(out, kOpLogicalNot, {bool_id, not_helper, is_helper});
                EmitWordInst(out, kOpSelectionMerge, {outer_end_lbl, 0});
                EmitWordInst(out, kOpBranchConditional, {not_helper, inner_lbl, outer_end_lbl});
                EmitWordInst(out, kOpLabel, {inner_lbl});
            }

            const u32 sub_merge = is_fragment ? alloc_id() : merge_lbl;
            const u32 all_eq = alloc_id();
            const u32 fast_lbl = alloc_id();
            const u32 slow_lbl = alloc_id();
            const u32 write_lbl = alloc_id();
            const u32 fast_end = alloc_id();

            EmitWordInst(out, kOpGroupNonUniformAllEqual,
                         {bool_id, all_eq, c_scope_sg, g.slice_mul_384_id});
            EmitWordInst(out, kOpSelectionMerge, {sub_merge, 0});
            EmitWordInst(out, kOpBranchConditional, {all_eq, fast_lbl, slow_lbl});

            // Fast path: uniform slice across active subgroup invocations.
            EmitWordInst(out, kOpLabel, {fast_lbl});
            std::array<u32, 6> reduced{};
            for (size_t k = 0; k < 3; ++k) {
                reduced[k] = alloc_id();
                EmitWordInst(out, kOpGroupNonUniformUMin,
                             {u32_id, reduced[k], c_scope_sg, kGroupOpReduce, g.vals[k]});
            }
            for (size_t k = 0; k < 3; ++k) {
                reduced[3 + k] = alloc_id();
                EmitWordInst(out, kOpGroupNonUniformUMax,
                             {u32_id, reduced[3 + k], c_scope_sg, kGroupOpReduce, g.vals[k]});
            }
            const u32 elect = alloc_id();
            EmitWordInst(out, kOpGroupNonUniformElect, {bool_id, elect, c_scope_sg});
            EmitWordInst(out, kOpSelectionMerge, {fast_end, 0});
            EmitWordInst(out, kOpBranchConditional, {elect, write_lbl, fast_end});

            EmitWordInst(out, kOpLabel, {write_lbl});
            u32 tx = 0;
            u32 ty = 0;
            if (is_compute) {
                const u32 wg = alloc_id();
                tx = alloc_id();
                ty = alloc_id();
                EmitWordInst(out, kOpLoad, {u32vec3_id, wg, wg_id_var});
                EmitWordInst(out, kOpCompositeExtract, {u32_id, tx, wg, 0});
                EmitWordInst(out, kOpCompositeExtract, {u32_id, ty, wg, 1});
            } else {
                const u32 fc = alloc_id();
                const u32 fcx = alloc_id();
                const u32 fcy = alloc_id();
                const u32 ux = alloc_id();
                const u32 uy = alloc_id();
                tx = alloc_id();
                ty = alloc_id();
                EmitWordInst(out, kOpLoad, {f32vec4_id, fc, frag_coord_var});
                EmitWordInst(out, kOpCompositeExtract, {f32_id, fcx, fc, 0});
                EmitWordInst(out, kOpCompositeExtract, {f32_id, fcy, fc, 1});
                EmitWordInst(out, kOpConvertFToU, {u32_id, ux, fcx});
                EmitWordInst(out, kOpConvertFToU, {u32_id, uy, fcy});
                EmitWordInst(out, kOpShiftRightLogical, {u32_id, tx, ux, c_2});
                EmitWordInst(out, kOpShiftRightLogical, {u32_id, ty, uy, c_2});
            }
            const u32 hx = alloc_id();
            const u32 hy = alloc_id();
            const u32 hxy = alloc_id();
            const u32 hxyz = alloc_id();
            const u32 spread = alloc_id();
            const u32 sb0 = alloc_id();
            const u32 spread_base = alloc_id();
            EmitWordInst(out, kOpIMul, {u32_id, hx, tx, c_7});
            EmitWordInst(out, kOpIMul, {u32_id, hy, ty, c_13});
            EmitWordInst(out, kOpBitwiseXor, {u32_id, hxy, hx, hy});
            EmitWordInst(out, kOpBitwiseXor, {u32_id, hxyz, hxy, g.slice_id});
            EmitWordInst(out, kOpBitwiseAnd, {u32_id, spread, hxyz, c_63});
            EmitWordInst(out, kOpIAdd, {u32_id, sb0, g.slice_mul_384_id, spread});
            EmitWordInst(out, kOpIAdd, {u32_id, spread_base, sb0, g.buf_off_id});

            for (size_t k = 0; k < 6; ++k) {
                const u32 elem = (g.base_off == 0 && k == 0) ? spread_base : alloc_id();
                if (elem != spread_base) {
                    EmitWordInst(out, kOpIAdd, {u32_id, elem, spread_base, off_consts[bi][k]});
                }
                const u32 ptr = alloc_id();
                const u32 res = alloc_id();
                EmitWordInst(out, kOpAccessChain, {g.ptr_type, ptr, g.ssbo_var, g.ssbo_idx0, elem});
                EmitWordInst(out, k < 3 ? kOpAtomicUMin : kOpAtomicUMax,
                             {u32_id, res, ptr, g.scope_id, g.sem_id, reduced[k]});
            }
            EmitWordInst(out, kOpBranch, {fast_end});

            EmitWordInst(out, kOpLabel, {fast_end});
            EmitWordInst(out, kOpBranch, {sub_merge});

            // Slow path: mixed slices in a wave — run original 6 atomics.
            EmitWordInst(out, kOpLabel, {slow_lbl});
            for (size_t k = 0; k < 6; ++k) {
                const u32 ptr = alloc_id();
                const u32 res = alloc_id();
                EmitWordInst(out, kOpAccessChain,
                             {g.ptr_type, ptr, g.ssbo_var, g.ssbo_idx0, g.orig_elem_ids[k]});
                EmitWordInst(out, k < 3 ? kOpAtomicUMin : kOpAtomicUMax,
                             {u32_id, res, ptr, g.scope_id, g.sem_id, g.vals[k % 3]});
            }
            EmitWordInst(out, kOpBranch, {sub_merge});

            if (is_fragment) {
                EmitWordInst(out, kOpLabel, {sub_merge});
                EmitWordInst(out, kOpBranch, {outer_end_lbl});
            }
            EmitWordInst(out, kOpLabel, {merge_lbl});
        }
    }

    out[3] = next_id;
    return true;
}

void ConfigureAtomicReduce(bool allow_compute, bool allow_fragment) noexcept {
    g_atomic_reduce_cs.store(allow_compute, std::memory_order_release);
    g_atomic_reduce_fs.store(allow_fragment, std::memory_order_release);
}

vk::ShaderModule CompileSPV(std::span<const u32> code, vk::Device device) {
    std::vector<u32> opt_spv;
    const bool allow_cs = g_atomic_reduce_cs.load(std::memory_order_acquire);
    const bool allow_fs = g_atomic_reduce_fs.load(std::memory_order_acquire);
    if ((allow_cs || allow_fs) &&
        TryRewriteSliceBoundsAtomics(code, opt_spv, allow_cs, allow_fs)) {
        std::fprintf(stderr, "[Perf] ATOMIC_REDUCE rewritten %zu -> %zu words\n",
                     code.size(), opt_spv.size());
        code = opt_spv;
    }
    const vk::ShaderModuleCreateInfo shader_info = {
        .codeSize = code.size() * sizeof(u32),
        .pCode = code.data(),
    };

    auto [module_result, module] = device.createShaderModule(shader_info);
    ASSERT_MSG(module_result == vk::Result::eSuccess, "Failed to compile SPIR-V shader: {}",
               vk::to_string(module_result));
    return module;
}

} // namespace Vulkan
