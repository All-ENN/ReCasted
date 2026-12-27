// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <ranges>
#include <thread>
#include <xxhash.h>

#include "common/elf_info.h"
#include "common/hash.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/cache_storage.h"
#include "video_core/precompile/precompile_manager.h"
#include "video_core/precompile/precompile_splash.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_async_compiler.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/skipcache/skipcache.h"

namespace Vulkan {

namespace Skipcache = VideoCore::Skipcache;

using Shader::HwStage;
using Shader::Output;
using Shader::SwStage;

namespace {

double NsToMs(u64 ns) noexcept {
    return static_cast<double>(ns) * 1e-6;
}

std::filesystem::path ResolveVkPipelineCachePath() {
    const char* env = std::getenv("RC_VK_PIPELINE_CACHE_FILE");
    if (!env) {
        env = std::getenv("BB_VK_PIPELINE_CACHE_FILE");
    }
    if (env && env[0] != '\0') {
        return std::filesystem::path{env};
    }
    const auto& game_info = Common::ElfInfo::Instance();
    std::string serial{game_info.GameSerial()};
    if (serial.empty()) {
        serial = "CUSA01073";
    }
    return Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
           (serial + "_vk_pipeline.bin");
}

u32 ResolveAsyncWorkerCount(u32 requested) noexcept {
    if (requested != 0) {
        return std::clamp(requested, 1u, 8u);
    }
    const u32 hw = std::thread::hardware_concurrency();
    return hw == 0 ? 2u : std::clamp(hw / 4u, 2u, 4u);
}

std::unique_ptr<Shader::Info> CloneStageInfoSnapshot(
    const Shader::Info& src, std::array<u32, Shader::NUM_USER_DATA_REGS>& ud_out,
    bool capture_fetch) {
    auto copy = std::make_unique<Shader::Info>(src);
    const size_t n = std::min<size_t>(src.user_data.size(), ud_out.size());
    if (n > 0) {
        std::copy_n(src.user_data.data(), n, ud_out.data());
    }
    copy->user_data = std::span<const u32>{ud_out.data(), n};
    if (copy->srt_info.walker_func) {
        copy->flat_ud = copy->flattened_ud_buf.data();
    } else {
        copy->flat_ud = copy->user_data.data();
    }
    if (capture_fetch && src.sw_stage == Shader::SwStage::Vertex) {
        Shader::Gcn::CaptureFetchSnapshot(*copy);
    }
    return copy;
}

std::unique_ptr<Shader::StageCompileSession> CaptureStageSessionAsync(
    Shader::HwStage hw_stage, Shader::SwStage l_stage, const Shader::ShaderParams& params,
    const Shader::RuntimeInfo& ri, const Shader::Profile& profile, bool prof_enabled,
    u64& out_fe_ns) {
    const auto t0 = prof_enabled ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
    auto session = std::make_unique<Shader::StageCompileSession>(hw_stage, l_stage, params, ri);
    Shader::TranslateProgramBegin(params.code, *session, profile);
    if (l_stage == Shader::SwStage::Vertex) {
        Shader::Gcn::CaptureFetchSnapshot(session->info);
    }
    if (prof_enabled) {
        out_fe_ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                                 t0)
                .count());
    } else {
        out_fe_ns = 0;
    }
    return session;
}

template <typename StageT>
void SnapshotAsyncStageInputs(StageT& st, const Shader::ShaderParams& params,
                              const Shader::RuntimeInfo& ri) {
    st.pgm_base = params.Base();
    st.code_span = params.code;
    const size_t n = std::min<size_t>(params.user_data.size(), st.user_data_copy.size());
    if (n > 0) {
        std::copy_n(params.user_data.data(), n, st.user_data_copy.data());
    }
    st.runtime_info_copy = ri;
}

void FormatStageMask(u32 mask, char* buf, size_t cap) noexcept {
    static constexpr std::array<std::pair<Shader::SwStage, const char*>, 6> kStageNames = {{
        {Shader::SwStage::Vertex, "VS"},
        {Shader::SwStage::TessellationControl, "HS"},
        {Shader::SwStage::TessellationEval, "DS"},
        {Shader::SwStage::Geometry, "GS"},
        {Shader::SwStage::Fragment, "PS"},
        {Shader::SwStage::Compute, "CS"},
    }};
    size_t pos = 0;
    for (const auto& [st, name] : kStageNames) {
        if ((mask & (1u << static_cast<u32>(st))) == 0) {
            continue;
        }
        const int n = std::snprintf(buf + pos, cap - pos, "%s%s", pos == 0 ? "" : "+", name);
        if (n <= 0 || static_cast<size_t>(n) >= cap - pos) {
            break;
        }
        pos += static_cast<size_t>(n);
    }
    if (pos == 0 && cap > 0) {
        std::snprintf(buf, cap, "-");
    }
}

// Hash only the header plus the stage-active union member: RuntimeInfo::operator== switches on
// stage and compares just that member, so header+active is a superset of what equality reads and
// can only over-discriminate, and hashing the whole struct would run past XXH3's midsize cutoff
// into hashLong for union bytes equality never reads. Lengths come from sizeof only: MSVC packs
// FragmentRuntimeInfo's bitfields differently, so literals would be wrong there.
u64 RuntimeInfoProxyHash(const Shader::RuntimeInfo& ri) noexcept {
    // Not offsetof: the union members inherit, making RuntimeInfo
    // non-standard-layout, where offsetof is only conditionally supported.
    // The pointer differences fold to the same constants.
    const auto off = [&ri](const void* p) {
        return static_cast<size_t>(reinterpret_cast<const char*>(p) -
                                   reinterpret_cast<const char*>(&ri));
    };
    const size_t sw_off = off(&ri.sw);
    const size_t hw_off = off(&ri.hw);
    // Exactly the bytes HasSameSwInfo and HasSameHwInfo read: a stage whose
    // switch falls to the default compares no union bytes at all, so hashing
    // them would only turn a repeat into a miss on whatever garbage the union
    // happened to hold.
    size_t sw_active = 0;
    switch (ri.sw_stage) {
    case Shader::SwStage::Vertex:
        sw_active = sizeof(Shader::SwVertexRuntimeInfo);
        break;
    case Shader::SwStage::TessellationControl:
        sw_active = sizeof(Shader::SwTessControlRuntimeInfo);
        break;
    case Shader::SwStage::TessellationEval:
        sw_active = sizeof(Shader::SwTessEvalRuntimeInfo);
        break;
    default:
        break;
    }
    size_t hw_active = 0;
    switch (ri.hw_stage) {
    case Shader::HwStage::Local:
        hw_active = sizeof(Shader::HwLocalRuntimeInfo);
        break;
    case Shader::HwStage::Export:
        hw_active = sizeof(Shader::HwExportRuntimeInfo);
        break;
    case Shader::HwStage::Geometry:
        hw_active = sizeof(Shader::HwGeometryRuntimeInfo);
        break;
    case Shader::HwStage::Vertex:
        hw_active = sizeof(Shader::HwVertexRuntimeInfo);
        break;
    case Shader::HwStage::Fragment:
        hw_active = sizeof(Shader::HwFragmentRuntimeInfo);
        break;
    case Shader::HwStage::Compute:
        hw_active = sizeof(Shader::HwComputeRuntimeInfo);
        break;
    default:
        break;
    }
    const auto* base = reinterpret_cast<const u8*>(&ri);
    // The header hash covers both stages, so equal active bytes under
    // different stages (and therefore different lengths) cannot collide.
    const u64 h_header = XXH3_64bits(base, sw_off);
    const u64 h_sw = XXH3_64bits(base + sw_off, sw_active);
    const u64 h_hw = XXH3_64bits(base + hw_off, hw_active);
    return h_header ^ (h_sw * 0x9E3779B97F4A7C15ull) ^ (h_hw * 0xC2B2AE3D27D4EB4Full);
}

// Sharp bit masks for the canonical key, derived from the fields
// StageSpecialization::Rebuild reads by setting them on a zeroed sharp.
struct SpecSharpMasks {
    std::array<u64, 2> buffer;
    u64 attrib;
    std::array<u64, 2> image;
    u64 fmask;
    u64 sampler;
};

// Gather image and buffer reads outside the in-place arm this window: slow
// ones assembled through Fetch, const buffers keyed as zero without
// assembling. Drained by DumpSharpReadStats.
u64 sharp_gather_slow_reads = 0;
u64 sharp_gather_slow_buffers = 0;
u64 sharp_gather_const_buffers = 0;

const SpecSharpMasks kSpecSharpMasks = [] {
    // Not const: a constant here would be diagnosed as a truncating store.
    u64 ones = ~u64{0};
    SpecSharpMasks m{};
    AmdGpu::Buffer b{};
    b.stride = ones;
    b.swizzle_enable = ones;
    b.dst_sel_x = ones;
    b.dst_sel_y = ones;
    b.dst_sel_z = ones;
    b.dst_sel_w = ones;
    b.num_format = ones;
    b.data_format = ones;
    b.element_size = ones;
    b.index_stride = ones;
    m.buffer = std::bit_cast<std::array<u64, 2>>(b);
    AmdGpu::Buffer a{};
    a.dst_sel_x = ones;
    a.dst_sel_y = ones;
    a.dst_sel_z = ones;
    a.dst_sel_w = ones;
    a.num_format = ones;
    a.data_format = ones;
    m.attrib = std::bit_cast<std::array<u64, 2>>(a)[1];
    AmdGpu::Image i{};
    i.data_format = ones;
    i.num_format = ones;
    i.dst_sel_x = ones;
    i.dst_sel_y = ones;
    i.dst_sel_z = ones;
    i.dst_sel_w = ones;
    i.base_level = ones;
    i.last_level = ones;
    i.type = ones;
    const auto iw = std::bit_cast<std::array<u64, 4>>(i);
    m.image = {iw[0], iw[1]};
    AmdGpu::Image f{};
    f.width = ones;
    f.height = ones;
    m.fmask = std::bit_cast<std::array<u64, 4>>(f)[1];
    AmdGpu::Sampler smp{};
    smp.force_unnormalized.Assign(1);
    smp.force_degamma.Assign(1);
    m.sampler = smp.raw0;
    return m;
}();

// Worst case: the bindings word + ri hash + every descriptor list + fetch address +
// 32 attributes, each list followed by its validity word. 32 attributes is an assumption, not
// a cap enforced here (the attribute list is a guest-parsed vector).
static_assert(sizeof(Shader::Backend::Bindings) == 8,
              "the unaligned bindings write must match the aligned word");
constexpr size_t SpecKeyMaxBytes = 8 + 8 + Shader::NUM_BUFFERS * 16 + Shader::NUM_IMAGES * 16 +
                                   Shader::NUM_FMASKS * 8 + Shader::NUM_SAMPLERS * 8 + 5 * 8 + 8 +
                                   32 * 8;
static_assert(SpecKeyMaxBytes <= 4096, "the key scratch member must hold a whole key");
static_assert(Shader::NUM_BUFFERS <= 64 && Shader::NUM_IMAGES <= 64 && Shader::NUM_FMASKS <= 64 &&
                  Shader::NUM_SAMPLERS <= 64,
              "the per-section validity word holds one bit per descriptor");

// Copies src over dst and returns the OR of every differing word, so a slot
// compare and its refill are one pass. n is a multiple of 4.
SHAD_FORCE_INLINE u64 FoldWords(u8* __restrict dst, const u8* __restrict src, size_t n) noexcept {
    u64 diff = 0;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        u64 a, b;
        std::memcpy(&a, src + i, 8);
        std::memcpy(&b, dst + i, 8);
        diff |= a ^ b;
        std::memcpy(dst + i, &a, 8);
    }
    if (i < n) {
        u32 a, b;
        std::memcpy(&a, src + i, 4);
        std::memcpy(&b, dst + i, 4);
        diff |= a ^ b;
        std::memcpy(dst + i, &a, 4);
    }
    return diff;
}

// Packs the canonical key; an invalid sharp contributes only its cleared
// validity bit, as the specialization skips it. The vertex attribute layout
// comes from a stored permutation's fetch data; returns 0 while none carries
// it, which sends the call to the full resolve.
// The fused form writes the key over the compare slot it is compared with
// and folds the differing-word OR into the same pass; buf is then a heap
// member, so it is declared free of aliases with the sharps it reads.
template <bool Fold>
size_t GatherSpecKeyImpl(const Shader::Info& info, const Program& program, u64 ri_fp_hash,
                         const Shader::Backend::Bindings& start, u8* __restrict buf, bool aligned,
                         u64* diff_out) noexcept {
    const auto& m = kSpecSharpMasks;
    size_t len = 0;
    [[maybe_unused]] u64 diff = 0;
    const auto put = [&](const void* p, size_t n) noexcept {
        if constexpr (Fold) {
            diff |= FoldWords(buf + len, static_cast<const u8*>(p), n);
        } else {
            std::memcpy(buf + len, p, n);
        }
        len += n;
    };
    if (aligned) {
        // Every key word starts on an 8-byte boundary, so the fold's loads
        // forward from the gather's stores.
        const u64 w0 = u64{start.unified} | (u64{start.buffer} << 32);
        put(&w0, sizeof(w0));
    } else {
        put(&start, sizeof(start));
    }
    put(&ri_fp_hash, sizeof(ri_fp_hash));
    u64 valid = 0;
    u32 n = 0;
    for (const auto& d : info.buffers) {
        u64 w0;
        u64 w1;
        if (d.sharp_fetch.direct) [[likely]] {
            // In place and word by word: a 16-byte copy into a temporary is
            // stored as one vector and reloaded as two scalars, and the upper
            // reload cannot forward from that store. The type bits are the
            // Valid() test GetSharp makes; its Null() carries no records, so
            // an invalid sharp keys as zero words on both paths.
            const u32* src = info.flat_ud + d.sharp_fetch.offsets[0];
            std::memcpy(&w0, src, sizeof(w0));
            std::memcpy(&w1, src + 2, sizeof(w1));
            if ((w1 >> 62) != 0) [[unlikely]] {
                w1 = 0;
            }
        } else if (d.sharp_fetch.load_mask == 0 && d.post_op == Shader::SharpFetchPostOp::None &&
                   (d.sharp_fetch.immediates[0] | d.sharp_fetch.immediates[1] |
                    d.sharp_fetch.immediates[2] | d.sharp_fetch.immediates[3]) == 0) {
            // No dword is loaded and none is set, so num_records is 0 whether
            // the sharp assembles as zero or as Null; keep is 0 and the words
            // fold as zero.
            ++sharp_gather_const_buffers;
            w0 = 0;
            w1 = 0;
        } else {
            ++sharp_gather_slow_buffers;
            const auto w = std::bit_cast<std::array<u64, 2>>(d.GetSharp(info));
            w0 = w[0];
            w1 = w[1];
        }
        const u64 keep = (w1 & 0xFFFFFFFFu) != 0 ? ~u64{0} : 0;
        valid |= (keep & 1) << n++;
        const std::array<u64, 2> w{w0 & m.buffer[0] & keep, w1 & m.buffer[1] & keep};
        put(&w, sizeof(w));
    }
    put(&valid, sizeof(valid));
    valid = 0;
    n = 0;
    AmdGpu::Image image_scratch{};
    for (const auto& d : info.images) {
        if (!d.sharp_fetch.direct) [[unlikely]] {
            ++sharp_gather_slow_reads;
        }
        const AmdGpu::Image& s = d.GetSharpRef(info, image_scratch);
        const u64 keep = s.base_address != 0 ? ~u64{0} : 0;
        valid |= (keep & 1) << n++;
        const auto iw = std::bit_cast<std::array<u64, 4>>(s);
        const std::array<u64, 2> w{iw[0] & m.image[0] & keep, iw[1] & m.image[1] & keep};
        put(&w, sizeof(w));
    }
    put(&valid, sizeof(valid));
    valid = 0;
    n = 0;
    for (const auto& d : info.fmasks) {
        const AmdGpu::Image s = d.GetSharp(info);
        const u64 keep = s.base_address != 0 ? ~u64{0} : 0;
        valid |= (keep & 1) << n++;
        const u64 w = std::bit_cast<std::array<u64, 4>>(s)[1] & m.fmask & keep;
        put(&w, sizeof(w));
    }
    put(&valid, sizeof(valid));
    valid = 0;
    n = 0;
    for (const auto& d : info.samplers) {
        u64 raw0;
        u64 raw1;
        if (d.sharp_fetch.direct) [[likely]] {
            const u32* src = info.flat_ud + d.sharp_fetch.offsets[0];
            std::memcpy(&raw0, src, sizeof(raw0));
            std::memcpy(&raw1, src + 2, sizeof(raw1));
        } else {
            const AmdGpu::Sampler s = d.GetSharp(info);
            raw0 = s.raw0;
            raw1 = s.raw1;
        }
        const u64 keep = (raw0 | raw1) != 0 ? ~u64{0} : 0;
        valid |= (keep & 1) << n++;
        const u64 w = raw0 & m.sampler & keep;
        put(&w, sizeof(w));
    }
    put(&valid, sizeof(valid));
    if (info.hw_stage == Shader::HwStage::Vertex && info.has_fetch_shader) {
        if (program.fetch_mask == 0) {
            if constexpr (Fold) {
                *diff_out = diff;
            }
            return 0;
        }
        const auto& fetch =
            program.modules[std::countr_zero(program.fetch_mask)].spec.fetch_shader_data;
        u64 fetch_addr = 0;
        std::memcpy(&fetch_addr, &info.user_data[info.fetch_shader_sgpr_base], sizeof(fetch_addr));
        put(&fetch_addr, sizeof(fetch_addr));
        valid = 0;
        n = 0;
        for (const auto& a : fetch.attributes) {
            const AmdGpu::Buffer s = a.GetSharp(info);
            const u64 keep = s.num_records != 0 ? ~u64{0} : 0;
            valid |= (keep & 1) << n++;
            const u64 w = std::bit_cast<std::array<u64, 2>>(s)[1] & m.attrib & keep;
            put(&w, sizeof(w));
        }
        put(&valid, sizeof(valid));
    }
    if constexpr (Fold) {
        *diff_out = diff;
    }
    return len;
}

SHAD_NO_INLINE size_t GatherSpecKey(const Shader::Info& info, const Program& program,
                                    u64 ri_fp_hash, const Shader::Backend::Bindings& start, u8* buf,
                                    bool aligned) noexcept {
    return GatherSpecKeyImpl<false>(info, program, ri_fp_hash, start, buf, aligned, nullptr);
}

// The slot compare and its refill in one pass.
SHAD_NO_INLINE u64 FoldKeyIntoSlot(u8* __restrict dst, const u8* __restrict src,
                                   size_t len) noexcept {
    return FoldWords(dst, src, len);
}

// One past the highest flat-buffer dword this sharp can read. A direct read takes N consecutive
// dwords from offsets[0]; otherwise Fetch reads the offsets[i] dwords (a SingleLoad run is exactly
// those) and bails on UNKNOWN.
template <typename Sf>
u32 SharpFetchTopDw(const Sf& sf) noexcept {
    if (sf.direct) {
        return u32{sf.offsets[0]} + static_cast<u32>(Sf::N);
    }
    u32 top = 0;
    for (u32 i = 0; i < Sf::N; ++i) {
        if (sf.offsets[i] == Shader::UNKNOWN_LOCATION) {
            continue;
        }
        const u32 end = u32{sf.offsets[i]} + 1;
        top = end > top ? end : top;
    }
    return top;
}

// One past the highest flat-buffer dword any descriptor section of the specialization key can
// read for this program. The passes place every offset inside the flat window by construction
// (flatten_extended_userdata_pass sets flattened_bufsize_dw from the last destination), but
// nothing asserts it, and the gather-input memo turns a stray read into a wrong permutation
// rather than a garbage key - so the memo only arms when this bound is inside the record.
u32 ComputeSharpTopDw(const Shader::Info& info) noexcept {
    u32 top = 0;
    const auto raise = [&](u32 v) noexcept { top = v > top ? v : top; };
    for (const auto& d : info.buffers) {
        raise(SharpFetchTopDw(d.sharp_fetch));
    }
    for (const auto& d : info.images) {
        raise(SharpFetchTopDw(d.sharp_fetch));
    }
    for (const auto& d : info.samplers) {
        raise(SharpFetchTopDw(d.sharp_fetch));
        // The aniso post-op reads one more dword of the paired T#.
        if (d.post_op == Shader::SharpFetchPostOp::DisableAnisoIfSingleLod &&
            d.post_op_tsharp_dw3_off != Shader::UNKNOWN_LOCATION) {
            raise(u32{d.post_op_tsharp_dw3_off} + 1);
        }
    }
    for (const auto& d : info.fmasks) {
        // ReadUdSharp<Image>: a whole 8-dword T# in place.
        raise(u32{d.sharp_idx} + static_cast<u32>(sizeof(AmdGpu::Image) / sizeof(u32)));
    }
    return top;
}

// Per-Program verdict, computed once: may the memo's record stand in for every flat-buffer byte
// the key's descriptor sections read? Also caps the recorded window at kGatherMemoDw so the
// probe's compare stays bounded while the logged dw= is still unknown.
bool GatherMemoWindowOk(Program& program, const Shader::Info& info, u32 flat_dw) noexcept {
    if (program.gim_window == 0) {
        const u32 top = ComputeSharpTopDw(info);
        program.gim_window = (top <= flat_dw && flat_dw <= kGatherMemoDw) ? 1 : 2;
    }
    return program.gim_window == 1;
}

