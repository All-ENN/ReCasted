// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/vk_fsr3_diag.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include <fmt/format.h>

#include "core/emulator_settings.h"

namespace Vulkan::Fsr3Diag {

namespace {

int ParseDiagMode() noexcept {
    const char* env = std::getenv("RC_FSR3_DIAG");
    if (!env || env[0] == '\0' || env[0] == '0') {
        return 0;
    }
    if (std::strcmp(env, "2") == 0 || std::strcmp(env, "full") == 0 ||
        std::strcmp(env, "all") == 0) {
        return 2;
    }
    return 1;
}

const char* HashName(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    case kHashDepthLinearize:
        return "PS_DepthLinearize";
    case kHashGenLinFloatDepth:
        return "PS_GenerateLinearFloatDepth";
    case kHashVelocityGen:
        return "PS_VelocityGen";
    case kHashVelocityGenComposite:
        return "PS_VelocityGenDepthComposite";
    case kHashTaaApply:
        return "CS_TemporalAaApply";
    case kHashTaaApplyUpsample:
        return "CS_TemporalAaApplyUpsample";
    case kHashTaaSharpen:
        return "CS_TemporalAaSharpen";
    default:
        return "UnknownTracked";
    }
}

bool ContainsAsciiInsensitive(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            const unsigned char a = static_cast<unsigned char>(haystack[i + j]);
            const unsigned char b = static_cast<unsigned char>(needle[j]);
            if (std::tolower(a) != std::tolower(b)) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

std::string FormatImageLine(std::string_view tag, const ImageSlotReport& img, bool is_tsharp,
                            const char* role_override = nullptr) {
    if (!img.valid) {
        if (is_tsharp) {
            return fmt::format("  {} [slot {}]: <null/unbound> (T#={}x{} df={} nf={})", tag,
                               img.slot_index, img.tsharp_w, img.tsharp_h, img.tsharp_df,
                               img.tsharp_nf);
        }
        return fmt::format("  {} [slot {}]: <null/unbound>", tag, img.slot_index);
    }
    const char* access =
        role_override
            ? role_override
            : (img.is_storage ? (img.is_written ? "UAV(RW)" : "UAV(RO)") : "SRV");
    if (is_tsharp) {
        return fmt::format(
            "  {} [slot {}]: {} vkImg={:#x} guest={:#x} {}x{}@{} fmt={} layout={} is_depth={} "
            "(T#={}x{} df={} nf={})",
            tag, img.slot_index, access, img.vk_image, img.guest_address, img.width, img.height,
            img.samples, vk::to_string(img.vk_format), vk::to_string(img.layout), img.is_depth,
            img.tsharp_w, img.tsharp_h, img.tsharp_df, img.tsharp_nf);
    }
    return fmt::format(
        "  {} [slot {}]: {} vkImg={:#x} guest={:#x} {}x{}@{} fmt={} layout={} is_depth={}",
        tag, img.slot_index, access, img.vk_image, img.guest_address, img.width, img.height,
        img.samples, vk::to_string(img.vk_format), vk::to_string(img.layout), img.is_depth);
}

struct DiagState {
    std::mutex mutex;
    std::vector<std::string> marker_stack;
    std::string last_set_marker;
    std::atomic<bool> inspect_marker_watch{false};

    bool taa_seen_ever{false};
    bool want_next_full_frame{false};
    bool capture_open{false};
    bool capture_saw_composite{false};
    bool capture_saw_taa{false};
    bool capture_saw_sharpen{false};

    u64 boundary_seq{0};
    u64 capture_open_boundary{0};
    u64 taa_frames_logged{0};
    u64 no_taa_frames_logged{0};
    u64 marker_frames_logged{0};
    u64 current_frame{0};
    bool frame_should_log_markers{false};

    // Cached last hardware depth target from PS_DepthLinearize / PS_VelocityGen.
    ImageSlotReport last_hw_depth{};
    float last_c0{0.0f};
    float last_c1{0.0f};
    bool has_depth_consts{false};

    // Change detection for TAA resolution switches.
    u32 prev_src_w{0};
    u32 prev_src_h{0};
    u32 prev_dst_w{0};
    u32 prev_dst_h{0};
    u64 prev_taa_hash{0};
};

DiagState& State() {
    static DiagState s;
    return s;
}

std::string CurrentMarkerPathLocked(const DiagState& st) {
    std::string out;
    for (size_t i = 0; i < st.marker_stack.size(); ++i) {
        if (i > 0) {
            out += " > ";
        }
        out += st.marker_stack[i];
    }
    if (!st.last_set_marker.empty()) {
        if (!out.empty()) {
            out += " :: ";
        }
        out += st.last_set_marker;
    }
    return out.empty() ? std::string{"<none>"} : out;
}

bool MatchesWatchedMarker(std::string_view s) noexcept {
    return ContainsAsciiInsensitive(s, "Temporal AA") ||
           ContainsAsciiInsensitive(s, "Velocity Gen") ||
           ContainsAsciiInsensitive(s, "Linear Depth");
}

void UpdateMarkerWatchLocked(DiagState& st) {
    bool hit = MatchesWatchedMarker(st.last_set_marker);
    if (!hit) {
        for (const auto& entry : st.marker_stack) {
            if (MatchesWatchedMarker(entry)) {
                hit = true;
                break;
            }
        }
    }
    st.inspect_marker_watch.store(hit, std::memory_order_relaxed);
}

} // namespace

int Mode() noexcept {
    static const int mode = ParseDiagMode();
    return mode;
}

bool IsTrackedHash(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    case kHashDepthLinearize:
    case kHashGenLinFloatDepth:
    case kHashVelocityGen:
    case kHashVelocityGenComposite:
    case kHashTaaApply:
    case kHashTaaApplyUpsample:
    case kHashTaaSharpen:
        return true;
    default:
        return false;
    }
}

bool ShouldInspectStage(u64 pgm_hash) noexcept {
    if (Mode() <= 0) {
        return false;
    }
    return IsTrackedHash(pgm_hash) ||
           State().inspect_marker_watch.load(std::memory_order_relaxed);
}

void OnGuestMarker(MarkerKind kind, std::string_view label) {
    const int mode = Mode();
    if (mode <= 0) {
        return;
    }
    label = label.substr(0, label.find('\0'));
    auto& st = State();
    std::scoped_lock lock{st.mutex};
    switch (kind) {
    case MarkerKind::Push:
        if (st.marker_stack.size() < 32) {
            st.marker_stack.emplace_back(label);
        }
        UpdateMarkerWatchLocked(st);
        if (st.frame_should_log_markers) {
            const std::string line = fmt::format(
                "[FSR3-DIAG][f={}] PUSH {}{}\n", st.current_frame,
                std::string((st.marker_stack.size() > 0 ? st.marker_stack.size() - 1 : 0) * 2,
                            ' '),
                label);
            std::fwrite(line.data(), 1, line.size(), stderr);
        }
        break;
    case MarkerKind::Pop:
        if (!st.marker_stack.empty()) {
            st.marker_stack.pop_back();
        }
        st.last_set_marker.clear();
        UpdateMarkerWatchLocked(st);
        break;
    case MarkerKind::Set:
        st.last_set_marker.assign(label);
        UpdateMarkerWatchLocked(st);
        if (st.frame_should_log_markers ||
            (st.capture_open && MatchesWatchedMarker(label))) {
            const std::string line =
                fmt::format("[FSR3-DIAG][f={}] SET  {}[{}]\n", st.current_frame,
                            std::string(st.marker_stack.size() * 2, ' '), st.last_set_marker);
            std::fwrite(line.data(), 1, line.size(), stderr);
        }
        break;
    }
}