// Address-independent specialization fingerprint over the per-draw spec inputs (runtime_info
// hash, binding start, every bound sharp) with base_address zeroed, so a pointer re-emit hashes
// identically. A superset of the spec identity: it can only over-discriminate, never wrongly
// reuse. Callers exclude HS/DS (their spec folds tess constant-buffer contents read from guest
// memory). ri_bytes_hash is the raw-byte hash of the stage's persistent RuntimeInfo member.
SHAD_NO_INLINE u64 ComputeSpecProxyFp(const Shader::Info& info,
                                      const Shader::Gcn::FetchShaderData& fetch_data,
                                      u64 ri_bytes_hash,
                                      const Shader::Backend::Bindings& start) noexcept {
    u64 h = 0x84222325cbf29ce4ULL;
    const auto mix = [&](u64 v) noexcept { h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); };
    // Batched gather: one XXH3 over every sharp instead of one call per sharp.
    // Worst case: 12 B bindings + 40*16 + 64*32 + 8*32 + 16*16 sharps + VS attribute sharps.
    // 4096 covers it with headroom for 32 attrs.
    alignas(16) u8 buf[4096];
    size_t len = 0;
    const auto put = [&](const void* p, size_t n) noexcept {
        std::memcpy(buf + len, p, n);
        len += n;
    };
    const size_t attrib_bytes = (info.hw_stage == Shader::HwStage::Vertex && !fetch_data.Empty())
                                    ? fetch_data.attributes.size() * sizeof(AmdGpu::Buffer)
                                    : 0;
    const size_t needed = sizeof(start) + info.buffers.size() * sizeof(AmdGpu::Buffer) +
                          info.images.size() * sizeof(AmdGpu::Image) +
                          info.fmasks.size() * sizeof(AmdGpu::Image) +
                          info.samplers.size() * sizeof(AmdGpu::Sampler) + attrib_bytes;
    // Image/fmask validity IS base_address != 0, and the spec bitset branches
    // on it, so zeroing the address must not erase it: fold a per-sharp
    // validity bit or two T#s differing only in valid-vs-null alias to one fp
    // and a hit returns the wrong permutation. Buffer validity is num_records,
    // which stays in the hashed bytes.
    u64 vmask = 0;
    u32 vidx = 0;
    const auto mix_valid = [&](bool valid) noexcept {
        vmask |= static_cast<u64>(valid) << (vidx++ & 63);
    };
    if (needed <= sizeof(buf)) [[likely]] {
        put(&start, sizeof(start));
        for (const auto& d : info.buffers) {
            AmdGpu::Buffer s = d.GetSharp(info);
            s.base_address = 0;
            put(&s, sizeof(s));
        }
        for (const auto& d : info.images) {
            AmdGpu::Image s = d.GetSharp(info);
            mix_valid(s.base_address != 0);
            s.base_address = 0;
            put(&s, sizeof(s));
        }
        for (const auto& d : info.fmasks) {
            AmdGpu::Image s = d.GetSharp(info);
            mix_valid(s.base_address != 0);
            s.base_address = 0;
            put(&s, sizeof(s));
        }
        for (const auto& d : info.samplers) {
            AmdGpu::Sampler s = d.GetSharp(info);
            put(&s, sizeof(s));
        }
        // vs_attribs are specialized only for the Vertex stage (see StageSpecialization);
        // fold the vertex-buffer sharps that feed them.
        if (attrib_bytes != 0) {
            for (const auto& a : fetch_data.attributes) {
                AmdGpu::Buffer s = a.GetSharp(info);
                s.base_address = 0;
                put(&s, sizeof(s));
            }
        }
        mix(ri_bytes_hash);
        mix(vmask);
        mix(XXH3_64bits(buf, len));
        return h ? h : 1ULL;
    }
    // Per-sharp overflow fallback (an absurd attribute count); counts are Program-static, so
    // the chosen form stays consistent for this Program.
    mix(ri_bytes_hash);
    mix(XXH3_64bits(&start, sizeof(start)));
    for (const auto& d : info.buffers) {
        AmdGpu::Buffer s = d.GetSharp(info);
        s.base_address = 0;
        mix(XXH3_64bits(&s, sizeof(s)));
    }
    for (const auto& d : info.images) {
        AmdGpu::Image s = d.GetSharp(info);
        mix_valid(s.base_address != 0);
        s.base_address = 0;
        mix(XXH3_64bits(&s, sizeof(s)));
    }
    for (const auto& d : info.fmasks) {
        AmdGpu::Image s = d.GetSharp(info);
        mix_valid(s.base_address != 0);
        s.base_address = 0;
        mix(XXH3_64bits(&s, sizeof(s)));
    }
    for (const auto& d : info.samplers) {
        AmdGpu::Sampler s = d.GetSharp(info);
        mix(XXH3_64bits(&s, sizeof(s)));
    }
    if (info.hw_stage == Shader::HwStage::Vertex && !fetch_data.Empty()) {
        for (const auto& a : fetch_data.attributes) {
            AmdGpu::Buffer s = a.GetSharp(info);
            s.base_address = 0;
            mix(XXH3_64bits(&s, sizeof(s)));
        }
    }
    mix(vmask);
    return h ? h : 1ULL;
}

} // namespace

constexpr static auto SpirvVersion1_6 = 0x00010600U;

constexpr static std::array DescriptorHeapSizes = {
    vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 512},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 1024},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampler, 1024},
};

static u32 MapOutputs(std::span<Shader::OutputMap, 3> outputs, const AmdGpu::VsOutputControl& ctl) {
    u32 num_outputs = 0;

    if (ctl.vs_out_misc_enable) {
        auto& misc_vec = outputs[num_outputs++];
        misc_vec[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
        misc_vec[1] = ctl.use_vtx_edge_flag
                          ? Output::EdgeFlag
                          : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
        misc_vec[2] =
            ctl.use_vtx_kill_flag
                ? Output::KillFlag
                : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex : Output::None);
        misc_vec[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
    }

    if (ctl.vs_out_ccdist0_enable) {
        auto& ccdist0 = outputs[num_outputs++];
        ccdist0[0] = ctl.IsClipDistEnabled(0)
                         ? Output::ClipDist0
                         : (ctl.IsCullDistEnabled(0) ? Output::CullDist0 : Output::None);
        ccdist0[1] = ctl.IsClipDistEnabled(1)
                         ? Output::ClipDist1
                         : (ctl.IsCullDistEnabled(1) ? Output::CullDist1 : Output::None);
        ccdist0[2] = ctl.IsClipDistEnabled(2)
                         ? Output::ClipDist2
                         : (ctl.IsCullDistEnabled(2) ? Output::CullDist2 : Output::None);
        ccdist0[3] = ctl.IsClipDistEnabled(3)
                         ? Output::ClipDist3
                         : (ctl.IsCullDistEnabled(3) ? Output::CullDist3 : Output::None);
    }

    if (ctl.vs_out_ccdist1_enable) {
        auto& ccdist1 = outputs[num_outputs++];
        ccdist1[0] = ctl.IsClipDistEnabled(4)
                         ? Output::ClipDist4
                         : (ctl.IsCullDistEnabled(4) ? Output::CullDist4 : Output::None);
        ccdist1[1] = ctl.IsClipDistEnabled(5)
                         ? Output::ClipDist5
                         : (ctl.IsCullDistEnabled(5) ? Output::CullDist5 : Output::None);
        ccdist1[2] = ctl.IsClipDistEnabled(6)
                         ? Output::ClipDist6
                         : (ctl.IsCullDistEnabled(6) ? Output::CullDist6 : Output::None);
        ccdist1[3] = ctl.IsClipDistEnabled(7)
                         ? Output::ClipDist7
                         : (ctl.IsCullDistEnabled(7) ? Output::CullDist7 : Output::None);
    }

    return num_outputs;
}

const Shader::RuntimeInfo& PipelineCache::BuildRuntimeInfo(HwStage stage, SwStage l_stage) {
    auto& info = runtime_infos[u32(l_stage)];
    const auto& regs = liverpool->regs;
    const auto BuildCommon = [&](const auto& program) {
        info.props.fp_denorm_mode32 = program.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = program.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = program.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = program.settings.fp_round_mode64;
        info.props.num_allocated_vgprs = program.NumVgprs();
        info.props.num_user_data = program.settings.num_user_regs;
        info.props.num_input_vgprs = program.settings.vgpr_comp_cnt;
        info.props.dx10_clamp = program.settings.dx10_clamp;
    };
    info.Initialize(stage, l_stage);
    switch (stage) {
    case HwStage::Local: {
        BuildCommon(regs.ls_program);
        Shader::TessellationDataConstantBuffer tess_constants{};
        const auto* hull_info = infos[u32(SwStage::TessellationControl)];
        hull_info->ReadTessConstantBuffer(tess_constants);
        info.hw.ls.ls_stride = tess_constants.ls_stride;
        break;
    }
    case HwStage::Hull:
        BuildCommon(regs.hs_program);
        break;
    case HwStage::Export:
        BuildCommon(regs.es_program);
        info.hw.es.vertex_data_size = regs.vgt_esgs_ring_itemsize;
        break;
    case HwStage::Geometry: {
        BuildCommon(regs.gs_program);
        info.hw.gs.num_outputs = MapOutputs(info.hw.gs.outputs, regs.vs_output_control);
        info.hw.gs.output_vertices = regs.vgt_gs_max_vert_out;
        info.hw.gs.num_invocations =
            regs.vgt_gs_instance_cnt.IsEnabled() ? regs.vgt_gs_instance_cnt.count : 1;
        if (regs.stage_enable.raw == AmdGpu::ShaderStageEnable::LsHsEsGs) {
            info.hw.gs.in_primitive = [&]() {
                switch (regs.tess_config.topology) {
                case AmdGpu::TessellationTopology::Point:
                    return AmdGpu::PrimitiveType::PointList;
                case AmdGpu::TessellationTopology::Line:
                    return AmdGpu::PrimitiveType::LineList;
                case AmdGpu::TessellationTopology::TriangleCw:
                case AmdGpu::TessellationTopology::TriangleCcw:
                    return AmdGpu::PrimitiveType::TriangleList;
                default:
                    UNREACHABLE();
                }
            }();
        } else {
            info.hw.gs.in_primitive = regs.primitive_type;
        }
        for (u32 stream_id = 0; stream_id < Shader::GsMaxOutputStreams; ++stream_id) {
            info.hw.gs.out_primitive[stream_id] =
                regs.vgt_gs_out_prim_type.GetPrimitiveType(stream_id);
        }
        info.hw.gs.in_vertex_data_size = regs.vgt_esgs_ring_itemsize;
        info.hw.gs.out_vertex_data_size = regs.vgt_gs_vert_itemsize[0];
        info.hw.gs.mode = regs.vgt_gs_mode.mode;
        const auto params_vc = AmdGpu::GetParams(regs.vs_program);
        info.hw.gs.vs_copy = params_vc.code;
        info.hw.gs.vs_copy_hash = params_vc.hash;
        DumpShader(info.hw.gs.vs_copy, info.hw.gs.vs_copy_hash, Shader::HwStage::Vertex, 0,
                   "copy.bin");
        break;
    }
    case HwStage::Vertex: {
        BuildCommon(regs.vs_program);
        info.hw.vs.user_clip_plane_mask = regs.clipper_control.user_clip_plane_enable;
        info.hw.vs.num_outputs = MapOutputs(info.hw.vs.outputs, regs.vs_output_control);
        info.hw.vs.emulate_depth_negative_one_to_one =
            !instance.IsDepthClipControlSupported() &&
            regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW;
        info.hw.vs.clip_disable = regs.IsClipDisabled();
        break;
    }
    case HwStage::Fragment: {
        BuildCommon(regs.ps_program);
        info.hw.fs.en_flags = regs.ps_input_ena;
        info.hw.fs.addr_flags = regs.ps_input_addr;
        info.hw.fs.num_inputs = regs.num_interp;
        info.hw.fs.front_face_all_bits = regs.barycentric_control.front_face_all_bits;
        info.hw.fs.depth_before_shader = regs.depth_shader_control.depth_before_shader;
        info.hw.fs.num_samples =
            regs.ps_input_addr.sample_coverage_ena && regs.ps_input_ena.sample_coverage_ena
                ? regs.aa_config.NumSamples()
                : 1;
        info.hw.fs.z_export_format = regs.z_export_format;
        u8 stencil_ref_export_enable = regs.depth_shader_control.stencil_op_val_export_enable |
                                       regs.depth_shader_control.stencil_test_val_export_enable;
        info.hw.fs.mrtz_mask = regs.depth_shader_control.z_export_enable |
                               (stencil_ref_export_enable << 1) |
                               (regs.depth_shader_control.mask_export_enable << 2) |
                               (regs.depth_shader_control.coverage_to_mask_enable << 3);
        const auto& cb0_blend = regs.blend_control[0];
        if (cb0_blend.enable) {
            info.hw.fs.dual_source_blending =
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_dst_factor) ||
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_src_factor);
            if (cb0_blend.separate_alpha_blend) {
                info.hw.fs.dual_source_blending |=
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_dst_factor) ||
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_src_factor);
            }
        } else {
            info.hw.fs.dual_source_blending = false;
        }
        const auto& ps_inputs = regs.ps_inputs;
        for (u32 i = 0; i < regs.num_interp; i++) {
            info.hw.fs.inputs[i] = {
                .param_index = u16(ps_inputs[i].input_offset),
                .is_default = u16(ps_inputs[i].use_default),
                .is_flat = u16(ps_inputs[i].flat_shade),
                .default_value = u16(ps_inputs[i].default_value),
            };
        }
        for (u32 i = 0; i < Shader::MaxColorBuffers; i++) {
            info.hw.fs.color_buffers[i] = graphics_key.color_buffers[i];
        }
        // Lowered user clip planes ride the same emulation path as guest-exported distances, so
        // the fragment side arms whenever the hardware vertex stage lowers them, keeping its input
        // locations in sync with the shifted vertex outputs.
        const bool lowers_user_clip_planes =
            regs.clipper_control.user_clip_plane_enable &&
            !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Geometry));
        info.hw.fs.clip_distance_emulation =
            ((regs.vs_output_control.clip_distance_enable &&
              !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Local))) ||
             lowers_user_clip_planes) &&
            profile.needs_clip_distance_emulation;
        break;
    }
    case HwStage::Compute: {
        const auto& cs_pgm = liverpool->GetCsRegs();
        info.props.num_user_data = cs_pgm.settings.num_user_regs;
        info.props.num_allocated_vgprs = cs_pgm.settings.num_vgprs * 4;
        info.props.fp_denorm_mode32 = cs_pgm.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = cs_pgm.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = cs_pgm.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = cs_pgm.settings.fp_round_mode64;
        info.props.dx10_clamp = cs_pgm.settings.dx10_clamp;
        info.hw.cs.workgroup_size = {cs_pgm.num_thread_x.full, cs_pgm.num_thread_y.full,
                                     cs_pgm.num_thread_z.full};
        info.hw.cs.tgid_enable = {cs_pgm.IsTgidEnabled(0), cs_pgm.IsTgidEnabled(1),
                                  cs_pgm.IsTgidEnabled(2)};
        info.hw.cs.shared_memory_size = cs_pgm.SharedMemSize();
        break;
    }
    default:
        break;
    }
    switch (l_stage) {
    case SwStage::Vertex:
        info.sw.vs.step_rate_0 = regs.vgt_instance_step_rate_0;
        info.sw.vs.step_rate_1 = regs.vgt_instance_step_rate_1;
        info.sw.vs.vertex_sgpr_offset = draw_indirect_params.vertex_sgpr_offset;
        info.sw.vs.instance_sgpr_offset = draw_indirect_params.instance_sgpr_offset;
        info.sw.vs.is_indirect = draw_indirect_params.is_indirect;
        info.sw.vs.tess_emulated_primitive =
            regs.primitive_type == AmdGpu::PrimitiveType::RectList ||
            regs.primitive_type == AmdGpu::PrimitiveType::QuadList;
        break;
    case SwStage::TessellationControl: {
        info.sw.tcs.num_input_control_points = regs.ls_hs_config.hs_input_control_points;
        info.sw.tcs.num_threads = regs.ls_hs_config.hs_output_control_points;
        info.sw.tcs.tess_type = regs.tess_config.type;
        info.sw.tcs.offchip_lds_enable = regs.hs_program.settings.oc_lds_en;
        break;
    }
    case SwStage::TessellationEval: {
        info.sw.tes.tess_type = regs.tess_config.type;
        info.sw.tes.tess_topology = regs.tess_config.topology;
        info.sw.tes.tess_partitioning = regs.tess_config.partitioning;
        break;
    }
    default:
        break;
    }
    return info;
}

// The words each memoized arm of BuildRuntimeInfo reads: the program settings
// first so a program switch fails at word 0, the color buffers and the
// interpolant table last. Every other arm reads guest memory or code.
template <bool Fuse>
SHAD_NO_INLINE u32 PipelineCache::SnapshotRuntimeInputs(HwStage stage, u32* __restrict out,
                                                        const u32* __restrict cmp,
                                                        u64* diff) const {
    const auto& regs = liverpool->regs;
    u32 n = 0;
    // Two accumulators: a single OR chain over up to 61 words is a latency
    // chain the core cannot overlap. Words are read from the source through
    // memcpy, never through an aliasing pointer, so padding reaches the entry
    // exactly as the block copy wrote it.
    [[maybe_unused]] u64 d0 = 0;
    [[maybe_unused]] u64 d1 = 0;
    const auto fold = [&]([[maybe_unused]] const void* src, [[maybe_unused]] u32 words) {
        if constexpr (Fuse) {
            const u8* p = static_cast<const u8*>(src);
            const u32* c = cmp + n;
            u32 i = 0;
            for (; i + 2 <= words; i += 2) {
                u64 x, y;
                std::memcpy(&x, p + i * sizeof(u32), sizeof(x));
                std::memcpy(&y, c + i, sizeof(y));
                if (i & 2) {
                    d1 |= x ^ y;
                } else {
                    d0 |= x ^ y;
                }
            }
            if (i < words) {
                u32 x, y;
                std::memcpy(&x, p + i * sizeof(u32), sizeof(x));
                std::memcpy(&y, c + i, sizeof(y));
                d0 |= u64{x ^ y};
            }
        }
    };
    const auto put_words = [&](const void* src, u32 words) {
        std::memcpy(out + n, src, words * sizeof(u32));
        fold(src, words);
        n += words;
    };
    const auto put = [&](const auto& v) {
        static_assert(sizeof(v) % sizeof(u32) == 0);
        put_words(&v, static_cast<u32>(sizeof(v) / sizeof(u32)));
    };
    switch (stage) {
    case HwStage::Vertex:
        put(regs.vs_program.settings);
        put(regs.clipper_control);
        put(regs.vgt_instance_step_rate_0);
        put(regs.vgt_instance_step_rate_1);
        put(regs.vs_output_control);
        put(regs.primitive_type);
        put(regs.tess_config);
        put(indirect_key_);
        break;
    case HwStage::Fragment: {
        put(regs.ps_program.settings);
        put(regs.ps_input_ena);
        put(regs.ps_input_addr);
        put(regs.barycentric_control);
        put(regs.aa_config);
        const u32 num_interp = regs.num_interp;
        put(num_interp);
        put(regs.z_export_format);
        put(regs.depth_shader_control);
        put(regs.blend_control[0]);
        put(regs.clipper_control);
        put(regs.stage_enable);
        put(regs.vs_output_control);
        put(graphics_key.color_buffers);
        const u32 count = std::min<u32>(num_interp, static_cast<u32>(regs.ps_inputs.size()));
        put_words(regs.ps_inputs.data(), count);
        break;
    }
    case HwStage::Compute: {
        const auto& cs = liverpool->GetCsRegs();
        put(cs.settings);
        put(cs.num_thread_x);
        put(cs.num_thread_y);
        put(cs.num_thread_z);
        break;
    }
    default:
        break;
    }
    ASSERT(n <= kRuntimeInputWords);
    if constexpr (Fuse) {
        *diff = d0 | d1;
    }
    return n;
}

bool PipelineCache::MemoRuntimeInfo(HwStage stage, SwStage l_stage, RuntimeInfoStamp& slot) {
    std::array<u32, kRuntimeInputWords> words;
    const u32 l = static_cast<u32>(l_stage);
    auto& entries = ri_memo[l];
    RuntimeInputMemo*& last = ri_memo_last[l];
    // The fused form compares against the candidate while it snapshots. Two
    // entries never hold the same words (a miss writes the non-last entry and
    // a miss means neither matched), so probing the candidate first cannot
    // change which entry is selected; the scan below only skips it.
    RuntimeInputMemo* const cand = last ? last : &entries[0];
    u64 diff = 0;
    const u32 n = ri_memo_fused_cmp
                      ? SnapshotRuntimeInputs<true>(stage, words.data(), cand->words.data(), &diff)
                      : SnapshotRuntimeInputs<false>(stage, words.data(), nullptr, nullptr);
    if (n == 0) {
        return false;
    }
    const bool fused_hit = ri_memo_fused_cmp && cand->used && cand->n_words == n && diff == 0;
    if (ri_memo_fused_cmp) {
        rimemo_fused += fused_hit;
        rimemo_scan += !fused_hit;
    }
    RuntimeInputMemo* hit = fused_hit ? cand : nullptr;
    if (!hit) {
        for (auto& e : entries) {
            if ((ri_memo_fused_cmp && &e == cand) || !e.used || e.n_words != n ||
                std::memcmp(e.words.data(), words.data(), n * sizeof(u32)) != 0) {
                continue;
            }
            hit = &e;
            break;
        }
    }
    if (hit) {
        auto& e = *hit;
        if (&e != last) {
            // The full struct, inactive union tail included: the rebuild's
            // memset zeroes it, so the copy reproduces the rebuilt bytes.
            std::memcpy(&runtime_infos[l], &e.ri, sizeof(Shader::RuntimeInfo));
            last = &e;
            ++rimemo_restores;
        }
        slot.ri_fp_hash = e.ri_fp_hash;
        slot.hash_valid = e.hash_valid;
        ++rimemo_hits;
        if (ri_memo_validate) {
            ValidateRuntimeInfoMemo(stage, l_stage, e, slot);
        }
        return true;
    }
    BuildRuntimeInfo(stage, l_stage);
    RuntimeInputMemo& e = &entries[0] == last ? entries[1] : entries[0];
    e.n_words = static_cast<u8>(n);
    std::memcpy(e.words.data(), words.data(), n * sizeof(u32));
    std::memcpy(&e.ri, &runtime_infos[l], sizeof(Shader::RuntimeInfo));
    e.used = true;
    e.hash_valid = false;
    last = &e;
    slot.hash_valid = false;
    ++rimemo_misses;
    return true;
}