void OnFrameBoundary(u64 frame_num) {
    const int mode = Mode();
    if (mode <= 0) {
        return;
    }
    auto& st = State();
    std::scoped_lock lock{st.mutex};

    ++st.boundary_seq;
    st.current_frame = frame_num;
    st.marker_stack.clear();
    st.last_set_marker.clear();
    st.inspect_marker_watch.store(false, std::memory_order_relaxed);

    if (st.frame_should_log_markers) {
        ++st.marker_frames_logged;
    }

    // Close an open capture window only once Sharpen has run (end of TAA pipeline) or after
    // 2 boundaries as a safety timeout, preventing mid-frame IncFlipFrameNum races from cutting
    // off Post Alpha / Velocity Gen / Temporal AA passes.
    if (st.capture_open && mode == 1) {
        const bool timeout = (st.boundary_seq - st.capture_open_boundary) >= 2;
        if (st.capture_saw_sharpen || timeout) {
            if (st.capture_saw_taa) {
                ++st.taa_frames_logged;
            } else {
                ++st.no_taa_frames_logged;
            }
            st.capture_open = false;
            st.capture_saw_composite = false;
            st.capture_saw_taa = false;
            st.capture_saw_sharpen = false;
        }
    }

    if (!st.capture_open) {
        const bool periodic = (st.boundary_seq % 300) == 0;
        const bool early_taa = st.taa_seen_ever && st.taa_frames_logged < 3 &&
                               (st.boundary_seq % 30) == 0;
        if (mode >= 2 || st.want_next_full_frame || early_taa || periodic) {
            st.want_next_full_frame = false;
            st.capture_open = true;
            st.capture_open_boundary = st.boundary_seq;
            st.capture_saw_composite = false;
            st.capture_saw_taa = false;
            st.capture_saw_sharpen = false;
        }
    }

    st.frame_should_log_markers = (mode >= 2 && st.taa_seen_ever && st.marker_frames_logged < 3);
}