SHAD_NO_INLINE void PipelineCache::ValidateRuntimeInfoMemo(HwStage stage, SwStage l_stage,
                                                           RuntimeInputMemo& e,
                                                           RuntimeInfoStamp& slot) {
    const u32 l = static_cast<u32>(l_stage);
    Shader::RuntimeInfo memoized{};
    std::memcpy(&memoized, &runtime_infos[l], sizeof(memoized));
    BuildRuntimeInfo(stage, l_stage);
    if (RuntimeInfoProxyHash(memoized) != RuntimeInfoProxyHash(runtime_infos[l])) {
        ++rimemo_vmiss;
        LOG_ERROR(Render_Vulkan, "memoized runtime info for stage {} differs from a rebuild",
                  static_cast<u32>(stage));
        std::memcpy(&e.ri, &runtime_infos[l], sizeof(Shader::RuntimeInfo));
        e.hash_valid = false;
        slot.hash_valid = false;
    }
}

PipelineCache::PipelineCache(const Instance& instance_, Scheduler& scheduler_,
                             AmdGpu::Liverpool* liverpool_, u32 sparse_page_shift)
    : instance{instance_}, scheduler{scheduler_}, liverpool{liverpool_},
      desc_heap{instance, scheduler.GetWorkSemaphore(), DescriptorHeapSizes}, layouts{instance} {
    ConfigureAtomicReduce(
        instance.SupportsSubgroupAtomicReduce(vk::ShaderStageFlagBits::eCompute),
        instance.SupportsSubgroupAtomicReduce(vk::ShaderStageFlagBits::eFragment));
    const auto& vk12_props = instance.GetVk12Properties();
    profile = Shader::Profile{
        .max_viewport_width = instance.GetMaxViewportWidth(),
        .max_viewport_height = instance.GetMaxViewportHeight(),
        .max_shared_memory_size = instance.MaxComputeSharedMemorySize(),
        .supported_spirv = SpirvVersion1_6,
        .subgroup_size = instance.SubgroupSize(),
        .sparse_page_shift = sparse_page_shift,
        .support_int8 = instance.IsShaderInt8Supported(),
        .support_int16 = instance.IsShaderInt16Supported(),
        .support_int64 = instance.IsShaderInt64Supported(),
        .support_float16 = instance.IsShaderFloat16Supported(),
        .support_float64 = instance.IsShaderFloat64Supported(),
        .supports_denorm_behavior_independence =
            vk12_props.denormBehaviorIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .supports_rounding_mode_independence =
            vk12_props.roundingModeIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .support_fp16_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat16),
        .support_fp16_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat16),
        .support_fp16_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat16),
        .support_fp32_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat32),
        .support_fp32_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat32),
        .support_fp32_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat32),
        .support_fp64_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat64),
        .support_fp64_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat64),
        .support_fp64_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat64),
        .support_fp16_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat16),
        .support_fp32_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat32),
        .support_fp64_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat64),
        .supports_image_load_store_lod = instance_.IsImageLoadStoreLodSupported(),
        .supports_native_cube_calc = instance_.IsAmdGcnShaderSupported(),
        .supports_trinary_minmax = instance_.IsAmdShaderTrinaryMinMaxSupported(),
        .supports_buffer_fp32_atomic_min_max =
            instance_.IsShaderAtomicFloatBuffer32MinMaxSupported(),
        .supports_image_fp32_atomic_min_max = instance_.IsShaderAtomicFloatImage32MinMaxSupported(),
        .supports_buffer_int64_atomics = instance_.IsBufferInt64AtomicsSupported(),
        .supports_shared_int64_atomics = instance_.IsSharedInt64AtomicsSupported(),
        .supports_workgroup_explicit_memory_layout =
            instance_.IsWorkgroupMemoryExplicitLayoutSupported(),
        .supports_amd_shader_explicit_vertex_parameter =
            instance_.IsAmdShaderExplicitVertexParameterSupported(),
        .supports_fragment_shader_barycentric = instance_.IsFragmentShaderBarycentricSupported(),
        .supports_shader_subgroup_clock = instance_.IsShaderSubgroupClockSupported(),
        .needs_manual_interpolation = instance.IsFragmentShaderBarycentricSupported() &&
                                      instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .needs_lds_barriers = !instance.IsSubgroupSize64Supported() ||
                              instance.SubgroupSize() < 64 ||
                              instance.GetDriverID() == vk::DriverId::eNvidiaProprietary ||
                              static_cast<uint32_t>(instance.GetDriverID()) == 29 /* eMesaKosmickrisp */ ||
                              instance.GetDriverID() == vk::DriverId::eIntelOpenSourceMESA ||
                              instance.GetDriverID() == vk::DriverId::eIntelProprietaryWindows,
        .needs_buffer_offsets = instance.StorageMinAlignment() > 4,
        .needs_unorm_fixup = static_cast<uint32_t>(instance.GetDriverID()) == 29 /* eMesaKosmickrisp */,
        .needs_clip_distance_emulation = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .supports_shader_stencil_export = instance_.IsShaderStencilExportSupported(),
    };
    spec_mru_perm_probe = EmulatorSettings.IsSpecMruPermProbe();
    // The stamp arms once at Liverpool construction; a runtime-enabled
    // skipcache mode would leave it frozen, so the gate latches the BOOT
    // stamp state, never Framework::Active().
    ri_stamp_gate = EmulatorSettings.IsRuntimeInfoStampGate() && liverpool->IsGfxStampActive();
    ri_input_memo = EmulatorSettings.IsRuntimeInfoInputMemo();
    ri_memo_fused_cmp = ri_input_memo && EmulatorSettings.IsRiMemoFusedCmp();
    const bool validate_only =
        Skipcache::Framework::Instance().ActiveMode() == Skipcache::Mode::ValidateOnly;
    ri_memo_validate = ri_input_memo && validate_only;
    // The reuse copies the previous key back before the stage resolve, so the
    // vertex-format arm (which appends per attribute) must be dynamic, and the
    // Fragment runtime-info slot must be stamp-gated (see ReuseGraphicsKey).
    if (EmulatorSettings.IsPipelineKeyStampReuse()) {
        key_stamp_reuse = ri_stamp_gate && instance.IsVertexInputDynamicState();
        key_reuse_validate = validate_only;
        if (!key_stamp_reuse) {
            LOG_WARNING(Render_Vulkan, "pipeline key stamp reuse needs runtime_info_stamp_gate "
                                       "and dynamic vertex input; the lookup runs unchanged");
        }
    }
    const auto latch = [](bool want, bool ok, bool& out) {
        out = want && ok;
        return want && !ok;
    };
    if (latch(EmulatorSettings.IsKeyReuseHashDiff(), key_stamp_reuse, key_reuse_hash_diff)) {
        LOG_WARNING(Render_Vulkan, "the stage hash accumulator needs pipeline_key_stamp_reuse; "
                                   "the compare runs unchanged");
    }
    // Latched before WarmUp so deserialized permutations get signatures computed.
    spec_fp_cache = EmulatorSettings.IsSpecFpCache();
    shader_params_memo = EmulatorSettings.IsShaderParamsMemo();
    if (const u32 want = EmulatorSettings.GetShaderParamsMemoEntries(); want != 0) {
        if (!shader_params_memo) {
            LOG_WARNING(
                Render_Vulkan,
                "the binary info table needs shader_params_memo; the search runs unchanged");
        } else {
            const u32 n = std::bit_ceil(std::min(want, 4096u));
            identity_table.resize(n);
            identity_table_mask = n - 1;
        }
    }
    if (const u32 canonical = EmulatorSettings.GetSpecFpCanonical(); canonical != 0) {
        if (canonical > 2) {
            LOG_WARNING(Render_Vulkan,
                        "spec_fp_canonical {} is out of range; the tier runs unchanged", canonical);
        } else if (!spec_fp_cache) {
            LOG_WARNING(Render_Vulkan, "canonical specialization fingerprint needs spec_fp_cache; "
                                       "the tier runs unchanged");
        } else {
            spec_fp_canonical = static_cast<u8>(canonical);
            spec_fp_validate = validate_only;
        }
    }
    if (latch(EmulatorSettings.IsSpecFpSlotInplace(), spec_fp_canonical == 2,
              spec_fp_slot_inplace)) {
        LOG_WARNING(Render_Vulkan, "in-place specialization slot needs spec_fp_canonical 2; "
                                   "the slot compare runs unchanged");
    }
    if (latch(EmulatorSettings.IsSpecFpFront(), spec_fp_canonical != 0, spec_fp_front)) {
        LOG_WARNING(Render_Vulkan, "specialization fingerprint front needs spec_fp_canonical; "
                                   "the tier runs unchanged");
    }
    if (const u32 fast = EmulatorSettings.GetSpecKeyFast(); fast != 0) {
        if (spec_fp_canonical == 0) {
            LOG_WARNING(Render_Vulkan,
                        "spec_key_fast needs spec_fp_canonical; the key runs unchanged");
        } else {
            spec_key_align = true;
            slot_prefetch = fast >= 2 && spec_fp_canonical == 2;
        }
    }
    if (latch(EmulatorSettings.IsSpecKeyFused(),
              spec_fp_canonical == 2 && spec_fp_slot_inplace && spec_key_align, spec_key_fused)) {
        LOG_WARNING(Render_Vulkan, "the fused specialization key needs spec_fp_canonical 2, "
                                   "spec_fp_slot_inplace and spec_key_fast; the key is built "
                                   "in two passes");
    }
    if (EmulatorSettings.IsGatherInputMemo()) {
        if (!spec_key_fused) {
            LOG_WARNING(Render_Vulkan, "gather_input_memo needs the fused specialization key; the "
                                       "gather runs on every call");
        } else if (spec_fp_validate) {
            // A memoized hit has no gathered key for ValidateSpecHit to check, so the verify arm
            // would stop covering exactly the hits the memo introduces.
            LOG_WARNING(Render_Vulkan, "gather_input_memo is disabled while spec_fp_validate is "
                                       "on; the verify arm rebuilds every hit");
        } else {
            gather_input_memo = true;
        }
    }
    share_layouts = EmulatorSettings.IsDescLayoutShare();
    async_shaders_ = EmulatorSettings.IsAsyncShadersEnabled();
    async_pipeline_save_ = EmulatorSettings.IsAsyncPipelineSaveEnabled();

    shader_prof.enabled = EmulatorSettings.IsShaderProfEnabled();
    shader_prof.threshold_ns = static_cast<u64>(EmulatorSettings.GetShaderProfThresholdMs()) * 1'000'000ull;
    shader_prof.last_summary_tp = std::chrono::steady_clock::now();

    const auto cache_load_t0 = std::chrono::steady_clock::now();
    const auto cache_file = ResolveVkPipelineCachePath();
    std::vector<u8> initial_data;
    if (std::filesystem::exists(cache_file)) {
        std::ifstream file(cache_file, std::ios::binary | std::ios::ate);
        if (file.is_open()) {
            const size_t size = static_cast<size_t>(file.tellg());
            if (size > 32 && size < 512 * 1024 * 1024) {
                initial_data.resize(size);
                file.seekg(0, std::ios::beg);
                file.read(reinterpret_cast<char*>(initial_data.data()), size);
                LOG_INFO(Render_Vulkan, "Loading VkPipelineCache from {} ({} bytes)",
                         cache_file.string(), size);
            }
        }
    }

    const size_t init_bytes = initial_data.size();
    const vk::PipelineCacheCreateInfo cache_ci = {
        .initialDataSize = init_bytes,
        .pInitialData = initial_data.empty() ? nullptr : initial_data.data(),
    };
    auto [cache_result, cache] = instance.GetDevice().createPipelineCacheUnique(cache_ci);
    if (cache_result != vk::Result::eSuccess && !initial_data.empty()) {
        LOG_WARNING(Render_Vulkan, "Failed to load cached pipeline data ({}), creating clean cache",
                    vk::to_string(cache_result));
        initial_data.clear();
        auto [clean_res, clean_cache] = instance.GetDevice().createPipelineCacheUnique({});
        cache = std::move(clean_cache);
        cache_result = clean_res;
    }
    ASSERT_MSG(cache_result == vk::Result::eSuccess, "Failed to create pipeline cache: {}",
               vk::to_string(cache_result));
    pipeline_cache = std::move(cache);
    if (!initial_data.empty()) {
        init_vk_cache_seed = std::move(initial_data);
    }
    if (shader_prof.enabled) {
        shader_prof.cache_init_bytes = init_bytes;
        shader_prof.cache_load_ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - cache_load_t0)
                .count());
    }
}

void PipelineCache::StartupAndWarmUp(const PrecompileUiHost& ui) {
    using namespace VideoCore::Precompile;

    bool stage2_handled = false;
    bool precompile_cancelled = false;
    if (EmulatorSettings.IsPipelineCacheEnabled()) {
        std::string serial{Common::ElfInfo::Instance().GameSerial()};
        if (serial.empty()) {
            serial = "CUSA01073";
        }
        const auto cache_dir = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) / serial;
        const auto vk_cache_file = ResolveVkPipelineCachePath();

        PrecompilePlan plan = EvaluatePrecompilePlan(instance, profile, cache_dir, vk_cache_file);
        if (!plan.reason.empty()) {
            LOG_INFO(Render_Vulkan, "Shader precompile: {} (stage1={}, stage2={})", plan.reason,
                     plan.run_stage1 ? 1 : 0, plan.run_stage2 ? 1 : 0);
        }

        if (plan.run_stage1 || plan.run_stage2) {
            std::string prep_err;
            if (PrepareCacheDirectoriesForPlan(plan, prep_err)) {
                if (plan.reset_vk_pipeline_cache) {
                    std::vector<u8>{}.swap(init_vk_cache_seed);
                    auto [res, clean_cache] = instance.GetDevice().createPipelineCacheUnique({});
                    if (res == vk::Result::eSuccess) {
                        pipeline_cache = std::move(clean_cache);
                    }
                }

                PrecompileProgress progress;
                progress.start_time = std::chrono::steady_clock::now();
                progress.phase.store(plan.run_stage1 ? PrecompilePhase::ScanningArchives
                                                     : PrecompilePhase::Stage2Pipelines,
                                     std::memory_order_release);

                if (ui.begin_splash) {
                    ui.begin_splash(progress);
                }

                std::atomic<bool> worker_done{false};
                const u32 worker_count = ResolvePrecompileWorkerCount();

                std::jthread orchestrator([&] {
                    Common::SetCurrentThreadName("rc:precompile_main");
                    std::string err;
                    bool stage1_ok = !plan.run_stage1;
                    if (plan.run_stage1) {
                        stage1_ok = RunPrecompileStage1(plan, instance, profile, worker_count,
                                                        progress, err);
                        if (!stage1_ok && err != "Cancelled") {
                            LOG_WARNING(Render_Vulkan, "Precompile Stage 1 failed: {}", err);
                        }
                    }

                    if (stage1_ok && plan.run_stage2 &&
                        !progress.cancel_requested.load(std::memory_order_acquire)) {
                        stage2_handled = RunPrecompileStage2(plan, worker_count, progress);
                    }

                    progress.phase.store(PrecompilePhase::Finalizing, std::memory_order_release);
                    worker_done.store(true, std::memory_order_release);
                });

                while (!worker_done.load(std::memory_order_acquire)) {
                    if (ui.pump_frame && !ui.pump_frame()) {
                        progress.cancel_requested.store(true, std::memory_order_release);
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(16));
                }

                orchestrator.join();
                precompile_cancelled = progress.cancel_requested.load(std::memory_order_acquire);
                if (ui.end_splash) {
                    ui.end_splash();
                }
            } else {
                LOG_WARNING(Render_Vulkan, "Precompile setup failed: {}", prep_err);
            }
        }
    }

    if (!stage2_handled) {
        if (precompile_cancelled) {
            // User skipped startup precompilation: open the shader DB for runtime saves without
            // stalling the main thread with a synchronous WarmUp().
            Storage::DataBase::Instance().Open();
            std::vector<u8> profile_data{};
            Storage::DataBase::Instance().Load(Storage::BlobType::ShaderProfile, "profile",
                                               profile_data);
            if (profile_data.empty()) {
                profile_data.resize(sizeof(profile));
                std::memcpy(profile_data.data(), &profile, sizeof(profile));
                Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                                   std::move(profile_data));
            }
            Storage::DataBase::Instance().FinishPreload();
            LOG_INFO(Render_Vulkan,
                     "Shader precompile skipped by user; continuing directly into gameplay");
        } else {
            shader_prof.in_init = true;
            WarmUp(ui);
            shader_prof.in_init = false;
        }
    }
    std::vector<u8>{}.swap(init_vk_cache_seed);

    u32 async_workers = 0;
    if (async_shaders_ || async_pipeline_save_) {
        if (async_shaders_) {
            async_workers = ResolveAsyncWorkerCount(EmulatorSettings.GetAsyncShaderThreads());
        }
        std::vector<u8> seed_data;
        if (async_workers > 0 && pipeline_cache) {
            auto [res, cached] = instance.GetDevice().getPipelineCacheData(*pipeline_cache);
            if (res == vk::Result::eSuccess && cached.size() > 32) {
                seed_data = std::move(cached);
            }
        }
        async_compiler = std::make_unique<AsyncCompiler>(
            instance, scheduler, desc_heap, share_layouts ? &layouts : nullptr, profile,
            spec_fp_cache, async_workers, seed_data);
    }

    if (shader_prof.enabled) {
        const u64 warmup_vk_ns = shader_prof.warmup_gfx_vk_ns + shader_prof.warmup_cs_vk_ns;
        const u64 warmup_other_ns = shader_prof.warmup_total_ns > warmup_vk_ns
                                        ? (shader_prof.warmup_total_ns - warmup_vk_ns)
                                        : 0;
        const u32 active_workers = async_compiler ? async_compiler->WorkerCount() : 0u;
        const char* env_rc_async = std::getenv("RC_ASYNC_SHADERS");
        const char* env_bb_async = std::getenv("BB_ASYNC_SHADERS");
        std::fprintf(stderr,
                     "[ShaderProf] INIT thr=%ums async=%u(w=%u save=%d val=%d rc=%s bb=%s) | "
                     "vk_cache_load=%.1fms (%.2fMB) | "
                     "warmup=%.1fms (gfx=%u vk=%.1fms, cs=%u vk=%.1fms, hits=%u/%u, "
                     "io_spv_layout=%.1fms) | init_save=%.1fms (%.2fMB)\n",
                     EmulatorSettings.GetShaderProfThresholdMs(), async_shaders_ ? 1u : 0u,
                     active_workers, async_pipeline_save_ ? 1 : 0, spec_fp_validate ? 1 : 0,
                     env_rc_async ? env_rc_async : "-", env_bb_async ? env_bb_async : "-",
                     NsToMs(shader_prof.cache_load_ns),
                     static_cast<double>(shader_prof.cache_init_bytes) / (1024.0 * 1024.0),
                     NsToMs(shader_prof.warmup_total_ns), shader_prof.warmup_gfx_pipes,
                     NsToMs(shader_prof.warmup_gfx_vk_ns), shader_prof.warmup_cs_pipes,
                     NsToMs(shader_prof.warmup_cs_vk_ns), shader_prof.warmup_cache_hits,
                     shader_prof.warmup_cache_feedback_total, NsToMs(warmup_other_ns),
                     NsToMs(shader_prof.init_save_ns),
                     static_cast<double>(shader_prof.init_save_bytes) / (1024.0 * 1024.0));
        std::fflush(stderr);
    }
}

void PipelineCache::SaveVkPipelineCache(bool synchronous) {
    if (!pipeline_cache) {
        return;
    }
    if (!synchronous && async_compiler && async_pipeline_save_ && async_compiler->IsSaveBusy()) {
        return;
    }
    if (async_compiler) {
        async_compiler->MergeWorkerCaches(*pipeline_cache, synchronous);
        if (const u64 completed_io = async_compiler->ConsumeCompletedSaveIoNs();
            completed_io > 0 && shader_prof.enabled) {
            shader_prof.save_io_total_ns += completed_io;
            shader_prof.dirty = true;
        }
    }
    const auto t0 = std::chrono::steady_clock::now();
    auto [result, data] = instance.GetDevice().getPipelineCacheData(*pipeline_cache);
    const auto t1 = std::chrono::steady_clock::now();
    if (result != vk::Result::eSuccess || data.size() <= 32) {
        return;
    }
    auto cache_file = ResolveVkPipelineCachePath();

    const u64 vk_get_ns =
        static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    const size_t data_size = data.size();

    if (!synchronous && async_compiler && async_pipeline_save_) {
        if (async_compiler->EnqueueCacheSave(std::move(cache_file), std::move(data))) {
            num_new_pipelines = 0;
            if (shader_prof.enabled) {
                ++shader_prof.saves;
                shader_prof.save_vk_get_total_ns += vk_get_ns;
                shader_prof.save_max_ns = std::max(shader_prof.save_max_ns, vk_get_ns);
                shader_prof.last_save_bytes = data_size;
                shader_prof.dirty = true;
                if (vk_get_ns >= shader_prof.threshold_ns) {
                    std::fprintf(stderr,
                                 "[ShaderProf] SAVE_ASYNC #%llu vk_pipeline (%.2fMB): "
                                 "vkGet=%.2fms\n",
                                 static_cast<unsigned long long>(shader_prof.saves),
                                 static_cast<double>(data_size) / (1024.0 * 1024.0),
                                 NsToMs(vk_get_ns));
                    std::fflush(stderr);
                }
            }
        }
        return;
    }

    if (async_compiler) {
        async_compiler->WaitSaveIdle();
    }
    if (AsyncCompiler::WriteVkPipelineCacheFile(cache_file, data)) {
        num_new_pipelines = 0;
    }
    const auto t2 = std::chrono::steady_clock::now();
    if (shader_prof.enabled) {
        const u64 io_ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t2 - t1).count());
        const u64 total_ns = vk_get_ns + io_ns;
        if (shader_prof.in_init) {
            shader_prof.init_save_ns = total_ns;
            shader_prof.init_save_bytes = data_size;
        } else {
            ++shader_prof.saves;
            shader_prof.save_vk_get_total_ns += vk_get_ns;
            shader_prof.save_io_total_ns += io_ns;
            shader_prof.save_max_ns = std::max(shader_prof.save_max_ns, total_ns);
            shader_prof.last_save_bytes = data_size;
            shader_prof.dirty = true;
            if (total_ns >= shader_prof.threshold_ns) {
                std::fprintf(stderr,
                             "[ShaderProf] SAVE #%llu vk_pipeline (%.2fMB): total=%.2fms "
                             "(vkGet=%.2fms io=%.2fms)\n",
                             static_cast<unsigned long long>(shader_prof.saves),
                             static_cast<double>(data_size) / (1024.0 * 1024.0), NsToMs(total_ns),
                             NsToMs(vk_get_ns), NsToMs(io_ns));
                std::fflush(stderr);
            }
        }
    }
}

PipelineCache::~PipelineCache() {
    if (async_compiler) {
        async_compiler->WaitIdle();
        PublishCompletedJobs();
        SaveVkPipelineCache(true);
        async_compiler.reset();
    } else {
        SaveVkPipelineCache(true);
    }
    if (shader_prof.enabled) {
        DumpShaderProfSummary(true);
    }
}

bool PipelineCache::IsDrawAsyncEligibleBeforeStages() const noexcept {
    if (!async_shaders_ || !async_compiler || async_compiler->WorkerCount() == 0) {
        return false;
    }
    if (EmulatorSettings.IsShaderCollect() || spec_fp_validate) {
        return false;
    }
    const auto& regs = liverpool->regs;
    if (regs.stage_enable.hs_en) {
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable ||
        regs.color_target_mask.raw == 0) {
        return false;
    }
    return true;
}

bool PipelineCache::IsDrawAsyncEligibleAfterStages() const noexcept {
    if (graphics_key.num_color_attachments == 0) {
        return false;
    }
    for (u32 s = 0; s < MaxShaderStages; ++s) {
        const auto* info = infos[s];
        if (!info) {
            continue;
        }
        for (const auto& img : info->images) {
            if (img.is_written) {
                return false;
            }
        }
        for (const auto& buf : info->buffers) {
            if (!buf.IsSpecial() && buf.is_written) {
                return false;
            }
        }
    }
    return true;
}

void PipelineCache::DiscardAsyncJob(std::unique_ptr<AsyncGraphicsJob> job) {
    if (!job) {
        return;
    }
    const vk::Device device = instance.GetDevice();
    for (auto& st : job->stages) {
        if (st.compiled_new_module && st.module) {
            device.destroyShaderModule(st.module);
            st.module = nullptr;
        }
    }
}

const Program* PipelineCache::CommitCompiledStage(u64 pgm_hash, Shader::Info&& compiled_info,
                                                    Shader::StageSpecialization&& spec,
                                                    vk::ShaderModule module, std::vector<u32>&& spv,
                                                    u32& out_perm_idx, u64& out_perm_hash) {
    const auto [it_pgm, inserted] = program_cache.try_emplace(pgm_hash);
    if (inserted) {
        if (shader_prof.enabled) {
            ++shader_prof.new_programs;
        }
        auto prog = std::make_unique<Program>();
        prog->info = std::move(compiled_info);
        if (prog->info.flattened_ud_buf.empty() && prog->info.srt_info.flattened_bufsize_dw > 0) {
            const size_t dw = prog->info.srt_info.flattened_bufsize_dw;
            prog->info.flattened_ud_buf.resize(dw);
            const u32* src_ud =
                prog->info.flat_ud ? prog->info.flat_ud : prog->info.user_data.data();
            const size_t copy_dw = prog->info.flat_ud
                                       ? dw
                                       : std::min<size_t>(dw, prog->info.user_data.size());
            if (src_ud && copy_dw > 0) {
                std::copy_n(src_ud, copy_dw, prog->info.flattened_ud_buf.data());
            }
        }
        prog->info.user_data = {};
        prog->info.flat_ud =
            prog->info.flattened_ud_buf.empty() ? nullptr : prog->info.flattened_ud_buf.data();
        prog->info.fetch_snapshot.reset();
        it_pgm.value() = std::move(prog);
    }
    Program* prog = it_pgm.value().get();
    const vk::Device device = instance.GetDevice();
    if (inserted) {
        srt_cache_.erase(pgm_hash);
        prescan_cache_.erase(HashCombine(pgm_hash, static_cast<u64>(prog->info.sw_stage)));
        out_perm_idx = 0;
        out_perm_hash = HashCombine(pgm_hash, 0);
        spec.info = &prog->info;
        if (spec_fp_cache && spec.sig == 0) {
            spec.ComputeSig();
        }
        NoteSharpVerdicts(prog->info);
        RegisterShaderMeta(prog->info, spec.fetch_shader_data, spec, out_perm_hash, 0);
        RegisterShaderBinary(std::move(spv), pgm_hash, 0);
        Vulkan::SetObjectName(device, module,
                              GetShaderName(prog->info.hw_stage, pgm_hash, size_t{0}));
        prog->AddPermut(module, std::move(spec));
        return prog;
    }

    size_t hit_idx = std::numeric_limits<size_t>::max();
    if (spec_fp_cache && spec.sig != 0) {
        if (const auto it_sig = prog->perm_index_by_sig.find(spec.sig);
            it_sig != prog->perm_index_by_sig.end() && it_sig->second < prog->modules.size()) {
            const auto& ms = prog->modules[it_sig->second].spec;
            if (ms.sig == spec.sig && ms.sig2 == spec.sig2 && ms == spec) {
                hit_idx = it_sig->second;
            }
        }
    }
    if (hit_idx == std::numeric_limits<size_t>::max()) {
        for (size_t i = 0; i < prog->modules.size(); ++i) {
            if (prog->modules[i].spec == spec) {
                hit_idx = i;
                break;
            }
        }
    }
    if (hit_idx != std::numeric_limits<size_t>::max()) {
        device.destroyShaderModule(module);
        out_perm_idx = static_cast<u32>(hit_idx);
        out_perm_hash = HashCombine(pgm_hash, hit_idx);
        return prog;
    }

    const size_t perm_idx = prog->modules.size();
    out_perm_idx = static_cast<u32>(perm_idx);
    out_perm_hash = HashCombine(pgm_hash, perm_idx);
    spec.info = &prog->info;
    if (spec_fp_cache && spec.sig == 0) {
        spec.ComputeSig();
    }
    MergeCommutingBufferTags(prog->info, compiled_info);
    RegisterShaderMeta(prog->info, spec.fetch_shader_data, spec, out_perm_hash, perm_idx);
    RegisterShaderBinary(std::move(spv), pgm_hash, perm_idx);
    Vulkan::SetObjectName(device, module, GetShaderName(prog->info.hw_stage, pgm_hash, perm_idx));
    prog->AddPermut(module, std::move(spec));
    return prog;
}

void PipelineCache::PublishAsyncPipelines() {
    PublishCompletedJobs();
}

void PipelineCache::PublishCompletedJobs() {
    if (!async_compiler || !async_compiler->HasCompleted()) {
        return;
    }
    const auto pub_t0 =
        shader_prof.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    bool any_published = false;
    while (auto job = async_compiler->TryPopCompleted()) {
        if (job->generation != async_generation_) {
            in_flight_jobs_.erase(job->dedup_key);
            DiscardAsyncJob(std::move(job));
            continue;
        }
        in_flight_jobs_.erase(job->dedup_key);
        any_published = true;

        GraphicsPipelineKey final_key = job->key;
        std::array<const Shader::Info*, MaxShaderStages> final_infos{};
        u32 job_compiled_modules = 0;
        u64 job_be_ns = 0;
        u64 job_spv_ns = 0;
        u64 job_mod_ns = 0;

        for (u32 s = 0; s < MaxShaderStages; ++s) {
            auto& st = job->stages[s];
            if (!st.active) {
                continue;
            }
            if (st.discovered_srt) {
                srt_cache_.try_emplace(st.pgm_hash, st.discovered_srt_info);
                if (!st.compiled_new_module) {
                    job_be_ns += st.be_ns;
                }
            }
            if (st.compiled_new_module) {
                ASSERT(st.session && st.spec && st.module);
                ++job_compiled_modules;
                job_be_ns += st.be_ns;
                job_spv_ns += st.spv_ns;
                job_mod_ns += st.mod_ns;

                u32 final_perm_idx = 0;
                u64 final_perm_hash = 0;
                const Program* prog = CommitCompiledStage(
                    st.pgm_hash, std::move(st.session->info), std::move(*st.spec), st.module,
                    std::move(st.spv), final_perm_idx, final_perm_hash);
                final_infos[s] = &prog->info;
                final_key.stage_hashes[s] = final_perm_hash;
            } else if (job->pipeline) {
                const auto it_pgm = program_cache.find(st.pgm_hash);
                if (it_pgm != program_cache.end() && it_pgm->second) {
                    final_infos[s] = &it_pgm->second->info;
                }
                final_key.stage_hashes[s] =
                    st.reused_candidate ? st.reused_perm_hash : st.source_perm_hash;
            }
        }

        if (job->pipeline) {
            const auto [it_pipe, is_new_pipe] = graphics_pipelines.try_emplace(final_key);
            if (is_new_pipe) {
                job->pipeline->FinalizePublished(final_key, final_infos);
                const u64 pipeline_hash = std::hash<GraphicsPipelineKey>{}(final_key);
                constexpr auto full_mask = vk::ColorComponentFlagBits::eR |
                                           vk::ColorComponentFlagBits::eG |
                                           vk::ColorComponentFlagBits::eB |
                                           vk::ColorComponentFlagBits::eA;
                for (u32 cb = 0; cb < final_key.num_color_attachments; ++cb) {
                    if (final_key.write_masks[cb] != full_mask) {
                        ++nonfull_mask_pipelines;
                        break;
                    }
                }
                RegisterPipelineData(final_key, pipeline_hash, job->sdata);
                it_pipe.value() = std::move(job->pipeline);
                ++num_new_pipelines;
            }
        }

        if (shader_prof.enabled) {
            ++shader_prof.async_jobs_done;
            const u64 wk_be = job_be_ns + job_spv_ns + job_mod_ns;
            shader_prof.async_be_total_ns += wk_be;
            shader_prof.async_be_max_ns = std::max(shader_prof.async_be_max_ns, wk_be);
            shader_prof.async_pipe_total_ns += job->pipe_ns;
            shader_prof.async_vk_total_ns += job->vk_ns;
            shader_prof.async_vk_max_ns = std::max(shader_prof.async_vk_max_ns, job->vk_ns);
            shader_prof.compiled_modules += job_compiled_modules;
            shader_prof.dirty = true;
        }
    }
    if (any_published && shader_prof.enabled) {
        const u64 pub_ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                                 pub_t0)
                .count());
        shader_prof.async_pub_total_ns += pub_ns;
        shader_prof.async_pub_max_ns = std::max(shader_prof.async_pub_max_ns, pub_ns);
        shader_prof.dirty = true;
    }
}

u64 PipelineCache::ComputeAsyncDedupKey(const AsyncPlan& plan) noexcept {
    GraphicsPipelineKey norm_key = graphics_key;
    for (u32 s = 0; s < MaxShaderStages; ++s) {
        const auto& st = plan.stages[s];
        if (st.active && (st.needs_compile || st.has_candidates)) {
            norm_key.stage_hashes[s] = 0;
        }
    }
    u64 h = std::hash<GraphicsPipelineKey>{}(norm_key);
    for (const auto l_stage : AsyncGraphicsStageOrder) {
        const u32 s = static_cast<u32>(l_stage);
        const auto& st = plan.stages[s];
        if (!st.active) {
            continue;
        }
        h = HashCombine(h, st.pgm_hash);
        h = HashCombine(h, (static_cast<u64>(st.hw_stage) << 8) | static_cast<u64>(st.sw_stage));
        if (st.needs_compile || st.has_candidates) {
            if (st.frontend_done && st.session) {
                spec_scratch.Rebuild(st.session->info, st.session->runtime_info, profile, {});
                spec_scratch.ComputeSig();
                h = HashCombine(h, spec_scratch.sig);
                h = HashCombine(h, spec_scratch.sig2);
            } else if (!st.is_new_program && st.program) {
                spec_scratch.Rebuild(st.program->info, st.runtime_info_copy, profile, {});
                spec_scratch.ComputeSig();
                h = HashCombine(h, spec_scratch.sig);
                h = HashCombine(h, spec_scratch.sig2);
            } else {
                if (st.discover_srt_only) {
                    h = HashCombine(h, 0x53525431ULL);
                }
                h = HashCombine(h, RuntimeInfoProxyHash(st.runtime_info_copy));
                if (st.sw_stage == Shader::SwStage::Vertex && st.prescan_has_fetch_shader) {
                    Shader::Gcn::FetchShaderData live_fetch{};
                    if (Shader::Gcn::ParseFetchShader(deferred_stub_infos_[s], live_fetch)) {
                        for (const auto& attr : live_fetch.attributes) {
                            h = HashCombine(h, XXH3_64bits(&attr, sizeof(attr)));
                            const auto buf = attr.GetSharp(deferred_stub_infos_[s]);
                            const u64 w1 =
                                std::bit_cast<std::array<u64, 2>>(buf)[1] & kSpecSharpMasks.attrib;
                            h = HashCombine(h, w1);
                        }
                    }
                }
            }
        } else {
            h = HashCombine(h, st.perm_hash);
        }
    }
    return h;
}

const GraphicsPipeline* PipelineCache::CreateGraphicsPipelineSync(u64 pipe_gen,
                                                                  bool from_fallback) {
    const auto [it, is_new] = graphics_pipelines.try_emplace(graphics_key);
    if (is_new) {
        if (shader_prof.enabled && !from_fallback) {
            if (!async_shaders_ || !async_compiler || async_compiler->WorkerCount() == 0) {
                ++shader_prof.async_sync_no_off;
            } else if (EmulatorSettings.IsShaderCollect() || spec_fp_validate) {
                ++shader_prof.async_sync_no_val;
            } else if (liverpool->regs.stage_enable.hs_en) {
                ++shader_prof.async_sync_no_hs;
            } else {
                ++shader_prof.async_sync_no_cb;
            }
        }
        const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(graphics_key);
        LOG_INFO(Render_Vulkan, "Compiling graphics pipeline {:#x}", pipeline_hash);

        GraphicsPipeline::SerializationSupport sdata{};
        const auto prof_t0 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                                 : std::chrono::steady_clock::time_point{};
        if (pre_compile_hook_) {
            pre_compile_hook_(pre_compile_user_);
        }
        const auto prof_t1 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                                 : std::chrono::steady_clock::time_point{};
        const Shader::Gcn::FetchShaderData* fetch_shader =
            fetch_shader_ref ? &fetch_shader_ref.Get() : nullptr;
        Shader::Gcn::FetchShaderData live_fetch{};
        if (!fetch_shader) {
            const auto* vs_info = infos[static_cast<u32>(Shader::SwStage::Vertex)];
            if (vs_info && vs_info->has_fetch_shader) {
                if (Shader::Gcn::ParseFetchShader(*vs_info, live_fetch)) {
                    fetch_shader = &live_fetch;
                }
                LOG_WARNING(Render_Vulkan,
                            "Vertex shader {:#x} resolved without fetch shader data; decoded "
                            "live ({} attributes)",
                            vs_info->pgm_hash, fetch_shader ? fetch_shader->attributes.size() : 0);
            }
        }
        it.value() = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, share_layouts ? &layouts : nullptr, profile,
            graphics_key, *pipeline_cache, infos, runtime_infos, fetch_shader, modules, sdata,
            false);
        const auto prof_t2 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                                 : std::chrono::steady_clock::time_point{};
        constexpr auto full_mask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                   vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
        for (u32 cb = 0; cb < graphics_key.num_color_attachments; ++cb) {
            if (graphics_key.write_masks[cb] != full_mask) {
                ++nonfull_mask_pipelines;
                break;
            }
        }

        RegisterPipelineData(graphics_key, pipeline_hash, sdata);
        ++num_new_pipelines;
        const auto prof_t3 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                                 : std::chrono::steady_clock::time_point{};

        if (shader_prof.enabled) {
            u32 active_mask = 0;
            for (u32 s = 0; s < MaxShaderStages; ++s) {
                if (infos[s]) {
                    active_mask |= (1u << s);
                }
            }
            const u64 hook_ns = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(prof_t1 - prof_t0).count());
            const u64 pipe_ns = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(prof_t2 - prof_t1).count());
            const u64 reg_ns = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(prof_t3 - prof_t2).count());
            FinishPipelineProf(false, pipeline_hash, hook_ns, pipe_ns, it->second->VkCreateNs(),
                               reg_ns, active_mask, true);
        }

        if (EmulatorSettings.IsShaderCollect()) {
            for (auto stage = 0; stage < MaxShaderStages; ++stage) {
                if (infos[stage]) {
                    auto& m = modules[stage];
                    module_related_pipelines[m].emplace_back(graphics_key);
                }
            }
        }
    } else if (shader_prof.cur.compiled_stages != 0) [[unlikely]] {
        FinishPipelineProf(false, std::hash<GraphicsPipelineKey>{}(graphics_key), 0, 0, 0, 0,
                           shader_prof.cur.compiled_mask, false);
    }
    // memcpy keeps the padding bytes deterministic for the memcmp-based compare.
    std::memcpy(&last_graphics_key, &graphics_key, sizeof(graphics_key));
    last_graphics_pipeline = it->second.get();
    last_graphics_pipe_gen = pipe_gen;
    last_key_stamp = liverpool->GetGfxStateStamp();
    key_is_last = true;
    return last_graphics_pipeline;
}

void PipelineCache::EnsureAsyncStageFrontend(AsyncStageCapture& st) {
    if (st.frontend_done && st.session) {
        return;
    }
    const auto t0 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                        : std::chrono::steady_clock::time_point{};
    if (!st.session) {
        Shader::ShaderParams sp{.user_data = st.user_data_copy,
                                .code = st.code_span,
                                .hash = st.pgm_hash};
        st.session = std::make_unique<Shader::StageCompileSession>(
            st.hw_stage, st.sw_stage, sp, st.runtime_info_copy);
        st.session->info.pgm_base = st.pgm_base;
        if (st.sw_stage == Shader::SwStage::Vertex) {
            if (st.program) {
                st.session->info.has_fetch_shader = st.program->info.has_fetch_shader;
                st.session->info.fetch_shader_sgpr_base =
                    st.program->info.fetch_shader_sgpr_base;
            } else if (st.prescan_has_fetch_shader) {
                st.session->info.has_fetch_shader = true;
                st.session->info.fetch_shader_sgpr_base = st.prescan_fetch_sgpr_base;
            }
            Shader::Gcn::CaptureFetchSnapshot(st.session->info);
        }
    }
    if (!st.frontend_done) {
        Shader::TranslateProgramBegin(st.code_span, *st.session, profile);
        st.frontend_done = true;
        st.code_span = {};
    }
    if (shader_prof.enabled) {
        st.fe_ns += static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                                 t0)
                .count());
    }
}