void RecordStage(const StageSnapshot& snap) {
    const int mode = Mode();
    if (mode <= 0) {
        return;
    }

    auto& st = State();
    std::scoped_lock lock{st.mutex};

    // Track the latest hardware Depth Target whenever PS_DepthLinearize or PS_VelocityGen binds it.
    if (snap.pgm_hash == kHashDepthLinearize || snap.pgm_hash == kHashGenLinFloatDepth ||
        snap.pgm_hash == kHashVelocityGen) {
        for (u32 i = 0; i < snap.num_images; ++i) {
            const auto& img = snap.images[i];
            if (img.valid && !img.is_storage && img.is_depth) {
                st.last_hw_depth = img;
                break;
            }
        }
        if ((snap.pgm_hash == kHashDepthLinearize || snap.pgm_hash == kHashGenLinFloatDepth) &&
            snap.cb0_dword_count >= 110) {
            st.last_c0 = std::bit_cast<float>(snap.cb0_dwords[108]);
            st.last_c1 = std::bit_cast<float>(snap.cb0_dwords[109]);
            st.has_depth_consts = true;
        }
    }

    const bool is_taa =
        (snap.pgm_hash == kHashTaaApply || snap.pgm_hash == kHashTaaApplyUpsample);
    u32 taa_src_w = 0;
    u32 taa_src_h = 0;
    u32 taa_dst_w = 0;
    u32 taa_dst_h = 0;
    if (is_taa && snap.cb0_dword_count >= 43) {
        taa_dst_w = static_cast<u32>(std::bit_cast<float>(snap.cb0_dwords[24]));
        taa_dst_h = static_cast<u32>(std::bit_cast<float>(snap.cb0_dwords[25]));
        taa_src_w = static_cast<u32>(std::bit_cast<float>(snap.cb0_dwords[28]));
        taa_src_h = static_cast<u32>(std::bit_cast<float>(snap.cb0_dwords[29]));
    }

    const bool dims_changed = is_taa && (taa_src_w != st.prev_src_w || taa_src_h != st.prev_src_h ||
                                         taa_dst_w != st.prev_dst_w || taa_dst_h != st.prev_dst_h ||
                                         snap.pgm_hash != st.prev_taa_hash);
    if (dims_changed) {
        st.prev_src_w = taa_src_w;
        st.prev_src_h = taa_src_h;
        st.prev_dst_w = taa_dst_w;
        st.prev_dst_h = taa_dst_h;
        st.prev_taa_hash = snap.pgm_hash;
        st.taa_seen_ever = true;
        // Request a clean full-frame capture on the very next frame boundary so we also log
        // PS_DepthLinearize + PS_VelocityGen + CS_TemporalAaSharpen paired with this mode.
        st.want_next_full_frame = true;
    }

    if (is_taa || snap.pgm_hash == kHashTaaSharpen) {
        st.taa_seen_ever = true;
    }

    // Before TAA has ever run (menus/boot), capture at most 1 non-TAA frame so DepthLinearize
    // is verified early without burning the gameplay TAA capture quota.
    if (mode == 1 && !st.capture_open && !dims_changed && !st.taa_seen_ever &&
        st.no_taa_frames_logged == 0 && snap.pgm_hash == kHashDepthLinearize) {
        st.capture_open = true;
        st.capture_open_boundary = st.boundary_seq;
        st.capture_saw_composite = false;
        st.capture_saw_taa = false;
        st.capture_saw_sharpen = false;
    }

    if (!st.capture_open && !dims_changed && mode < 2) {
        return;
    }

    if (mode == 1 && snap.pgm_hash == kHashVelocityGenComposite && !dims_changed) {
        if (st.capture_saw_composite) {
            return;
        }
        st.capture_saw_composite = true;
    }

    if (st.capture_open) {
        if (is_taa) {
            st.capture_saw_taa = true;
        } else if (snap.pgm_hash == kHashTaaSharpen) {
            st.capture_saw_taa = true;
            st.capture_saw_sharpen = true;
        }
    }

    const std::string marker_path = CurrentMarkerPathLocked(st);
    const char* name =
        IsTrackedHash(snap.pgm_hash) ? HashName(snap.pgm_hash) : "MarkerMatchedStage";

    std::string out;
    out.reserve(2048);
    if (snap.is_compute) {
        out += fmt::format(
            "[FSR3-DIAG][b={} f={}] {} ({:#018x}) marker=\"{}\" dispatch=({},{},{}) "
            "local=({},{},{})\n",
            st.boundary_seq, snap.frame_num, name, snap.pgm_hash, marker_path, snap.dim_x,
            snap.dim_y, snap.dim_z, snap.threads_x, snap.threads_y, snap.threads_z);
    } else {
        out += fmt::format("[FSR3-DIAG][b={} f={}] {} ({:#018x}) marker=\"{}\" [Graphics/PS]\n",
                           st.boundary_seq, snap.frame_num, name, snap.pgm_hash, marker_path);
    }

    if (snap.rt0.valid) {
        out += FormatImageLine("RT0 ", snap.rt0, false, "RT") + "\n";
    }
    if (snap.rt1.valid) {
        out += FormatImageLine("RT1 ", snap.rt1, false, "RT") + "\n";
    }
    if (snap.db.valid) {
        out += FormatImageLine("DB  ", snap.db, false, "DB") + "\n";
    }
    for (u32 i = 0; i < snap.num_images; ++i) {
        out += FormatImageLine("IMG ", snap.images[i], true) + "\n";
    }

    if ((snap.pgm_hash == kHashTaaApply || snap.pgm_hash == kHashTaaApplyUpsample) &&
        st.last_hw_depth.valid) {
        out += FormatImageLine("CachedHWDepth", st.last_hw_depth, true, "HW_DB") + "\n";
    }

    for (u32 i = 0; i < snap.num_buffers; ++i) {
        const auto& b = snap.buffers[i];
        out += fmt::format(
            "  BUF [slot {}]: pre_kind={} special={} rw={} addr={:#x} size={} stride={} push_off={}\n",
            b.slot_index, b.pre_kind, b.special_type, b.is_written, b.address, b.size, b.stride,
            b.push_offset);
    }

    const auto f0 = [&](u32 idx) -> float {
        return idx < snap.cb0_dword_count ? std::bit_cast<float>(snap.cb0_dwords[idx]) : 0.0f;
    };
    const auto f1 = [&](u32 idx) -> float {
        return idx < snap.cb1_dword_count ? std::bit_cast<float>(snap.cb1_dwords[idx]) : 0.0f;
    };

    if (snap.cb0_dword_count > 0) {
        if (snap.pgm_hash == kHashDepthLinearize || snap.pgm_hash == kHashGenLinFloatDepth) {
            if (snap.cb0_dword_count >= 110) {
                const float c0 = f0(108);
                const float c1 = f0(109);
                const float near_est = (c0 != 1.0f) ? (c1 / (c0 - 1.0f)) : 0.0f;
                const float far_est = (c0 != 0.0f) ? (c1 / c0) : 0.0f;
                out += fmt::format(
                    "  CB0 [{} dw @ {:#x}]: LinDepth c0={} c1={} -> z(1.0)={} z(0.0)={}\n",
                    snap.cb0_dword_count, snap.cb0_address, c0, c1, near_est, far_est);
            } else {
                out += fmt::format("  CB0 [{} dw @ {:#x}]: (<110 dwords, c0/c1 out of range)\n",
                                   snap.cb0_dword_count, snap.cb0_address);
            }
        } else if (snap.pgm_hash == kHashVelocityGen) {
            if (snap.cb0_dword_count >= 122) {
                out += fmt::format(
                    "  CB0 [{} dw @ {:#x}]: LinDepth c0={} c1={} velScale=({:.6f},{:.6f})\n",
                    snap.cb0_dword_count, snap.cb0_address, f0(108), f0(109), f0(120), f0(121));
            }
            if (snap.cb1_dword_count >= 24) {
                out += fmt::format(
                    "  CB1 [{} dw @ {:#x}]: viewRay=({:.5f},{:.5f},{:.5f},{:.5f}) "
                    "prevClipToUv=({:.5f},{:.5f},{:.5f},{:.5f})\n",
                    snap.cb1_dword_count, snap.cb1_address, f1(16), f1(17), f1(18), f1(19), f1(20),
                    f1(21), f1(22), f1(23));
            }
        } else if (snap.pgm_hash == kHashVelocityGenComposite) {
            if (snap.cb0_dword_count >= 122) {
                out += fmt::format(
                    "  CB0 [{} dw @ {:#x}]: MultiPerViewport viewportPx=({:.1f},{:.1f}) "
                    "velScale=({:.6f},{:.6f})\n",
                    snap.cb0_dword_count, snap.cb0_address, f0(44), f0(45), f0(120), f0(121));
            }
        } else if (snap.pgm_hash == kHashTaaApply || snap.pgm_hash == kHashTaaApplyUpsample) {
            if (snap.cb0_dword_count >= 43) {
                const float hist_scalar = f0(40);
                out += fmt::format(
                    "  CB0 [{} dw @ {:#x}]: dst=({:.0f}x{:.0f}, rcp {:.6f},{:.6f}) "
                    "src=({:.0f}x{:.0f}, rcp {:.6f},{:.6f}) "
                    "jitter_px=({:+.5f},{:+.5f}) hist_scalar={:.4f}{} inv_exposure={:.6f}\n",
                    snap.cb0_dword_count, snap.cb0_address, f0(24), f0(25), f0(26), f0(27), f0(28),
                    f0(29), f0(30), f0(31), f0(38), f0(39), hist_scalar,
                    (hist_scalar >= 0.9999f) ? " [RESET]" : "", f0(42));
            }
        } else if (snap.pgm_hash == kHashTaaSharpen) {
            if (snap.cb0_dword_count >= 7) {
                out += fmt::format(
                    "  CB0 [{} dw @ {:#x}]: rcp=({:.6f},{:.6f}) exp={:.5f} weights=({:.4f},{:.4f},{:.4f})\n",
                    snap.cb0_dword_count, snap.cb0_address, f0(0), f0(1), f0(2), f0(4), f0(5), f0(6));
            }
        }
    }

    std::fwrite(out.data(), 1, out.size(), stderr);
    std::fflush(stderr);
}