const GraphicsPipeline* PipelineCache::FallbackSyncFromPlan(AsyncPlan& plan, u64 pipe_gen) {
    if (shader_prof.enabled) {
        ++shader_prof.async_sync_fallbacks;
        if (graphics_key.num_color_attachments == 0) {
            ++shader_prof.async_fb_nocb;
        } else {
            bool any_img_w = false;
            bool any_buf_w = false;
            for (u32 s = 0; s < MaxShaderStages; ++s) {
                const auto* info = infos[s];
                if (!info) {
                    continue;
                }
                for (const auto& img : info->images) {
                    if (img.is_written) {
                        any_img_w = true;
                        break;
                    }
                }
                for (const auto& buf : info->buffers) {
                    if (!buf.IsSpecial() && buf.is_written) {
                        any_buf_w = true;
                        break;
                    }
                }
            }
            if (any_img_w) {
                ++shader_prof.async_fb_imgw;
            } else if (any_buf_w) {
                ++shader_prof.async_fb_bufw;
            }
        }
    }
    const vk::Device device = instance.GetDevice();
    Shader::Backend::Bindings running_binding{};
    fetch_shader_ref = {};

    for (const auto l_stage : AsyncGraphicsStageOrder) {
        const u32 slot = static_cast<u32>(l_stage);
        auto& st = plan.stages[slot];
        if (!st.active) {
            continue;
        }
        if (!st.needs_compile && st.has_candidates) {
            auto* mutable_prog = program_cache.at(st.pgm_hash).get();
            ASSERT(mutable_prog);
            spec_scratch.Rebuild(mutable_prog->info, st.runtime_info_copy, profile,
                                 running_binding);
            size_t hit_idx = std::numeric_limits<size_t>::max();
            for (size_t i = 0; i < mutable_prog->modules.size(); ++i) {
                if (mutable_prog->modules[i].spec == spec_scratch) {
                    hit_idx = i;
                    break;
                }
            }
            if (hit_idx != std::numeric_limits<size_t>::max()) {
                mutable_prog->info.AddBindings(running_binding);
                st.perm_idx = static_cast<u32>(hit_idx);
                st.perm_hash = HashCombine(st.pgm_hash, hit_idx);
                st.module = mutable_prog->modules[hit_idx].module;
                st.program = mutable_prog;
                st.has_candidates = false;
                st.session.reset();
            } else {
                st.needs_compile = true;
            }
        }

        if (st.needs_compile) {
            if (pre_compile_hook_) {
                pre_compile_hook_(pre_compile_user_);
            }
            EnsureAsyncStageFrontend(st);
            ASSERT(st.session);
            const Shader::Backend::Bindings start_binding = running_binding;
            const auto be_t0 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                                   : std::chrono::steady_clock::time_point{};
            Shader::TranslateProgramFinish(*st.session, profile);
            st.session->info.ResolveDirectReads();
            if (st.prescan_checked && st.sw_stage == Shader::SwStage::Fragment &&
                st.session->info.mrt_mask != st.prescan_mrt_mask) {
                LOG_WARNING(Render_Vulkan,
                            "Prescan MRT mask mismatch (sync fallback) for PS {:#x}: "
                            "prescan={:#x} actual={:#x}",
                            st.pgm_hash, st.prescan_mrt_mask, st.session->info.mrt_mask);
            }
            const auto spv_t0 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                                    : std::chrono::steady_clock::time_point{};
            std::vector<u32> spv;
            if (st.is_new_program) {
                spv = Shader::Backend::SPIRV::EmitSPIRV(
                    profile, st.session->runtime_info, *st.session->ir_program, running_binding);
            } else {
                Shader::Backend::Bindings tmp_binding = start_binding;
                spv = Shader::Backend::SPIRV::EmitSPIRV(
                    profile, st.session->runtime_info, *st.session->ir_program, tmp_binding);
                st.program->info.AddBindings(running_binding);
            }
            const auto mod_t0 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                                    : std::chrono::steady_clock::time_point{};
            ScanCommutingBufferAtomics(st.session->info, spv, start_binding.unified, false);
            const vk::ShaderModule mod = CompileSPV(spv, device);
            const auto mod_t1 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                                    : std::chrono::steady_clock::time_point{};

            Shader::StageSpecialization spec(st.session->info, st.session->runtime_info, profile,
                                             start_binding);
            if (spec_fp_cache) {
                spec.ComputeSig();
            }

            if (shader_prof.enabled) {
                const u64 be_ns = static_cast<u64>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(spv_t0 - be_t0).count());
                const u64 spv_ns = static_cast<u64>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(mod_t0 - spv_t0).count());
                const u64 mod_ns = static_cast<u64>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(mod_t1 - mod_t0).count());
                const u64 tr_ns = st.fe_ns + be_ns;
                RecordShaderCompileProf(tr_ns, spv_ns, mod_ns, tr_ns + spv_ns + mod_ns, st.sw_stage);
            }

            u32 committed_idx = 0;
            u64 committed_hash = 0;
            const Program* prog = CommitCompiledStage(
                st.pgm_hash, std::move(st.session->info), std::move(spec), mod, std::move(spv),
                committed_idx, committed_hash);
            st.program = prog;
            st.perm_idx = committed_idx;
            st.perm_hash = committed_hash;
            st.module = prog->modules[committed_idx].module;
            st.session.reset();
        } else {
            st.program->info.AddBindings(running_binding);
        }

        infos[slot] = &st.program->info;
        modules[slot] = st.module;
        graphics_key.stage_hashes[slot] = st.perm_hash;
        if (l_stage != Shader::SwStage::Compute) {
            const FetchShaderRef ref{st.program, st.perm_idx};
            if (ref) {
                fetch_shader_ref = ref;
            }
        }
    }
    return CreateGraphicsPipelineSync(pipe_gen, true);
}

const GraphicsPipeline* PipelineCache::HandleAsyncMiss(AsyncPlan& plan, u64 pipe_gen) {
    if (!IsDrawAsyncEligibleAfterStages()) {
        return FallbackSyncFromPlan(plan, pipe_gen);
    }

    const u64 dedup_key = ComputeAsyncDedupKey(plan);
    u64 fe_total_ns = 0;
    u32 active_mask = 0;
    for (u32 s = 0; s < MaxShaderStages; ++s) {
        if (plan.stages[s].active) {
            fe_total_ns += plan.stages[s].fe_ns;
            active_mask |= (1u << s);
        }
    }
    if (shader_prof.enabled && fe_total_ns > 0) {
        shader_prof.async_fe_total_ns += fe_total_ns;
        shader_prof.async_fe_max_ns = std::max(shader_prof.async_fe_max_ns, fe_total_ns);
        shader_prof.dirty = true;
    }

    if (in_flight_jobs_.contains(dedup_key)) {
        if (shader_prof.enabled) {
            ++shader_prof.async_dedup_skips;
            shader_prof.dirty = true;
        }
        key_is_last = false;
        return nullptr;
    }

    auto job = std::make_unique<AsyncGraphicsJob>();
    job->generation = async_generation_;
    job->dedup_key = dedup_key;
    job->key = graphics_key;
    job->runtime_infos = runtime_infos;
    job->active_mask = active_mask;

    const bool need_vtx_sharps = !instance.IsVertexInputDynamicState();
    for (u32 s = 0; s < MaxShaderStages; ++s) {
        auto& src = plan.stages[s];
        if (!src.active) {
            continue;
        }
        auto& dst = job->stages[s];
        dst.active = true;
        dst.needs_compile = src.needs_compile;
        dst.is_new_program = src.is_new_program;
        dst.frontend_done = src.frontend_done;
        dst.discover_srt_only = src.discover_srt_only;
        dst.prescan_checked = src.prescan_checked;
        dst.prescan_mrt_mask = src.prescan_mrt_mask;
        dst.prescan_maybe_writes_storage = src.prescan_maybe_writes_storage;
        dst.hw_stage = src.hw_stage;
        dst.sw_stage = src.sw_stage;
        dst.pgm_hash = src.pgm_hash;
        dst.out_slot = src.out_slot;
        dst.source_perm_hash = src.perm_hash;
        dst.module = src.module;
        dst.pgm_base = src.pgm_base;
        if (!src.frontend_done && (src.needs_compile || src.has_candidates)) {
            dst.code_copy.assign(src.code_span.begin(), src.code_span.end());
        }
        dst.user_data_copy = src.user_data_copy;
        dst.runtime_info_copy = src.runtime_info_copy;

        if (!src.is_new_program && src.program) {
            const bool capture_fetch =
                (s == static_cast<u32>(Shader::SwStage::Vertex)) &&
                (src.has_candidates || src.needs_compile || (!src.needs_compile && need_vtx_sharps));
            dst.snapshot_info =
                CloneStageInfoSnapshot(src.program->info, dst.snapshot_ud, capture_fetch);
        } else if (src.is_new_program && !src.frontend_done &&
                   s == static_cast<u32>(Shader::SwStage::Vertex) && src.prescan_has_fetch_shader) {
            Shader::ShaderParams sp{.user_data = dst.user_data_copy,
                                    .code = dst.code_copy,
                                    .hash = src.pgm_hash};
            dst.snapshot_info = std::make_unique<Shader::Info>(src.hw_stage, src.sw_stage, sp);
            dst.snapshot_info->pgm_base = src.pgm_base;
            dst.snapshot_info->flat_ud = dst.snapshot_info->user_data.data();
            dst.snapshot_info->mrt_mask = src.prescan_mrt_mask;
            dst.snapshot_info->has_fetch_shader = true;
            dst.snapshot_info->fetch_shader_sgpr_base = src.prescan_fetch_sgpr_base;
            Shader::Gcn::CaptureFetchSnapshot(*dst.snapshot_info);
        }
        if (!src.frontend_done && (src.needs_compile || src.has_candidates) &&
            !src.discover_srt_only) {
            if (src.is_new_program && src.srt_info && src.srt_info->walker_func &&
                src.srt_info->flattened_bufsize_dw > 0) {
                dst.pre_flattened_ud.resize(src.srt_info->flattened_bufsize_dw);
                const size_t n =
                    std::min<size_t>(dst.user_data_copy.size(), dst.pre_flattened_ud.size());
                std::copy_n(dst.user_data_copy.data(), n, dst.pre_flattened_ud.data());
                src.srt_info->walker_func(dst.user_data_copy.data(), dst.pre_flattened_ud.data());
            } else if (!src.is_new_program && dst.snapshot_info &&
                       dst.snapshot_info->srt_info.walker_func &&
                       !dst.snapshot_info->flattened_ud_buf.empty()) {
                dst.pre_flattened_ud = dst.snapshot_info->flattened_ud_buf;
            }
        }
        if (src.has_candidates && src.program) {
            dst.existing_candidates.reserve(src.program->modules.size());
            for (size_t i = 0; i < src.program->modules.size(); ++i) {
                const auto& m = src.program->modules[i];
                dst.existing_candidates.push_back(AsyncStageJob::CandidatePerm{
                    .module = m.module,
                    .spec = m.spec,
                    .perm_hash = HashCombine(src.pgm_hash, i),
                    .perm_idx = static_cast<u32>(i),
                });
            }
        }
        if (src.session) {
            dst.session = std::move(src.session);
        }
    }

    if (fetch_shader_ref) {
        job->fetch_shader = fetch_shader_ref.Get();
        job->has_fetch_shader = true;
    } else {
        const u32 vs_slot = static_cast<u32>(Shader::SwStage::Vertex);
        const auto& vs_dst = job->stages[vs_slot];
        if (vs_dst.session && vs_dst.session->info.fetch_snapshot) {
            job->fetch_shader = vs_dst.session->info.fetch_snapshot->data;
            job->has_fetch_shader = true;
        } else if (vs_dst.snapshot_info && vs_dst.snapshot_info->has_fetch_shader) {
            if (Shader::Gcn::ParseFetchShader(*vs_dst.snapshot_info, job->fetch_shader)) {
                job->has_fetch_shader = true;
            }
        }
    }

    in_flight_jobs_.insert(dedup_key);
    const u64 enq_seq = ++shader_prof.async_enqueued;
    if (shader_prof.enabled) {
        shader_prof.dirty = true;
        if (fe_total_ns >= shader_prof.threshold_ns) {
            char stg_buf[32];
            FormatStageMask(active_mask, stg_buf, sizeof(stg_buf));
            std::fprintf(stderr,
                         "[ShaderProf] ASYNC_ENQ #%llu 0x%016llx [%s] cap_fe=%.2fms "
                         "(dedup_skips=%llu)\n",
                         static_cast<unsigned long long>(enq_seq),
                         static_cast<unsigned long long>(std::hash<GraphicsPipelineKey>{}(graphics_key)),
                         stg_buf, NsToMs(fe_total_ns),
                         static_cast<unsigned long long>(shader_prof.async_dedup_skips));
            std::fflush(stderr);
        }
    }
    async_compiler->EnqueueGraphics(std::move(job));
    key_is_last = false;
    return nullptr;
}

void PipelineCache::ResetAsyncPlan(AsyncPlan& plan) noexcept {
    plan.active = false;
    plan.has_any_pending = false;
    plan.has_new_program_stage = false;
    for (auto& st : plan.stages) {
        if (st.active || st.session) {
            st = AsyncStageCapture{};
        }
    }
}

SHAD_NO_INLINE const GraphicsPipeline* PipelineCache::HandleAsyncStageMiss(u64 pipe_gen) {
    ResetAsyncPlan(async_plan_);
    async_plan_.active = true;
    active_async_plan_ = &async_plan_;
    const bool refreshed = RefreshGraphicsKey();
    active_async_plan_ = nullptr;
    if (!refreshed) {
        ResetAsyncPlan(async_plan_);
        if (shader_prof.cur.compiled_stages != 0) [[unlikely]] {
            FinishPipelineProf(false, 0, 0, 0, 0, 0, shader_prof.cur.compiled_mask, false);
        }
        return nullptr;
    }
    if (!async_plan_.has_any_pending) {
        if (const auto it_hit = graphics_pipelines.find(graphics_key);
            it_hit != graphics_pipelines.end()) {
            ResetAsyncPlan(async_plan_);
            std::memcpy(&last_graphics_key, &graphics_key, sizeof(graphics_key));
            last_graphics_pipeline = it_hit->second.get();
            last_graphics_pipe_gen = pipe_gen;
            last_key_stamp = liverpool->GetGfxStateStamp();
            key_is_last = true;
            return last_graphics_pipeline;
        }
    }
    const GraphicsPipeline* const result = HandleAsyncMiss(async_plan_, pipe_gen);
    ResetAsyncPlan(async_plan_);
    return result;
}

SHAD_NO_INLINE const GraphicsPipeline* PipelineCache::HandleAsyncPipelineMiss(u64 pipe_gen) {
    if (!IsDrawAsyncEligibleAfterStages()) {
        return CreateGraphicsPipelineSync(pipe_gen, false);
    }
    ResetAsyncPlan(async_plan_);
    async_plan_.active = true;
    for (u32 s = 0; s < MaxShaderStages; ++s) {
        const Shader::Info* info = infos[s];
        const vk::ShaderModule mod = modules[s];
        if (!info || !mod) {
            continue;
        }
        auto& st = async_plan_.stages[s];
        st.active = true;
        st.needs_compile = false;
        st.is_new_program = false;
        st.has_candidates = false;
        st.hw_stage = info->hw_stage;
        st.sw_stage = static_cast<Shader::SwStage>(s);
        st.pgm_hash = info->pgm_hash;
        st.out_slot = s;
        st.perm_hash = graphics_key.stage_hashes[s];
        const auto it_pgm = program_cache.find(info->pgm_hash);
        st.program = (it_pgm != program_cache.end()) ? it_pgm->second.get() : nullptr;
        st.module = mod;
        st.pgm_base = info->pgm_base;
    }
    const GraphicsPipeline* const result = HandleAsyncMiss(async_plan_, pipe_gen);
    ResetAsyncPlan(async_plan_);
    return result;
}

const GraphicsPipeline* PipelineCache::GetGraphicsPipeline(const DrawIndirectParams params) {
    ++graphics_lookups;
    PublishCompletedJobs();

    // The indirect draw's SGPR offsets reach the vertex runtime info without
    // passing through a register, so the register stamp does not cover them.
    // Both offsets are u16 at the only producer (Rasterizer::DrawIndirect), so
    // the packed word is injective - the same bound indirect_key_ already has.
    const u32 key = static_cast<u32>(params.vertex_sgpr_offset) |
                    (static_cast<u32>(params.instance_sgpr_offset) << 16);
    const bool params_changed = key != indirect_key_;
    draw_indirect_params = params;
    indirect_key_ = key;
    // pipe_gen invalidates the cached pair when ReplaceShader erases entries.
    const u64 pipe_gen =
        Skipcache::Framework::Instance().Gens().pipe_gen.load(std::memory_order_acquire);
    lookup_pipe_gen_ = pipe_gen;

    const bool async_eligible = IsDrawAsyncEligibleBeforeStages();
    if (key_stamp_reuse && !params_changed) {
        async_probe_only_ = async_eligible;
        async_probe_missed_ = false;
        const bool reused = ReuseGraphicsKey(pipe_gen);
        async_probe_only_ = false;
        const bool reuse_probe_missed = std::exchange(async_probe_missed_, false);
        if (reused) {
            if (shader_prof.cur.compiled_stages != 0) [[unlikely]] {
                FinishPipelineProf(false, 0, 0, 0, 0, 0, shader_prof.cur.compiled_mask, false);
            }
            return last_graphics_pipeline;
        }
        if (reuse_probe_missed) [[unlikely]] {
            return HandleAsyncStageMiss(pipe_gen);
        }
    }

    async_probe_only_ = async_eligible;
    async_probe_missed_ = false;
    const bool refreshed = RefreshGraphicsKey();
    async_probe_only_ = false;
    const bool stage_missed = std::exchange(async_probe_missed_, false);
    if (stage_missed) [[unlikely]] {
        return HandleAsyncStageMiss(pipe_gen);
    }
    if (!refreshed) {
        if (shader_prof.cur.compiled_stages != 0) [[unlikely]] {
            FinishPipelineProf(false, 0, 0, 0, 0, 0, shader_prof.cur.compiled_mask, false);
        }
        return nullptr;
    }

    // Registers the key does not read (viewport, scissor) restamp every draw,
    // so the restamp here keys the reuse on the stamp this key was last built
    // at, not on the one that first stored it.
    if (last_graphics_pipeline && pipe_gen == last_graphics_pipe_gen &&
        graphics_key == last_graphics_key) {
        last_key_stamp = liverpool->GetGfxStateStamp();
        key_is_last = true;
        ++key_refresh_same;
        if (shader_prof.cur.compiled_stages != 0) [[unlikely]] {
            FinishPipelineProf(false, 0, 0, 0, 0, 0, shader_prof.cur.compiled_mask, false);
        }
        return last_graphics_pipeline;
    }

    if (async_eligible) {
        if (const auto it_hit = graphics_pipelines.find(graphics_key);
            it_hit != graphics_pipelines.end()) {
            std::memcpy(&last_graphics_key, &graphics_key, sizeof(graphics_key));
            last_graphics_pipeline = it_hit->second.get();
            last_graphics_pipe_gen = pipe_gen;
            last_key_stamp = liverpool->GetGfxStateStamp();
            key_is_last = true;
            return last_graphics_pipeline;
        }
        return HandleAsyncPipelineMiss(pipe_gen);
    }

    return CreateGraphicsPipelineSync(pipe_gen, false);
}

// The stamp covers every register the key reads (context, SH and uconfig), so
// while it repeats the previous key's register-derived fields still hold; only
// the stage resolve can still change the key, which falls back to the full
// refresh. The Fragment runtime-info slot must be stamp-current: its rebuild
// reads the key's color buffers, which the full refresh has already masked.
bool PipelineCache::ReuseGraphicsKey(u64 pipe_gen) {
    const u64 stamp = liverpool->GetGfxStateStamp();
    const auto& fs_slot = ri_stamp[static_cast<u32>(SwStage::Fragment)];
    if (!last_graphics_pipeline || pipe_gen != last_graphics_pipe_gen || stamp != last_key_stamp ||
        !fs_slot.valid || fs_slot.stamp != stamp) {
        ++key_reuse_stamp_misses;
        return false;
    }
    if (!key_is_last) {
        std::memcpy(&graphics_key, &last_graphics_key, sizeof(graphics_key));
        key_is_last = true;
    }
    // The stage resolve writes only the stage hashes, the MRT mask and the
    // attachment count (the vertex formats are dynamic here), so those three
    // are the whole compare.
    const bool resolved = RefreshGraphicsStages(key_reuse_hash_diff);
    if (!resolved) {
        key_is_last = false;
        ++key_reuse_rebuilds;
        return false;
    }
    const bool stages_changed = key_reuse_hash_diff
                                    ? stage_hash_diff != 0
                                    : graphics_key.stage_hashes != last_graphics_key.stage_hashes;
    key_reuse_diff_decisions += key_reuse_hash_diff;
    if (stages_changed || graphics_key.mrt_mask != last_graphics_key.mrt_mask ||
        graphics_key.num_color_attachments != last_graphics_key.num_color_attachments) {
        key_is_last = false;
        ++key_reuse_rebuilds;
        return false;
    }
    ++key_reuse_hits;
    if (!key_reuse_validate) {
        return true;
    }
    if (RefreshGraphicsKey() && graphics_key == last_graphics_key) {
        key_is_last = true;
        return true;
    }
    ++key_reuse_mismatches;
    LOG_ERROR(Render_Vulkan, "stamp-reused graphics key differs from a full refresh at stamp {}",
              stamp);
    return false;
}

// A stored spec whose info points elsewhere came from the serialized cache;
// its compare is not meaningful, so only live-info permutations are checked.
void PipelineCache::ValidateSpecHit(const Program& program, u32 hit_idx, const Shader::Info& info,
                                    const Shader::RuntimeInfo& runtime_info,
                                    Shader::Backend::Bindings start) {
    const auto& stored = program.modules[hit_idx].spec;
    if (stored.info != &program.info) {
        return;
    }
    spec_scratch.Rebuild(info, runtime_info, profile, start);
    if (!(stored == spec_scratch)) {
        ++specfp_validate_misses;
        LOG_ERROR(Render_Vulkan,
                  "canonical fingerprint hit on permutation {} of {:#x} differs from the rebuilt "
                  "specialization",
                  hit_idx, info.pgm_hash);
    }
}

// Default-off tripwire: re-derives the fused fold's diff word from the pre-gather copy and
// the refilled slot, so a wrong accumulator shows up as a counter rather than a bad hit.
SHAD_NO_INLINE void PipelineCache::NoteFusedDiff(const u8* before, const u8* after, size_t key_len,
                                                 u64 diff) {
    u64 ref = 0;
    size_t i = 0;
    for (; i + 8 <= key_len; i += 8) {
        u64 a, b;
        std::memcpy(&a, before + i, 8);
        std::memcpy(&b, after + i, 8);
        ref |= a ^ b;
    }
    if (i < key_len) {
        u32 a, b;
        std::memcpy(&a, before + i, 4);
        std::memcpy(&b, after + i, 4);
        ref |= a ^ b;
    }
    if (ref != diff) {
        ++specfp_fused_miss;
    }
}