namespace {

struct TraceEntry {
    u64 seq{};
    u64 hash{};
    u32 a0{};
    u32 a1{};
    u32 a2{};
    char tag[24]{};
};

struct TraceRingState {
    static constexpr size_t kCap = 128;
    std::mutex mutex;
    std::array<TraceEntry, kCap> ring{};
    u64 next_seq{0};
    std::atomic<u64> fsr3_dispatches{0};
    std::atomic<bool> dumped{false};
};

TraceRingState& GetTraceRing() {
    static TraceRingState st;
    return st;
}

bool ParseSyncMode() noexcept {
    const char* v = std::getenv("RC_FSR3_SYNC");
    return v && v[0] == '1' && v[1] == '\0';
}

bool TraceActive() noexcept {
    return IsEnabled() || SyncModeEnabled();
}

} // namespace

bool SyncModeEnabled() noexcept {
    static const bool enabled = ParseSyncMode();
    return enabled;
}

void NotifyFsr3Dispatch() noexcept {
    GetTraceRing().fsr3_dispatches.fetch_add(1, std::memory_order_relaxed);
}

u64 CurrentFsr3Dispatch() noexcept {
    return GetTraceRing().fsr3_dispatches.load(std::memory_order_relaxed);
}

bool ShouldPostFsr3Sync() noexcept {
    static const bool sync = SyncModeEnabled();
    return sync && GetTraceRing().fsr3_dispatches.load(std::memory_order_relaxed) >= 1;
}