void PipelineCache::DumpColorMaskStats(u64 emit_skips) {
    if (graphics_pipelines.empty()) {
        return;
    }
    LOG_INFO(Render_Skipcache,
             "[SkipCache] CWMASK static={} pipes={} nonfull={} emitskip={} draws={} per300f",
             instance.IsDynamicColorWriteMaskEnabled() ? 0 : 1, graphics_pipelines.size(),
             nonfull_mask_pipelines, emit_skips, graphics_lookups);
    graphics_lookups = 0;
}

void PipelineCache::DumpRuntimeInfoMemoStats() {
    if (!ri_input_memo) {
        return;
    }
    LOG_INFO(Render_Skipcache,
             "[SkipCache] RIMEMO hits={} misses={} restores={} vmiss={} fused={} scan={} per300f",
             rimemo_hits, rimemo_misses, rimemo_restores, rimemo_vmiss, rimemo_fused, rimemo_scan);
    rimemo_hits = rimemo_misses = rimemo_restores = rimemo_vmiss = rimemo_fused = rimemo_scan = 0;
}

void PipelineCache::DumpLayoutStats() {
    if (!share_layouts) {
        return;
    }
    LOG_INFO(Render_Skipcache, "[SkipCache] LAYOUTS shapes={} pipelines={}", layouts.NumLayouts(),
             graphics_pipelines.size() + compute_pipelines.size());
}

void PipelineCache::DumpHeapPipelineStats() {
    u64 heap = 0;
    u64 arrays = 0;
    for (const auto& [key, pipeline] : graphics_pipelines) {
        heap += !pipeline->UsesPushDescriptors();
        arrays += pipeline->HasDescriptorArrays();
    }
    for (const auto& [key, pipeline] : compute_pipelines) {
        heap += !pipeline->UsesPushDescriptors();
        arrays += pipeline->HasDescriptorArrays();
    }
    LOG_INFO(Render_Skipcache, "[SkipCache] HEAPPIPES heap={} arrays={} of {}", heap, arrays,
             graphics_pipelines.size() + compute_pipelines.size());
}

void PipelineCache::DumpDescHeapStats() {
    const auto hs = desc_heap.DrainStats();
    if (hs.commits == 0) {
        return;
    }
    LOG_INFO(Render_Skipcache,
             "[SkipCache] DESCHEAP commits={} reused={} fresh={} live={} pools={} per300f",
             hs.commits, hs.reused, hs.fresh, hs.live, hs.pools);
}

void PipelineCache::DumpSpecFpStats() {
    if (spec_fp_canonical == 0) {
        return;
    }
    LOG_INFO(Render_Skipcache,
             "[SkipCache] SPECFP slot={} mru={} mru2={} table={} rebuild={} vmiss={} inplace_kb={} "
             "rihash={} front={} pf={} fused={} fusedmiss={} per300f",
             specfp_slot_hits, specfp_mru_hits, specfp_mru2_hits, specfp_table_hits,
             specfp_rebuilds, specfp_validate_misses, specfp_inplace_bytes >> 10, specfp_ri_rehash,
             specfp_front_hits, specfp_slot_pf, specfp_fused, specfp_fused_miss);
    specfp_slot_hits = specfp_mru_hits = specfp_mru2_hits = specfp_table_hits = specfp_rebuilds =
        specfp_validate_misses = specfp_inplace_bytes = specfp_ri_rehash = specfp_front_hits =
            specfp_slot_pf = specfp_fused = specfp_fused_miss = 0;
    if (gather_input_memo) {
        LOG_INFO(Render_Skipcache,
                 "[SkipCache] GIMEMO probes={} hits={} wprobes={} whits={} recs={} big={} dw={} "
                 "per300f",
                 gim_probes, gim_hits, gim_wprobes, gim_whits, gim_recs, gim_big, gim_dw);
        gim_probes = gim_hits = gim_wprobes = gim_whits = gim_recs = gim_big = gim_dw = 0;
    }
}

void PipelineCache::NoteSharpVerdicts(const Shader::Info& info) {
    for (const auto& d : info.buffers) {
        ++(d.sharp_fetch.direct ? sharp_direct_buf : sharp_slow_buf);
    }
    for (const auto& d : info.images) {
        ++(d.sharp_fetch.direct ? sharp_direct_img : sharp_slow_img);
    }
    for (const auto& d : info.samplers) {
        ++(d.sharp_fetch.direct ? sharp_direct_smp : sharp_slow_smp);
    }
}

void PipelineCache::DumpSharpReadStats() {
    // img/buf/smp are direct/slow descriptor counts cumulative over program creation;
    // gslow/bslow are this window's gather image and buffer reads that assembled
    // through Fetch; bconst the buffer reads keyed as zero without assembling.
    LOG_INFO(Render_Skipcache,
             "[SkipCache] SHARPREAD img={}/{} buf={}/{} smp={}/{} gslow={} bslow={} bconst={} "
             "per300f",
             sharp_direct_img, sharp_slow_img, sharp_direct_buf, sharp_slow_buf, sharp_direct_smp,
             sharp_slow_smp, sharp_gather_slow_reads, sharp_gather_slow_buffers,
             sharp_gather_const_buffers);
    sharp_gather_slow_reads = sharp_gather_slow_buffers = sharp_gather_const_buffers = 0;
}

void PipelineCache::DumpProgramIdentityStats() {
    if (pgmid_map_hits == 0 && pgmid_map_probes == 0) {
        return;
    }
    LOG_INFO(Render_Skipcache,
             "[SkipCache] PGMID map_hits={} map_probes={} params_hits={} params_misses={} "
             "table_hits={} table_misses={} pf={} per300f",
             pgmid_map_hits, pgmid_map_probes, params_hits, params_misses, params_table_hits,
             params_table_misses, params_prefetches);
    pgmid_map_hits = pgmid_map_probes = params_hits = params_misses = 0;
    params_table_hits = params_table_misses = params_prefetches = 0;
}

void PipelineCache::DumpKeyReuseStats() {
    if (!key_stamp_reuse) {
        return;
    }
    LOG_INFO(Render_Skipcache,
             "[SkipCache] KEYREUSE hits={} rebuilds={} misses={} mismatches={} hdiff={} "
             "samekey={} per300f",
             key_reuse_hits, key_reuse_rebuilds, key_reuse_stamp_misses, key_reuse_mismatches,
             key_reuse_diff_decisions, key_refresh_same);
    key_reuse_hits = key_reuse_rebuilds = key_reuse_stamp_misses = key_reuse_mismatches = 0;
    key_reuse_diff_decisions = key_refresh_same = 0;
}

const ComputePipeline* PipelineCache::GetComputePipeline() {
    PublishCompletedJobs();
    lookup_pipe_gen_ =
        Skipcache::Framework::Instance().Gens().pipe_gen.load(std::memory_order_acquire);
    if (!RefreshComputeKey()) {
        if (shader_prof.cur.compiled_stages != 0) [[unlikely]] {
            FinishPipelineProf(true, 0, 0, 0, 0, 0, shader_prof.cur.compiled_mask, false);
        }
        return nullptr;
    }
    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<ComputePipelineKey>{}(compute_key);
        LOG_INFO(Render_Vulkan, "Compiling compute pipeline {:#x}", pipeline_hash);

        ComputePipeline::SerializationSupport sdata{};
        const auto prof_t0 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                                 : std::chrono::steady_clock::time_point{};
        if (pre_compile_hook_) {
            pre_compile_hook_(pre_compile_user_);
        }
        const auto prof_t1 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                                 : std::chrono::steady_clock::time_point{};
        it.value() = std::make_unique<ComputePipeline>(
            instance, scheduler, desc_heap, share_layouts ? &layouts : nullptr, profile,
            *pipeline_cache, compute_key, *infos[0], modules[0], sdata, false);
        const auto prof_t2 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                                 : std::chrono::steady_clock::time_point{};
        RegisterPipelineData(compute_key, sdata);
        ++num_new_pipelines;
        const auto prof_t3 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                                 : std::chrono::steady_clock::time_point{};

        if (shader_prof.enabled) {
            const u64 hook_ns = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(prof_t1 - prof_t0).count());
            const u64 pipe_ns = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(prof_t2 - prof_t1).count());
            const u64 reg_ns = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(prof_t3 - prof_t2).count());
            FinishPipelineProf(true, pipeline_hash, hook_ns, pipe_ns, it->second->VkCreateNs(),
                               reg_ns, 1u << static_cast<u32>(SwStage::Compute), true);
        }

        if (EmulatorSettings.IsShaderCollect()) {
            auto& m = modules[0];
            module_related_pipelines[m].emplace_back(compute_key);
        }
    } else if (shader_prof.cur.compiled_stages != 0) [[unlikely]] {
        FinishPipelineProf(true, std::hash<ComputePipelineKey>{}(compute_key), 0, 0, 0, 0,
                           shader_prof.cur.compiled_mask, false);
    }
    return it->second.get();
}

bool PipelineCache::RefreshGraphicsKey() {
    std::memset(&graphics_key, 0, sizeof(GraphicsPipelineKey));
    key_is_last = false;
    const auto& regs = liverpool->regs;
    auto& key = graphics_key;

    const bool db_enabled = regs.depth_buffer.DepthValid() || regs.depth_buffer.StencilValid();

    key.z_format = regs.depth_buffer.DepthValid() ? regs.depth_buffer.z_info.format
                                                  : AmdGpu::DepthBuffer::ZFormat::Invalid;
    key.stencil_format = regs.depth_buffer.StencilValid()
                             ? regs.depth_buffer.stencil_info.format
                             : AmdGpu::DepthBuffer::StencilFormat::Invalid;
    key.depth_clamp_enable = !regs.depth_render_override.disable_viewport_clamp;
    key.depth_clip_enable = regs.clipper_control.ZclipEnable();
    key.clip_space = regs.clipper_control.clip_space;
    key.provoking_vtx_last = regs.polygon_control.provoking_vtx_last;
    key.prim_type = regs.primitive_type;
    key.polygon_mode = regs.polygon_control.PolyMode();
    key.patch_control_points =
        regs.stage_enable.hs_en ? regs.ls_hs_config.hs_input_control_points : 0;
    key.logic_op = regs.color_control.rop3;
    key.depth_samples = db_enabled ? regs.depth_buffer.NumSamples() : 1;
    key.num_samples = key.depth_samples;
    key.cb_shader_mask = regs.color_shader_mask;

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;

    // First pass to fill render target information needed by shader recompiler
    for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        if (!col_buf || !regs.color_target_mask.GetMask(cb)) {
            // No attachment bound or writing to it is disabled.
            continue;
        }

        // Fill color target information
        auto& color_buffer = key.color_buffers[cb];
        color_buffer.data_format = col_buf.GetDataFmt();
        color_buffer.num_format = col_buf.GetNumberFmt();
        color_buffer.num_conversion = col_buf.GetNumberConversion();
        color_buffer.export_format = regs.color_export_format.GetFormat(cb);
        color_buffer.swizzle = col_buf.Swizzle();

        const auto& bc = regs.blend_control[cb];
        color_buffer.blend_self_scale =
            bc.enable && !col_buf.info.blend_bypass &&
            (bc.color_func == AmdGpu::BlendControl::BlendFunc::Min ||
             bc.color_func == AmdGpu::BlendControl::BlendFunc::Max) &&
            bc.color_src_factor == AmdGpu::BlendControl::BlendFactor::SrcColor &&
            bc.color_dst_factor == AmdGpu::BlendControl::BlendFactor::DstColor;
    }

    // Compile and bind shader stages
    if (!RefreshGraphicsStages(false)) {
        return false;
    }

    // Second pass to mask out render targets not written by shader and fill remaining info
    u8 color_samples = 0;
    bool all_color_samples_same = true;
    // Local accumulator; nothing in the loop reads key.num_samples.
    u8 num_samples = key.num_samples;
    for (s32 cb = 0; cb < key.num_color_attachments && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (!col_buf || !target_mask) {
            continue;
        }
        if ((key.mrt_mask & (1u << cb)) == 0) {
            std::memset(&key.color_buffers[cb], 0, sizeof(Shader::PsColorBuffer));
            continue;
        }

        // Fill color blending information
        if (regs.blend_control[cb].enable && !col_buf.info.blend_bypass) {
            key.blend_controls[cb] = regs.blend_control[cb];
        }

        // Apply swizzle to target mask. Reading the register rather than pass one's key line is
        // safe: regs cannot change across RefreshGraphicsStages().
        key.write_masks[cb] = vk::ColorComponentFlags{col_buf.Swizzle().ApplyMask(target_mask)};

        // Fill color samples
        const u8 prev_color_samples = std::exchange(color_samples, col_buf.NumSamples());
        all_color_samples_same &= color_samples == prev_color_samples || prev_color_samples == 0;
        key.color_samples[cb] = color_samples;
        num_samples = std::max(num_samples, color_samples);
    }
    key.num_samples = num_samples;

    // Force all color samples to match depth samples to avoid unsupported MSAA configuration
    if (color_samples != 0) {
        const bool depth_mismatch = db_enabled && color_samples != key.depth_samples;
        if (!all_color_samples_same && !instance.IsMixedAnySamplesSupported() ||
            all_color_samples_same && depth_mismatch && !instance.IsMixedDepthSamplesSupported()) {
            key.color_samples.fill(key.depth_samples);
            key.num_samples = key.depth_samples;
        }
    }

    return true;
}

// Every record here is followed by GetProgram inserting that hash, so a memo
// hit never feeds a compile path's params.code. A null compute address takes
// the search.
template <typename Pgm>
Shader::ShaderParams PipelineCache::ResolveParams(SwStage l_stage, const Pgm& pgm) {
    if (!shader_params_memo) {
        return AmdGpu::GetParams(pgm);
    }
    auto& id = stage_identity[static_cast<u32>(l_stage)];
    const u32* const code = pgm.template Address<u32*>();
    if (code && id.code != code && !identity_table.empty()) {
        // Evict the front (it holds the last resolve's program) into the table before replacing it.
        // A table hit is accepted only on the search's own anchors, the 0xBEEB03FF token and the
        // trailer position; the hash re-read below validates it. A written-back entry has hash ==
        // program_hash, so a failed re-read carries a program GetProgram's hash test rejects.
        if (id.code) {
            identity_table[IdentitySlot(id.code)].id = id;
        }
        const auto& e = identity_table[IdentitySlot(code)].id;
        if (e.code == code && code[0] == 0xBEEB03FF &&
            e.hash_ptr ==
                &std::bit_cast<const AmdGpu::BinaryInfo*>(code + (code[1] + 1) * 2)->shader_hash) {
            id = e;
            ++params_table_hits;
        } else {
            ++params_table_misses;
        }
    }
    if (code && id.code == code) {
        // memcpy: on the linear-scan branch the BinaryInfo is only 4-byte aligned.
        u64 hash;
        std::memcpy(&hash, id.hash_ptr, sizeof(hash));
        if (hash == id.hash) {
            ++params_hits;
            return {.user_data = pgm.user_data, .code = std::span{code, id.len_dw}, .hash = hash};
        }
    }
    ++params_misses;
    const auto& bininfo = AmdGpu::SearchBinaryInfo(code);
    id.code = code;
    id.hash_ptr = &bininfo.shader_hash;
    id.hash = bininfo.shader_hash;
    id.len_dw = bininfo.length / sizeof(u32);
    return {.user_data = pgm.user_data, .code = std::span{code, id.len_dw}, .hash = id.hash};
}

bool PipelineCache::RefreshGraphicsStages(bool track_hash_diff) {
    const auto& regs = liverpool->regs;
    auto& key = graphics_key;
    fetch_shader_ref = {};
    stage_hash_diff = 0;

    // An armed resolve accumulates old ^ new per stage hash it writes, so the
    // reuse decision never reloads the array right after these stores.
    const auto store_hash = [&](u32 idx, u64 hash) {
        if (track_hash_diff) {
            stage_hash_diff |= key.stage_hashes[idx] ^ hash;
        }
        key.stage_hashes[idx] = hash;
    };
    Shader::Backend::Bindings binding{};
    const auto bind_stage = [&](HwStage stage_in, SwStage stage_out) -> bool {
        const auto stage_in_idx = static_cast<u32>(stage_in);
        const auto stage_out_idx = static_cast<u32>(stage_out);
        if (!regs.stage_enable.IsStageEnabled(stage_in_idx)) {
            store_hash(stage_out_idx, 0);
            infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto* pgm = regs.ProgramForStage(stage_in_idx);
        if (!pgm || !pgm->Address<u32*>()) {
            store_hash(stage_out_idx, 0);
            infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto params = ResolveParams(stage_out, *pgm);
        store_hash(stage_out_idx, GetProgram(stage_in, stage_out, params, binding, stage_out_idx));
        if (async_probe_missed_) {
            return false;
        }
        return true;
    };

    infos.fill(nullptr);
    modules.fill(nullptr);

    if (!identity_table.empty() &&
        regs.stage_enable.raw == static_cast<u32>(AmdGpu::ShaderStageEnable::VgtStages::Vs)) {
        // The Vertex lines are demanded after the Fragment resolve: the code
        // start by the token check or the search, the remembered hash line by
        // the re-read when the front or the table names this program.
        if (const u32* code = regs.vs_program.Address<u32*>()) {
            const auto& vid = stage_identity[static_cast<u32>(SwStage::Vertex)];
            const auto& e = identity_table[IdentitySlot(code)].id;
            const StageIdentity* known = vid.code == code ? &vid : e.code == code ? &e : nullptr;
            __builtin_prefetch(code, 0, 3);
            if (known) {
                __builtin_prefetch(known->hash_ptr, 0, 3);
            }
            ++params_prefetches;
        }
    }

    bind_stage(HwStage::Fragment, SwStage::Fragment);
    if (async_probe_missed_) {
        return false;
    }

    const auto* fs_info = infos[static_cast<u32>(SwStage::Fragment)];
    key.mrt_mask = fs_info ? fs_info->mrt_mask : 0u;
    // Shader::Info::mrt_mask is u8, which is the only thing bounding this to
    // NUM_COLOR_BUFFERS; the second color loop indexes both regs.color_buffers and
    // key.color_buffers with it.
    key.num_color_attachments = std::bit_width(key.mrt_mask);

    switch (regs.stage_enable.raw) {
    case AmdGpu::ShaderStageEnable::VgtStages::EsGs:
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Vertex, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHsEsGs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::Vs:
        bind_stage(HwStage::Vertex, SwStage::Vertex);
        if (async_probe_missed_) {
            return false;
        }
        break;
    default:
        LOG_WARNING(Render_Vulkan, "unimplemented shader stage {}", (u32)regs.stage_enable.raw);
        return false;
    }

    const auto* vs_info = infos[static_cast<u32>(Shader::SwStage::Vertex)];
    if (!instance.IsVertexInputDynamicState() && vs_info) {
        // Without vertex input dynamic state, the pipeline needs to specialize on format.
        // Stride will still be handled outside the pipeline using dynamic state.
        const auto fill_vertex_formats = [&](const auto& attribs) {
            u32 vertex_binding = 0;
            for (size_t i = 0; i < attribs.size(); ++i) {
                const auto buffer = vs_info->fetch_snapshot ? vs_info->fetch_snapshot->sharps[i]
                                                            : attribs[i].GetSharp(*vs_info);
                ASSERT_MSG(vertex_binding < MaxVertexBufferCount,
                           "Vertex attribute binding count exceeded limit: {} >= {}",
                           vertex_binding, MaxVertexBufferCount);
                key.vertex_buffer_formats[vertex_binding++] =
                    Vulkan::LiverpoolToVK::SurfaceFormat(buffer.GetDataFmt(),
                                                         buffer.GetNumberFmt());
            }
        };
        if (fetch_shader_ref || vs_info->fetch_snapshot) {
            const auto& attribs = vs_info->fetch_snapshot ? vs_info->fetch_snapshot->data.attributes
                                                          : fetch_shader_ref.Get().attributes;
            fill_vertex_formats(attribs);
        } else if (vs_info->has_fetch_shader) {
            Shader::Gcn::FetchShaderData live_fetch{};
            if (Shader::Gcn::ParseFetchShader(*vs_info, live_fetch)) {
                fill_vertex_formats(live_fetch.attributes);
            }
        }
    }

    return true;
}

bool PipelineCache::RefreshComputeKey() {
    Shader::Backend::Bindings binding{};
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto cs_params = ResolveParams(SwStage::Compute, cs_pgm);
    // The compute program publishes into slot 0, which the compute lookup
    // dereferences; compute stages carry no fetch shader.
    compute_key.value =
        GetProgram(Shader::HwStage::Compute, SwStage::Compute, cs_params, binding, 0);
    return true;
}

vk::ShaderModule PipelineCache::CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                              const std::span<const u32>& code, size_t perm_idx,
                                              Shader::Backend::Bindings& binding) {
    const auto cm_t0 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                           : std::chrono::steady_clock::time_point{};
    if (pre_compile_hook_) {
        pre_compile_hook_(pre_compile_user_);
    }
    const u32 start_unified = binding.unified;
    LOG_INFO(Render_Vulkan, "Compiling {} shader {:#x} {}", info.hw_stage, info.pgm_hash,
             perm_idx != 0 ? "(permutation)" : "");
    DumpShader(code, info.pgm_hash, info.hw_stage, perm_idx, "bin");

    const auto tr_t0 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                           : std::chrono::steady_clock::time_point{};
    const auto ir_program = Shader::TranslateProgram(code, pools, info, runtime_info, profile);
    info.ResolveDirectReads();
    const auto spv_t0 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                            : std::chrono::steady_clock::time_point{};
    auto spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, ir_program, binding);
    const auto mod_t0 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                            : std::chrono::steady_clock::time_point{};
    DumpShader(spv, info.pgm_hash, info.hw_stage, perm_idx, "spv");

    vk::ShaderModule module;

    auto patch = GetShaderPatch(info.pgm_hash, info.hw_stage, perm_idx, "spv");
    const bool is_patched = patch && EmulatorSettings.IsPatchShaders();
    if (is_patched) {
        LOG_INFO(Loader, "Loaded patch for {} shader {:#x}", info.hw_stage, info.pgm_hash);
        ScanCommutingBufferAtomics(info, *patch, start_unified, false);
        module = CompileSPV(*patch, instance.GetDevice());
    } else {
        ScanCommutingBufferAtomics(info, spv, start_unified, false);
        module = CompileSPV(spv, instance.GetDevice());
    }
    const auto mod_t1 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                            : std::chrono::steady_clock::time_point{};

    RegisterShaderBinary(std::move(spv), info.pgm_hash, perm_idx);

    const auto name = GetShaderName(info.hw_stage, info.pgm_hash, perm_idx);
    Vulkan::SetObjectName(instance.GetDevice(), module, name);
    if (EmulatorSettings.IsShaderCollect()) {
        DebugState.CollectShader(name, info.sw_stage, module, spv, code,
                                 patch ? *patch : std::span<const u32>{}, is_patched);
    }
    if (shader_prof.enabled) {
        const auto cm_t1 = std::chrono::steady_clock::now();
        const u64 tr_ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(spv_t0 - tr_t0).count());
        const u64 spv_ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(mod_t0 - spv_t0).count());
        const u64 mod_ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(mod_t1 - mod_t0).count());
        const u64 tot_ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(cm_t1 - cm_t0).count());
        RecordShaderCompileProf(tr_ns, spv_ns, mod_ns, tot_ns, info.sw_stage);
    }
    return module;
}

// Single publish point for every GetProgram exit: infos/modules feed the pipeline lookups,
// the fetch shader ref the vertex format walk; compute stages carry none.
SHAD_FORCE_INLINE u64 PipelineCache::Publish(u32 out_slot, SwStage l_stage,
                                             const Shader::Info* out_info, vk::ShaderModule module,
                                             const Program* pgm, u32 perm_idx, u64 hash) {
    DEBUG_ASSERT(out_slot < MaxShaderStages);
    infos[out_slot] = out_info;
    modules[out_slot] = module;
    const FetchShaderRef ref{pgm, perm_idx};
    if (l_stage != SwStage::Compute && ref) {
        fetch_shader_ref = ref;
    }
    if (active_async_plan_ && active_async_plan_->active && out_info) [[unlikely]] {
        auto& st = active_async_plan_->stages[out_slot];
        st.active = true;
        st.needs_compile = false;
        st.is_new_program = false;
        st.has_candidates = false;
        st.hw_stage = out_info->hw_stage;
        st.sw_stage = l_stage;
        st.pgm_hash = out_info->pgm_hash;
        st.out_slot = out_slot;
        st.perm_hash = hash;
        st.perm_idx = perm_idx;
        st.program = pgm;
        st.module = module;
    }
    return hash;
}

// The first-ever build of a program: a few hundred calls per session, each
// carrying a StageSpecialization that must not sit in GetProgram's frame.
u64 PipelineCache::CreateProgramSlow(HwStage stage, SwStage l_stage,
                                     const Shader::ShaderParams& params,
                                     Shader::Backend::Bindings& binding, u32 out_slot,
                                     std::unique_ptr<Program>& created_slot, StageIdentity& id) {
    if (shader_prof.enabled) {
        ++shader_prof.new_programs;
    }
    srt_cache_.erase(params.hash);
    prescan_cache_.erase(HashCombine(params.hash, static_cast<u64>(l_stage)));
    const auto& runtime_info = runtime_infos[static_cast<u32>(l_stage)];
    created_slot = std::make_unique<Program>(stage, l_stage, params);
    auto start = binding;
    auto ri_compile = runtime_info;
    const auto module = CompileModule(created_slot->info, ri_compile, params.code, 0, binding);
    NoteSharpVerdicts(created_slot->info);
    auto spec = Shader::StageSpecialization(created_slot->info, ri_compile, profile, start);
    const auto perm_hash = HashCombine(params.hash, 0);

    if (spec_fp_cache) {
        spec.ComputeSig();
    }
    RegisterShaderMeta(created_slot->info, spec.fetch_shader_data, spec, perm_hash, 0);
    created_slot->AddPermut(module, std::move(spec));
    id.program = created_slot.get();
    id.program_hash = params.hash;
    return Publish(out_slot, l_stage, &created_slot->info, module, created_slot.get(), 0u,
                   perm_hash);
}

void PipelineCache::InitDeferredKnownStage(Shader::HwStage stage, Shader::SwStage l_stage,
                                           const Shader::ShaderParams& params,
                                           const Shader::RuntimeInfo& runtime_info,
                                           const Program* program, u32 out_slot, bool needs_compile,
                                           bool has_candidates) {
    const auto fe_t0 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                           : std::chrono::steady_clock::time_point{};
    auto& st = active_async_plan_->stages[out_slot];
    st.active = true;
    st.needs_compile = needs_compile;
    st.is_new_program = false;
    st.has_candidates = has_candidates;
    st.frontend_done = false;
    st.discover_srt_only = false;
    st.prescan_checked = false;
    st.prescan_has_fetch_shader = false;
    st.prescan_fetch_sgpr_base = 0;
    st.hw_stage = stage;
    st.sw_stage = l_stage;
    st.pgm_hash = params.hash;
    st.out_slot = out_slot;
    st.program = program;
    st.srt_info = nullptr;
    st.module = nullptr;
    st.session.reset();
    SnapshotAsyncStageInputs(st, params, runtime_info);
    st.fe_ns = shader_prof.enabled
                   ? static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now() - fe_t0)
                                          .count())
                   : 0;
    active_async_plan_->has_any_pending = true;
    infos[out_slot] = &program->info;
    modules[out_slot] = nullptr;
}

u64 PipelineCache::GetProgram(HwStage stage, SwStage l_stage, const Shader::ShaderParams& params,
                              Shader::Backend::Bindings& binding, u32 out_slot) {
    const bool non_tess =
        l_stage != SwStage::TessellationControl && l_stage != SwStage::TessellationEval;
    auto& ri_slot = ri_stamp[static_cast<u32>(l_stage)];
    if (slot_prefetch && non_tess) {
        // Warms the slot lines the fold reads and writes: the header and the
        // first 256 bytes of the key, issued ahead of the runtime info and
        // the gather.
        const auto* p = reinterpret_cast<const char*>(&gather_slots[static_cast<u32>(l_stage)]);
        for (u32 i = 0; i < 5; ++i) {
            __builtin_prefetch(p + i * 64, 1, 3);
        }
    }
    const bool stampable =
        ri_stamp_gate && (stage == HwStage::Vertex || stage == HwStage::Fragment);
    const u64 reg_stamp = stampable ? liverpool->GetGfxStateStamp() : 0;
    if (!stampable || !ri_slot.valid || ri_slot.stamp != reg_stamp ||
        ri_slot.stage != static_cast<u8>(stage) ||
        (stage == HwStage::Vertex && ri_slot.indirect_key != indirect_key_)) {
        if (!ri_input_memo || !MemoRuntimeInfo(stage, l_stage, ri_slot)) {
            BuildRuntimeInfo(stage, l_stage);
            ri_memo_last[static_cast<u32>(l_stage)] = nullptr;
            ri_slot.hash_valid = false;
        }
        ri_slot.stamp = reg_stamp;
        ri_slot.stage = static_cast<u8>(stage);
        ri_slot.indirect_key = indirect_key_;
        ri_slot.valid = stampable;
    }
    // Reference, not a copy: the member lives until the next BuildRuntimeInfo. Compile
    // branches copy it first because CompileModule rewrites tess/fragment fields through its
    // reference, and a new program's spec must be built from that same mutated copy.
    const auto& runtime_info = runtime_infos[static_cast<u32>(l_stage)];
    auto& id = stage_identity[static_cast<u32>(l_stage)];
    Program* program = id.program && id.program_hash == params.hash ? id.program : nullptr;
    if (program) {
        ++pgmid_map_hits;
    } else {
        ++pgmid_map_probes;
        if (async_probe_only_ || active_async_plan_) {
            const auto it_pgm = program_cache.find(params.hash);
            if (it_pgm == program_cache.end()) {
                if (async_probe_only_) {
                    async_probe_missed_ = true;
                    return 0;
                }
                const auto fe_t0 = shader_prof.enabled ? std::chrono::steady_clock::now()
                                                       : std::chrono::steady_clock::time_point{};
                const u64 prescan_key = HashCombine(params.hash, static_cast<u64>(l_stage));
                Shader::FrontendPrescan prescan{};
                if (const auto it_ps = prescan_cache_.find(prescan_key);
                    it_ps != prescan_cache_.end()) {
                    prescan = it_ps->second;
                } else {
                    prescan = Shader::PrescanStage(params.code, l_stage);
                    prescan_cache_.try_emplace(prescan_key, prescan);
                }
                auto& st = active_async_plan_->stages[out_slot];
                st.active = true;
                st.needs_compile = true;
                st.is_new_program = true;
                st.has_candidates = false;
                st.discover_srt_only = false;
                st.hw_stage = stage;
                st.sw_stage = l_stage;
                st.pgm_hash = params.hash;
                st.out_slot = out_slot;
                st.program = nullptr;
                st.srt_info = nullptr;
                st.module = nullptr;
                st.prescan_checked = true;
                st.prescan_mrt_mask = prescan.mrt_mask;
                st.prescan_maybe_writes_storage = prescan.maybe_writes_storage;
                st.prescan_has_fetch_shader = prescan.has_fetch_shader;
                st.prescan_fetch_sgpr_base = prescan.fetch_shader_sgpr_base;
                if (prescan.maybe_writes_storage) {
                    st.frontend_done = true;
                    st.session = CaptureStageSessionAsync(stage, l_stage, params, runtime_info,
                                                          profile, shader_prof.enabled, st.fe_ns);
                    infos[out_slot] = &st.session->info;
                } else {
                    st.frontend_done = false;
                    st.session.reset();
                    SnapshotAsyncStageInputs(st, params, runtime_info);
                    if (prescan.uses_smrd) {
                        if (const auto it_srt = srt_cache_.find(params.hash);
                            it_srt != srt_cache_.end()) {
                            st.srt_info = &it_srt->second;
                        } else {
                            st.discover_srt_only = true;
                        }
                    }
                    auto& stub = deferred_stub_infos_[out_slot];
                    stub.hw_stage = stage;
                    stub.sw_stage = l_stage;
                    stub.pgm_hash = params.hash;
                    stub.mrt_mask = prescan.mrt_mask;
                    stub.has_fetch_shader = prescan.has_fetch_shader;
                    stub.fetch_shader_sgpr_base = prescan.fetch_shader_sgpr_base;
                    stub.pgm_base = params.Base();
                    const size_t ud_n =
                        std::min<size_t>(params.user_data.size(), st.user_data_copy.size());
                    stub.user_data = std::span<const u32>{st.user_data_copy.data(), ud_n};
                    stub.flat_ud = st.user_data_copy.data();
                    stub.fetch_snapshot.reset();
                    st.fe_ns =
                        shader_prof.enabled
                            ? static_cast<u64>(
                                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - fe_t0)
                                      .count())
                            : 0;
                    infos[out_slot] = &stub;
                }
                active_async_plan_->has_any_pending = true;
                active_async_plan_->has_new_program_stage = true;
                modules[out_slot] = nullptr;
                return HashCombine(params.hash, ~0ULL);
            }
            program = it_pgm.value().get();
            id.program = program;
            id.program_hash = params.hash;
        } else {
            auto [it_pgm, new_program] = program_cache.try_emplace(params.hash);
            if (new_program) {
                return CreateProgramSlow(stage, l_stage, params, binding, out_slot, it_pgm.value(),
                                         id);
            }
            program = it_pgm.value().get();
            id.program = program;
            id.program_hash = params.hash;
        }
    }
    auto& info = program->info;
    info.pgm_base = params.Base(); // Needs to be actualized for inline cbuffer address fixup
    info.user_data = params.user_data;
    info.RefreshFlatBuf();

    if (active_async_plan_ && active_async_plan_->has_new_program_stage) {
        InitDeferredKnownStage(stage, l_stage, params, runtime_info, program, out_slot, false,
                               true);
        return HashCombine(params.hash, ~0ULL);
    }

    // Spec-fingerprint tier: catches the per-draw UBO-pointer churn a raw user_data key cannot
    // (the raw bytes change every draw, the spec result does not). A hit skips the
    // StageSpecialization rebuild below entirely. HS/DS are excluded - their spec folds tess
    // constant-buffer contents this key cannot cover. spec_fp is reused at the populate site
    // after resolution; it stays 0 when the tier did not run.
    u64 spec_fp = 0;
    const bool spec_fp_eligible = spec_fp_cache && non_tess;
    size_t key_len = 0;
    if (spec_fp_eligible && !program->modules.empty()) {
        // Raw-byte hash of the persistent member: its padding is stable across calls, so a
        // padding mismatch can only over-discriminate into a miss.
        u64 ri_fp_hash;
        if (ri_slot.hash_valid) {
            ri_fp_hash = ri_slot.ri_fp_hash;
        } else {
            ri_fp_hash = RuntimeInfoProxyHash(runtime_info);
            ++specfp_ri_rehash;
            ri_slot.ri_fp_hash = ri_fp_hash;
            // The memo entry the member was restored from keeps the hash with
            // its bytes, so a later restore brings both back.
            auto* memo = ri_input_memo ? ri_memo_last[static_cast<u32>(l_stage)] : nullptr;
            if (memo) {
                memo->ri_fp_hash = ri_fp_hash;
                memo->hash_valid = true;
            }
            ri_slot.hash_valid = ri_slot.valid || memo != nullptr;
        }
        auto& slot = gather_slots[static_cast<u32>(l_stage)];
        const auto slot_hit = [&]() -> u64 {
            ++specfp_slot_hits;
            if (spec_fp_validate) {
                ValidateSpecHit(*program, slot.perm_idx, info, runtime_info, binding);
            }
            info.AddBindings(binding);
            return Publish(out_slot, l_stage, &program->info, slot.module, program, slot.perm_idx,
                           slot.perm_hash);
        };
        if (spec_key_fused) {
            // Whenever slot.program is set, slot.buf holds that program's key;
            // the gather writes the slot before the header fields describe it,
            // and nothing inside this window resolves the same stage again.
            const bool pre_same = slot.program == program && slot.pipe_gen == lookup_pipe_gen_;
            u64 diff = 0;
            // The flat window RefreshFlatBuf just produced, read only when the memo is on so the
            // off arm keeps today's instruction stream. Walker-less programs alias the 16
            // user-data registers; a walker's first destination dword is NUM_USER_DATA_REGS, so
            // the window always starts with those same registers either way.
            bool walker = false;
            u32 flat_dw = Shader::NUM_USER_DATA_REGS;
            if (gather_input_memo) {
                walker = info.srt_info.walker_func != nullptr;
                if (walker) {
                    flat_dw = info.srt_info.flattened_bufsize_dw;
                }
            }
            if (gather_input_memo && pre_same && slot.in_program == program) {
                // Byte identity over every input the key's descriptor sections read is strictly
                // stronger than the fold's masked compare, so the recorded permutation is the one
                // the gather would have resolved to. Conjuncts are ordered cheapest-first: the
                // scalar mismatch is the common one.
                ++gim_probes;
                gim_wprobes += walker;
                gim_dw += flat_dw;
                if (slot.in_len == flat_dw && slot.in_pgm_base == info.pgm_base &&
                    slot.in_ri_hash == ri_fp_hash && slot.in_bind[0] == binding.unified &&
                    slot.in_bind[1] == binding.buffer &&
                    std::memcmp(slot.in_flat.data(), info.flat_ud, size_t{flat_dw} * sizeof(u32)) ==
                        0) {
                    ++gim_hits;
                    gim_whits += walker;
                    ++specfp_slot_hits;
                    specfp_slot_pf += slot_prefetch;
                    info.AddBindings(binding);
                    return Publish(out_slot, l_stage, &program->info, slot.module, program,
                                   slot.perm_idx, slot.perm_hash);
                }
            }
            if (spec_fp_validate) {
                // The tripwire keeps the bytes the gather replaces, so the
                // accumulator is checked against them and not against the
                // sharps, which guest threads rewrite concurrently.
                std::memcpy(key_scratch.data(), slot.buf.data(), slot.buf.size());
            }
            key_len = GatherSpecKeyImpl<true>(info, *program, ri_fp_hash, binding, slot.buf.data(),
                                              true, &diff);
            ++specfp_fused;
            if (key_len == 0) {
                // A partial key sits in the slot and no field describes it.
                slot.program = nullptr;
                slot.in_program = nullptr;
            } else {
                if (gather_input_memo) {
                    // Record what this call's key was gathered from, next to the key itself: every
                    // later exit leaves slot.program either null or describing this permutation,
                    // so pre_same certifies the record the same way it certifies the key. A
                    // vertex stage with a fetch shader never arms - its attribute section walks
                    // the guest fetch table through a pointer in user data, which no flat-byte
                    // compare covers - and neither does a program whose sharps could reach past
                    // the recorded window.
                    const bool attr_key =
                        info.hw_stage == Shader::HwStage::Vertex && info.has_fetch_shader;
                    const bool arm = !attr_key && GatherMemoWindowOk(*program, info, flat_dw);
                    gim_big += !attr_key && flat_dw > kGatherMemoDw;
                    if (arm) {
                        std::memcpy(slot.in_flat.data(), info.flat_ud,
                                    size_t{flat_dw} * sizeof(u32));
                        slot.in_len = flat_dw;
                        slot.in_pgm_base = info.pgm_base;
                        slot.in_ri_hash = ri_fp_hash;
                        slot.in_bind = {binding.unified, binding.buffer};
                        ++gim_recs;
                    }
                    slot.in_program = arm ? program : nullptr;
                }
                if (spec_fp_validate) {
                    NoteFusedDiff(key_scratch.data(), slot.buf.data(), key_len, diff);
                }
                specfp_inplace_bytes += key_len;
                specfp_slot_pf += slot_prefetch;
                if (pre_same && slot.len == key_len && diff == 0) {
                    return slot_hit();
                }
                slot.program = nullptr;
                spec_fp = XXH3_64bits(slot.buf.data(), key_len);
                spec_fp = spec_fp ? spec_fp : 1;
            }
        } else if (spec_fp_canonical != 0) {
            key_len = GatherSpecKey(info, *program, ri_fp_hash, binding, key_scratch.data(),
                                    spec_key_align);
            if (key_len != 0 && spec_fp_canonical == 2) {
                const bool same = slot.program == program && slot.len == key_len &&
                                  slot.pipe_gen == lookup_pipe_gen_;
                bool hit;
                if (spec_fp_slot_inplace) {
                    // The fold rewrites the slot on every resolve, so the key
                    // the fill below records is the key the slot holds; a miss
                    // leaves a key no slot field describes until then.
                    const u64 diff = FoldKeyIntoSlot(slot.buf.data(), key_scratch.data(), key_len);
                    hit = same && diff == 0;
                    if (!hit) {
                        slot.program = nullptr;
                    }
                    specfp_inplace_bytes += key_len;
                    specfp_slot_pf += slot_prefetch;
                } else {
                    hit = same && std::memcmp(slot.buf.data(), key_scratch.data(), key_len) == 0;
                }
                if (hit) {
                    return slot_hit();
                }
            }
            if (key_len != 0) {
                spec_fp = XXH3_64bits(key_scratch.data(), key_len);
                spec_fp = spec_fp ? spec_fp : 1;
            }
        } else {
            spec_fp = ComputeSpecProxyFp(info, program->modules[0].spec.fetch_shader_data,
                                         ri_fp_hash, binding);
        }
        // A resolved hit: the MRU carries the module so the strided Module
        // load is skipped on repeats, and value 2 records the key.
        const auto resolved = [&](size_t hit_idx, vk::ShaderModule module) {
            const u64 hit_hash = HashCombine(params.hash, hit_idx);
            if (spec_fp_canonical != 0) {
                program->mru.module = module;
                program->mru.pipe_gen = lookup_pipe_gen_;
                if (spec_fp_canonical == 2) {
                    slot.program = program;
                    slot.pipe_gen = lookup_pipe_gen_;
                    slot.perm_hash = hit_hash;
                    slot.module = module;
                    slot.perm_idx = static_cast<u32>(hit_idx);
                    slot.len = static_cast<u32>(key_len);
                    if (!spec_fp_slot_inplace) {
                        std::memcpy(slot.buf.data(), key_scratch.data(), key_len);
                    }
                }
                if (spec_fp_validate) {
                    ValidateSpecHit(*program, static_cast<u32>(hit_idx), info, runtime_info,
                                    binding);
                }
            }
            info.AddBindings(binding);
            program->last_hit_perm = static_cast<u32>(hit_idx);
            return Publish(out_slot, l_stage, &program->info, module, program,
                           static_cast<u32>(hit_idx), hit_hash);
        };
        // MRU front: consecutive draws overwhelmingly repeat the fingerprint,
        // and this compare reads a line the probe already has hot.
        if (spec_fp != 0) [[likely]] {
            if (program->mru.fp == spec_fp && program->mru.perm_idx < program->modules.size())
                [[likely]] {
                const size_t hit_idx = program->mru.perm_idx;
                ++specfp_mru_hits;
                const vk::ShaderModule module =
                    spec_fp_canonical != 0 && program->mru.pipe_gen == lookup_pipe_gen_
                        ? program->mru.module
                        : program->modules[hit_idx].module;
                return resolved(hit_idx, module);
            }
            if (spec_fp_front) {
                auto& fr = program->front;
                if (fr.pipe_gen == lookup_pipe_gen_) {
                    u32 mask = 0;
                    for (u32 i = 0; i < Program::kSpecFpFront; ++i) {
                        mask |= static_cast<u32>(fr.fp[i] == spec_fp) << i;
                    }
                    if (mask != 0) {
                        const u32 i = std::countr_zero(mask);
                        const size_t hit_idx = fr.perm_idx[i];
                        if (hit_idx < program->modules.size()) {
                            ++specfp_front_hits;
                            program->mru.fp = spec_fp;
                            program->mru.perm_idx = static_cast<u32>(hit_idx);
                            return resolved(hit_idx, fr.module[i]);
                        }
                    }
                }
            } else if (spec_fp_canonical != 0 && program->mru2.fp == spec_fp &&
                       program->mru2.perm_idx < program->modules.size()) {
                program->SwapMru();
                const size_t hit_idx = program->mru.perm_idx;
                ++specfp_mru2_hits;
                const vk::ShaderModule module = program->mru.pipe_gen == lookup_pipe_gen_
                                                    ? program->mru.module
                                                    : program->modules[hit_idx].module;
                return resolved(hit_idx, module);
            }
            // No lazy allocation here: a table allocated at this probe would be
            // value-initialised, so the probe that triggered it always misses. The populate
            // site in ResolvePermutationSlow allocates for itself.
            if (program->spec_fp_lru) {
                const u32 fp_slot = static_cast<u32>(spec_fp) & (Program::kSpecFpCacheSize - 1);
                const auto& fe = (*program->spec_fp_lru)[fp_slot];
                if (fe.fp == spec_fp && fe.perm_idx < program->modules.size()) [[likely]] {
                    const size_t hit_idx = fe.perm_idx;
                    ++specfp_table_hits;
                    if (spec_fp_front) {
                        program->FrontInsert(spec_fp, fe.perm_idx, program->modules[hit_idx].module,
                                             lookup_pipe_gen_);
                    } else if (spec_fp_canonical != 0) {
                        program->DemoteMru();
                    }
                    program->mru.fp = spec_fp;
                    program->mru.perm_idx = fe.perm_idx;
                    return resolved(hit_idx, program->modules[hit_idx].module);
                }
            }
        }
    }
    return ResolvePermutationSlow(stage, l_stage, params, binding, out_slot, program, spec_fp,
                                  key_len);
}