void RecordTrace(const char* tag, u64 hash, u32 a0, u32 a1, u32 a2) noexcept {
    if (!TraceActive() || !tag) {
        return;
    }
    auto& st = GetTraceRing();
    std::scoped_lock lk{st.mutex};
    const u64 seq = st.next_seq++;
    auto& e = st.ring[seq % TraceRingState::kCap];
    e.seq = seq;
    e.hash = hash;
    e.a0 = a0;
    e.a1 = a1;
    e.a2 = a2;
    std::strncpy(e.tag, tag, sizeof(e.tag) - 1);
    e.tag[sizeof(e.tag) - 1] = '\0';
}

void DumpTraceRing(const char* reason) noexcept {
    auto& st = GetTraceRing();
    if (st.dumped.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    std::scoped_lock lk{st.mutex};
    const u64 total = st.next_seq;
    const u64 count = std::min<u64>(total, TraceRingState::kCap);
    const u64 start = total - count;
    std::fprintf(stderr, "=== [FSR3-FLIGHT] Dump (%s) total=%llu showing=%llu fsr3_disp=%llu ===\n",
                 reason ? reason : "unknown", static_cast<unsigned long long>(total),
                 static_cast<unsigned long long>(count),
                 static_cast<unsigned long long>(st.fsr3_dispatches.load()));
    for (u64 i = 0; i < count; ++i) {
        const auto& e = st.ring[(start + i) % TraceRingState::kCap];
        std::fprintf(stderr, "  #%05llu %-18s hash=0x%016llx a=(%u, %u, %u)\n",
                     static_cast<unsigned long long>(e.seq), e.tag,
                     static_cast<unsigned long long>(e.hash), e.a0, e.a1, e.a2);
    }
    std::fprintf(stderr, "=== [FSR3-FLIGHT] End ===\n");
    std::fflush(stderr);
}

} // namespace Vulkan::Fsr3Diag