u64 PipelineCache::ResolvePermutationSlow(HwStage stage, SwStage l_stage,
                                          const Shader::ShaderParams& params,
                                          Shader::Backend::Bindings& binding, u32 out_slot,
                                          Program* program, u64 spec_fp, size_t key_len) {
    auto& info = program->info;
    const auto& runtime_info = runtime_infos[static_cast<u32>(l_stage)];
    auto& spec = spec_scratch;
    spec.Rebuild(info, runtime_info, profile, binding);
#ifdef _DEBUG
    {
        // A fresh construction must match the rebuilt scratch member for member.
        const Shader::StageSpecialization ref_spec(info, runtime_info, profile, binding);
        DEBUG_ASSERT(ref_spec.info == spec.info && ref_spec.runtime_info == spec.runtime_info &&
                     ref_spec.bitset == spec.bitset &&
                     ref_spec.fetch_shader_data == spec.fetch_shader_data &&
                     ref_spec.vs_attribs == spec.vs_attribs && ref_spec.buffers == spec.buffers &&
                     ref_spec.images == spec.images && ref_spec.fmasks == spec.fmasks &&
                     ref_spec.samplers == spec.samplers && ref_spec.start == spec.start);
    }
#endif

    size_t perm_idx = program->modules.size();
    u64 perm_hash = HashCombine(params.hash, perm_idx);

    vk::ShaderModule module{};
    size_t hit_idx = std::numeric_limits<size_t>::max();

    if (spec_fp_cache) {
        // Fast path: a (sig, sig2) pair stands in for the deep spec comparison the legacy
        // branch runs.
        spec.ComputeSig();
        if (const auto it_sig = program->perm_index_by_sig.find(spec.sig);
            it_sig != program->perm_index_by_sig.end() &&
            it_sig->second < program->modules.size()) {
            const auto& ms = program->modules[it_sig->second].spec;
            if (ms.sig == spec.sig && ms.sig2 == spec.sig2) [[likely]] {
                hit_idx = it_sig->second;
            }
        }
        if (hit_idx == std::numeric_limits<size_t>::max()) {
            // perm_index_by_sig keeps only the first index per sig (AddPermut), so a sig
            // collision still needs the scan.
            for (size_t i = 0; i < program->modules.size(); ++i) {
                const auto& ms = program->modules[i].spec;
                if (ms.sig == spec.sig && ms.sig2 == spec.sig2) {
                    hit_idx = i;
                    break;
                }
            }
            if (hit_idx == std::numeric_limits<size_t>::max()) {
                // The signatures hash more bytes than the structural compare tests, so a
                // permutation can go unrecognised by (sig, sig2) while being the same
                // specialization; compiling it again stores a duplicate the warm-up later
                // refuses to preload. Settle a miss structurally before compiling.
                const auto it = std::ranges::find(program->modules, spec, &Program::Module::spec);
                if (it != program->modules.end()) {
                    hit_idx = static_cast<size_t>(std::distance(program->modules.begin(), it));
                }
            }
            if (hit_idx != std::numeric_limits<size_t>::max()) {
                // Keep the map warm for future lookups.
                program->perm_index_by_sig.try_emplace(spec.sig, hit_idx);
            }
        }
    } else {
        if (spec_mru_perm_probe) {
            // Probes the previously matched permutation with the same predicate and
            // orientation the linear search below uses.
            const u32 mru = program->last_hit_perm;
            if (mru < program->modules.size() && program->modules[mru].spec == spec) {
                hit_idx = mru;
            }
        }
        if (hit_idx == std::numeric_limits<size_t>::max()) {
            const auto it = std::ranges::find(program->modules, spec, &Program::Module::spec);
            if (it != program->modules.end()) {
                hit_idx = static_cast<size_t>(std::distance(program->modules.begin(), it));
            }
        }
    }
    if (hit_idx == std::numeric_limits<size_t>::max()) {
        if (async_probe_only_) {
            async_probe_missed_ = true;
            return 0;
        }
        if (active_async_plan_) {
            info.AddBindings(binding);
            InitDeferredKnownStage(stage, l_stage, params, runtime_info, program, out_slot, true,
                                   false);
            return HashCombine(params.hash, ~0ULL);
        }
        auto new_info = Shader::Info(stage, l_stage, params);
        auto ri_compile = runtime_info;
        module = CompileModule(new_info, ri_compile, params.code, perm_idx, binding);
        MergeCommutingBufferTags(info, new_info);

        RegisterShaderMeta(info, spec.fetch_shader_data, spec, perm_hash, perm_idx);
        program->AddPermut(module, std::move(spec));
    } else {
        info.AddBindings(binding);
        module = program->modules[hit_idx].module;
        perm_idx = hit_idx;
        perm_hash = HashCombine(params.hash, perm_idx);
    }
    // Record spec fingerprint -> perm_idx: the next draw with structurally identical
    // sharps skips the rebuild. spec_fp != 0 only in the eligible tier.
    if (spec_fp != 0) {
        const u32 fp_slot = static_cast<u32>(spec_fp) & (Program::kSpecFpCacheSize - 1);
        if (!program->spec_fp_lru) {
            program->spec_fp_lru = std::make_unique<
                std::array<Program::SpecFpCacheEntry, Program::kSpecFpCacheSize>>();
        }
        (*program->spec_fp_lru)[fp_slot] = Program::SpecFpCacheEntry{
            .fp = spec_fp,
            .perm_idx = static_cast<u32>(perm_idx),
        };
        if (spec_fp_front) {
            program->FrontInsert(spec_fp, static_cast<u32>(perm_idx), module, lookup_pipe_gen_);
        } else if (spec_fp_canonical != 0) {
            program->DemoteMru();
        }
        program->mru.fp = spec_fp;
        program->mru.perm_idx = static_cast<u32>(perm_idx);
        if (spec_fp_canonical != 0) {
            ++specfp_rebuilds;
            program->mru.module = module;
            program->mru.pipe_gen = lookup_pipe_gen_;
            if (spec_fp_canonical == 2) {
                auto& slot = gather_slots[static_cast<u32>(l_stage)];
                slot.program = program;
                slot.pipe_gen = lookup_pipe_gen_;
                slot.perm_hash = perm_hash;
                slot.module = module;
                slot.perm_idx = static_cast<u32>(perm_idx);
                slot.len = static_cast<u32>(key_len);
                if (!spec_fp_slot_inplace) {
                    std::memcpy(slot.buf.data(), key_scratch.data(), key_len);
                }
            }
        }
    }
    program->last_hit_perm = static_cast<u32>(perm_idx);
    return Publish(out_slot, l_stage, &program->info, module, program, static_cast<u32>(perm_idx),
                   perm_hash);
}

std::optional<vk::ShaderModule> PipelineCache::ReplaceShader(vk::ShaderModule module,
                                                             std::span<const u32> spv_code) {
    if (pre_replace_hook_) {
        pre_replace_hook_(pre_replace_user_);
    } else {
        scheduler.Finish();
    }
    ++async_generation_;
    if (async_compiler) {
        async_compiler->WaitIdle();
        in_flight_jobs_.clear();
        PublishCompletedJobs();
    }
    std::optional<vk::ShaderModule> new_module{};
    for (const auto& [_, program] : program_cache) {
        for (auto& m : program->modules) {
            if (m.module == module) {
                const auto& d = instance.GetDevice();
                d.destroyShaderModule(m.module);
                m.module = CompileSPV(spv_code, d);
                new_module = m.module;
                const bool has_siblings = program->modules.size() > 1;
                ScanCommutingBufferAtomics(program->info, spv_code, m.spec.start.unified,
                                           has_siblings);
                // Index-keyed memos (spec_fp_lru, perm_index_by_sig) survive the in-place
                // swap; the pipe_gen bump below covers the pipeline memo.
            }
        }
    }
    if (module_related_pipelines.contains(module)) {
        auto& pipeline_keys = module_related_pipelines[module];
        for (auto& key : pipeline_keys) {
            if (std::holds_alternative<GraphicsPipelineKey>(key)) {
                auto& graphics_key = std::get<GraphicsPipelineKey>(key);
                graphics_pipelines.erase(graphics_key);
            } else if (std::holds_alternative<ComputePipelineKey>(key)) {
                auto& compute_key = std::get<ComputePipelineKey>(key);
                compute_pipelines.erase(compute_key);
            }
        }
    }
    Skipcache::Framework::Instance().BumpPipeGen();
    return new_module;
}

std::string PipelineCache::GetShaderName(Shader::HwStage stage, u64 hash,
                                         std::optional<size_t> perm) {
    if (perm) {
        return fmt::format("{}_{:#018x}_{}", stage, hash, *perm);
    }
    return fmt::format("{}_{:#018x}", stage, hash);
}

void PipelineCache::DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage,
                               size_t perm_idx, std::string_view ext) {
    if (!EmulatorSettings.IsDumpShaders()) {
        return;
    }

    using namespace Common::FS;
    const auto dump_dir = GetUserPath(PathType::ShaderDir) / "dumps";
    if (!std::filesystem::exists(dump_dir)) {
        std::filesystem::create_directories(dump_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto file = IOFile{dump_dir / filename, FileAccessMode::Create};
    file.WriteSpan(code);
}

std::optional<std::vector<u32>> PipelineCache::GetShaderPatch(u64 hash, Shader::HwStage stage,
                                                              size_t perm_idx,
                                                              std::string_view ext) {

    using namespace Common::FS;
    const auto patch_dir = GetUserPath(PathType::ShaderDir) / "patch";
    if (!std::filesystem::exists(patch_dir)) {
        std::filesystem::create_directories(patch_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto filepath = patch_dir / filename;
    if (!std::filesystem::exists(filepath)) {
        return {};
    }
    const auto file = IOFile{patch_dir / filename, FileAccessMode::Read};
    std::vector<u32> code(file.GetSize() / sizeof(u32));
    file.Read(code);
    return code;
}

void PipelineCache::RecordShaderCompileProf(u64 tr_ns, u64 spv_ns, u64 mod_ns, u64 total_ns,
                                            Shader::SwStage stage) {
    auto& cur = shader_prof.cur;
    ++cur.compiled_stages;
    cur.compiled_mask |= (1u << static_cast<u32>(stage));
    cur.tr_ns += tr_ns;
    cur.spv_ns += spv_ns;
    cur.mod_ns += mod_ns;
    cur.total_ns += total_ns;

    ++shader_prof.compiled_modules;
    shader_prof.tr_total_ns += tr_ns;
    shader_prof.tr_max_ns = std::max(shader_prof.tr_max_ns, tr_ns);
    shader_prof.spv_total_ns += spv_ns;
    shader_prof.spv_max_ns = std::max(shader_prof.spv_max_ns, spv_ns);
    shader_prof.mod_total_ns += mod_ns;
    shader_prof.mod_max_ns = std::max(shader_prof.mod_max_ns, mod_ns);
    shader_prof.compile_total_ns += total_ns;
    shader_prof.compile_max_ns = std::max(shader_prof.compile_max_ns, total_ns);
    shader_prof.dirty = true;
}

void PipelineCache::FinishPipelineProf(bool is_compute, u64 hash, u64 hook_ns, u64 pipe_ns,
                                       u64 vk_ns, u64 reg_ns, u32 active_stage_mask,
                                       bool built_pipeline) {
    const auto cur = shader_prof.cur;
    shader_prof.cur = {};
    if (!shader_prof.enabled) {
        return;
    }

    const u64 total_ns = cur.total_ns + hook_ns + pipe_ns + reg_ns;
    const u64 aux_ns = pipe_ns > vk_ns ? (pipe_ns - vk_ns) : 0;
    u64 seq_idx = 0;

    if (built_pipeline) {
        shader_prof.hook_total_ns += hook_ns;
        shader_prof.reg_total_ns += reg_ns;
        shader_prof.dirty = true;
        if (is_compute) {
            seq_idx = ++shader_prof.cs_pipes;
            shader_prof.cs_total_ns += pipe_ns;
            shader_prof.cs_vk_total_ns += vk_ns;
            shader_prof.cs_max_ns = std::max(shader_prof.cs_max_ns, total_ns);
            shader_prof.cs_vk_max_ns = std::max(shader_prof.cs_vk_max_ns, vk_ns);
        } else {
            seq_idx = ++shader_prof.gfx_pipes;
            shader_prof.gfx_total_ns += pipe_ns;
            shader_prof.gfx_vk_total_ns += vk_ns;
            shader_prof.gfx_max_ns = std::max(shader_prof.gfx_max_ns, total_ns);
            shader_prof.gfx_vk_max_ns = std::max(shader_prof.gfx_vk_max_ns, vk_ns);
        }
    }

    if (total_ns >= shader_prof.threshold_ns) {
        char stg_buf[32];
        char comp_buf[32];
        FormatStageMask(active_stage_mask, stg_buf, sizeof(stg_buf));
        FormatStageMask(cur.compiled_mask, comp_buf, sizeof(comp_buf));
        std::fprintf(stderr,
                     "[ShaderProf] %s #%llu 0x%016llx [%s] total=%.2fms | "
                     "new_stg=%u[%s](tot=%.2f tr=%.2f spv=%.2f mod=%.2f) | "
                     "pipe=%.2f(vk=%.2f aux=%.2f) | hook=%.2f reg=%.2f\n",
                     is_compute ? "CS " : "GFX", static_cast<unsigned long long>(seq_idx),
                     static_cast<unsigned long long>(hash), stg_buf, NsToMs(total_ns),
                     cur.compiled_stages, comp_buf, NsToMs(cur.total_ns), NsToMs(cur.tr_ns),
                     NsToMs(cur.spv_ns), NsToMs(cur.mod_ns), NsToMs(pipe_ns), NsToMs(vk_ns),
                     NsToMs(aux_ns), NsToMs(hook_ns), NsToMs(reg_ns));
        std::fflush(stderr);
    }
}

void PipelineCache::DumpShaderProfSummary(bool final_dump) {
    if (async_compiler) {
        if (const u64 completed_io = async_compiler->ConsumeCompletedSaveIoNs(); completed_io > 0) {
            shader_prof.save_io_total_ns += completed_io;
        }
    }
    const auto& p = shader_prof;
    if (!p.enabled) {
        return;
    }
    if (p.new_programs == 0 && p.compiled_modules == 0 && p.gfx_pipes == 0 && p.cs_pipes == 0 &&
        p.saves == 0 && p.async_enqueued == 0 && p.async_jobs_done == 0) {
        return;
    }
    const u64 gfx_aux_ns =
        p.gfx_total_ns > p.gfx_vk_total_ns ? (p.gfx_total_ns - p.gfx_vk_total_ns) : 0;
    const u64 cs_aux_ns = p.cs_total_ns > p.cs_vk_total_ns ? (p.cs_total_ns - p.cs_vk_total_ns) : 0;
    const u64 save_tot_ns = p.save_vk_get_total_ns + p.save_io_total_ns;
    const u64 fg_tot_ns =
        p.compile_total_ns + p.gfx_total_ns + p.cs_total_ns + p.hook_total_ns + p.reg_total_ns +
        p.async_fe_total_ns + p.async_pub_total_ns + p.save_vk_get_total_ns +
        (async_pipeline_save_ ? 0 : p.save_io_total_ns);

    const u32 async_on = async_shaders_ ? 1u : 0u;
    const u32 async_w = async_compiler ? async_compiler->WorkerCount() : 0u;
    const u64 async_sync_no =
        p.async_sync_no_off + p.async_sync_no_val + p.async_sync_no_hs + p.async_sync_no_cb;

    std::fprintf(stderr,
                 "[ShaderProf] %s fg=%.1fms | prog=%llu mod=%llu(sync=%.1fms tr=%.1f spv=%.1f "
                 "mod=%.1f max=%.1f) | gfx=%llu(tot=%.1fms vk=%.1f aux=%.1f max=%.1f max_vk=%.1f) "
                 "| cs=%llu(tot=%.1fms vk=%.1f aux=%.1f max=%.1f) | saves=%llu(tot=%.1fms "
                 "vkGet=%.1f bg_io=%.1f max=%.1f last=%.2fMB) | async(on=%u/w=%u enq=%llu "
                 "done=%llu skip=%llu fb=%llu[%llu/%llu/%llu] no=%llu[off=%llu val=%llu hs=%llu "
                 "cb=%llu] fe=%.1fms/max=%.1fms pub=%.1fms be=%.1fms wk_vk=%.1fms/max=%.1fms)\n",
                 final_dump ? "FINAL" : "SUMMARY", NsToMs(fg_tot_ns),
                 static_cast<unsigned long long>(p.new_programs),
                 static_cast<unsigned long long>(p.compiled_modules), NsToMs(p.compile_total_ns),
                 NsToMs(p.tr_total_ns), NsToMs(p.spv_total_ns), NsToMs(p.mod_total_ns),
                 NsToMs(p.compile_max_ns), static_cast<unsigned long long>(p.gfx_pipes),
                 NsToMs(p.gfx_total_ns), NsToMs(p.gfx_vk_total_ns), NsToMs(gfx_aux_ns),
                 NsToMs(p.gfx_max_ns), NsToMs(p.gfx_vk_max_ns),
                 static_cast<unsigned long long>(p.cs_pipes), NsToMs(p.cs_total_ns),
                 NsToMs(p.cs_vk_total_ns), NsToMs(cs_aux_ns), NsToMs(p.cs_max_ns),
                 static_cast<unsigned long long>(p.saves), NsToMs(save_tot_ns),
                 NsToMs(p.save_vk_get_total_ns), NsToMs(p.save_io_total_ns), NsToMs(p.save_max_ns),
                 static_cast<double>(p.last_save_bytes) / (1024.0 * 1024.0), async_on, async_w,
                 static_cast<unsigned long long>(p.async_enqueued),
                 static_cast<unsigned long long>(p.async_jobs_done),
                 static_cast<unsigned long long>(p.async_dedup_skips),
                 static_cast<unsigned long long>(p.async_sync_fallbacks),
                 static_cast<unsigned long long>(p.async_fb_nocb),
                 static_cast<unsigned long long>(p.async_fb_imgw),
                 static_cast<unsigned long long>(p.async_fb_bufw),
                 static_cast<unsigned long long>(async_sync_no),
                 static_cast<unsigned long long>(p.async_sync_no_off),
                 static_cast<unsigned long long>(p.async_sync_no_val),
                 static_cast<unsigned long long>(p.async_sync_no_hs),
                 static_cast<unsigned long long>(p.async_sync_no_cb),
                 NsToMs(p.async_fe_total_ns), NsToMs(p.async_fe_max_ns),
                 NsToMs(p.async_pub_total_ns), NsToMs(p.async_be_total_ns),
                 NsToMs(p.async_vk_total_ns), NsToMs(p.async_vk_max_ns));
    std::fflush(stderr);
}

void PipelineCache::TickShaderProf() {
    if (!shader_prof.enabled || !shader_prof.dirty) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - shader_prof.last_summary_tp < std::chrono::seconds(5)) {
        return;
    }
    shader_prof.last_summary_tp = now;
    shader_prof.dirty = false;
    DumpShaderProfSummary(false);
}
} // namespace Vulkan
