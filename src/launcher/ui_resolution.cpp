#include "ui.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

namespace rc {

namespace {

constexpr const char* kPatchResolution = "resolution.toml";
constexpr const char* kPatchAspect16_10 = "aspect_16_10.toml";
constexpr const char* kPatchUltrawide = "ultrawide.toml";
constexpr const char* kPatchFpsTarget = "fps_target.toml";
constexpr const char* kPatchAaMode = "aa_mode.toml";
constexpr const char* kPatchBinkTearingFix = "bink_tearing_fix.toml";
constexpr const char* kPatchDlcBouncer = "dlc_bouncer.toml";

int Align4Clamped(int v, int min_v, int max_v) {
    const int aligned = ((std::max(0, v) + 2) / 4) * 4;
    if (max_v < min_v) return max_v;
    return std::clamp(aligned, min_v, max_v);
}

bool ParseIntStrict(std::string_view text, int& out_val) {
    if (text.empty()) return false;
    int val = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    auto [ptr, ec] = std::from_chars(begin, end, val);
    if (ec != std::errc{} || ptr != end || val <= 0) {
        return false;
    }
    out_val = val;
    return true;
}

const PatchCardInfo* FindPatchCard(const std::vector<PatchCardInfo>& patches, std::string_view filename) {
    for (const auto& patch : patches) {
        if (patch.filename == filename) {
            return &patch;
        }
    }
    return nullptr;
}

const PatchParam* FindPatchParam(const PatchCardInfo* patch, std::string_view param_name) {
    if (!patch) return nullptr;
    for (const auto& param : patch->params) {
        if (param.name == param_name) {
            return &param;
        }
    }
    return nullptr;
}

bool IsVersionAtLeast(std::string_view version, int req_major, int req_minor, int req_patch) {
    if (version.empty()) return false;
    int parts[3] = {0, 0, 0};
    size_t idx = 0;
    size_t pos = 0;
    while (idx < 3 && pos < version.size()) {
        size_t dot = version.find('.', pos);
        std::string_view seg = (dot == std::string_view::npos)
            ? version.substr(pos)
            : version.substr(pos, dot - pos);
        if (seg.empty()) return false;
        int v = 0;
        const char* begin = seg.data();
        const char* end = begin + seg.size();
        auto [ptr, ec] = std::from_chars(begin, end, v);
        if (ec != std::errc{} || v < 0) return false;
        parts[idx++] = v;
        if (dot == std::string_view::npos) break;
        pos = dot + 1;
    }
    if (parts[0] != req_major) return parts[0] > req_major;
    if (parts[1] != req_minor) return parts[1] > req_minor;
    return parts[2] >= req_patch;
}

bool HasIncompatibleSetting(const PatchCardInfo* patch, std::string_view key) {
    if (!patch) return false;
    for (const auto& inc : patch->incompatible_settings) {
        if (inc == key) return true;
    }
    return false;
}

bool HasPatchAvailable(const std::vector<PatchCardInfo>& patches,
                       const std::filesystem::path& app_dir,
                       std::string_view filename) {
    if (FindPatchCard(patches, filename) != nullptr) {
        return true;
    }
    std::error_code ec;
    return std::filesystem::exists(app_dir / "patches" / filename, ec);
}

int ReadPatchIntParam(const std::vector<PatchCardInfo>& patches,
                      std::string_view filename,
                      std::string_view param_name,
                      int fallback) {
    const PatchCardInfo* patch = FindPatchCard(patches, filename);
    if (!patch) return fallback;
    for (const auto& param : patch->params) {
        if (param.name == param_name) {
            int val = 0;
            if (ParseIntStrict(param.current_value, val)) {
                return val;
            }
            return fallback;
        }
    }
    return fallback;
}

const char* AspectModeToString(AspectMode aspect) {
    switch (aspect) {
        case AspectMode::Aspect16_10: return "16:10";
        case AspectMode::Ultrawide:   return "ultrawide";
        case AspectMode::Aspect16_9:
        default:                    return "16:9";
    }
}

} // namespace

bool LauncherUI::IsLauncherManagedPatch(std::string_view filename) {
    return filename == kPatchResolution ||
           filename == kPatchAspect16_10 ||
           filename == kPatchUltrawide ||
           filename == kPatchFpsTarget ||
           filename == kPatchAaMode;
}

ManagedPatchState LauncherUI::CheckManagedPatchState(std::string_view filename, std::string* out_detail) const {
    auto set_detail = [out_detail](const std::string& msg) {
        if (out_detail) *out_detail = msg;
    };

    const PatchCardInfo* patch = FindPatchCard(loaded_patches_, filename);
    if (!patch) {
        std::error_code ec;
        const bool exists_on_disk = std::filesystem::exists(app_dir_ / "patches" / filename, ec);
        if (exists_on_disk) {
            set_detail("Failed to parse patches/" + std::string(filename));
            return ManagedPatchState::Outdated;
        }
        set_detail("Missing patches/" + std::string(filename));
        return ManagedPatchState::Missing;
    }

    if (filename == kPatchResolution) {
        const bool has_params =
            FindPatchParam(patch, "output_width") != nullptr &&
            FindPatchParam(patch, "output_height") != nullptr &&
            FindPatchParam(patch, "render_width") != nullptr &&
            FindPatchParam(patch, "render_height") != nullptr;
        if (!has_params || !IsVersionAtLeast(patch->version, 2, 0, 0)) {
            set_detail("Outdated patches/resolution.toml (requires v2.0.0+ with output/render targets)");
            return ManagedPatchState::Outdated;
        }
    } else if (filename == kPatchAspect16_10) {
        if (!IsVersionAtLeast(patch->version, 2, 0, 0) || HasIncompatibleSetting(patch, kPatchResolution)) {
            set_detail("Outdated patches/aspect_16_10.toml (requires v2.0.0+ compatible with resolution.toml)");
            return ManagedPatchState::Outdated;
        }
    } else if (filename == kPatchUltrawide) {
        if (!IsVersionAtLeast(patch->version, 2, 0, 0) || HasIncompatibleSetting(patch, kPatchResolution)) {
            set_detail("Outdated patches/ultrawide.toml (requires v2.0.0+ compatible with resolution.toml)");
            return ManagedPatchState::Outdated;
        }
    } else if (filename == kPatchFpsTarget) {
        if (FindPatchParam(patch, "fps") == nullptr) {
            set_detail("Outdated patches/fps_target.toml (missing 'fps' preset parameter)");
            return ManagedPatchState::Outdated;
        }
    } else if (filename == kPatchAaMode) {
        if (!IsVersionAtLeast(patch->version, 1, 0, 0)) {
            set_detail("Outdated patches/aa_mode.toml (requires v1.0.0+)");
            return ManagedPatchState::Outdated;
        }
    }

    set_detail("");
    return ManagedPatchState::Ready;
}

std::vector<ManagedPatchDiagnostic> LauncherUI::GetManagedPatchDiagnostics(bool only_required_by_active_config) const {
    std::vector<ManagedPatchDiagnostic> issues;
    auto check_one = [this, &issues](const char* filename, const char* feature_label) {
        std::string detail;
        ManagedPatchState st = CheckManagedPatchState(filename, &detail);
        if (st != ManagedPatchState::Ready) {
            issues.push_back({filename, feature_label, st, std::move(detail)});
        }
    };

    if (!only_required_by_active_config) {
        check_one(kPatchResolution, "Resolution & Upscale Targets (v2.0.0+)");
        check_one(kPatchAspect16_10, "16:10 Aspect & Cutscene Fixes (v2.0.0+)");
        check_one(kPatchUltrawide, "Ultrawide 21:9 / 32:9 (v2.0.0+)");
        check_one(kPatchFpsTarget, "High-FPS Targets (90-240 FPS)");
        check_one(kPatchAaMode, "Disable Engine AA / SMAA 1x");
        return issues;
    }

    AspectMode aspect = AspectMode::Aspect16_9;
    if (config_.graphics.aspect_ratio == "16:10") aspect = AspectMode::Aspect16_10;
    else if (config_.graphics.aspect_ratio == "ultrawide") aspect = AspectMode::Ultrawide;

    const bool is_neo = (config_.graphics.resolution_mode == "1440p_neo");
    const int ow = (config_.graphics.internal_width > 0) ? config_.graphics.internal_width : 1920;
    const int oh = (config_.graphics.internal_height > 0) ? config_.graphics.internal_height : 1080;
    const int rw = (config_.graphics.render_width > 0) ? config_.graphics.render_width : ow;
    const int rh = (config_.graphics.render_height > 0) ? config_.graphics.render_height : oh;
    const bool needs_res_patch =
        (!is_neo) &&
        ((aspect != AspectMode::Aspect16_9) || (ow != 1920) || (oh != 1080) || (rw != ow) || (rh != oh));

    if (needs_res_patch) {
        check_one(kPatchResolution, "Custom Resolution / Upscaling");
    }
    if (aspect == AspectMode::Aspect16_10) {
        check_one(kPatchAspect16_10, "16:10 Aspect Ratio");
    } else if (aspect == AspectMode::Ultrawide) {
        check_one(kPatchUltrawide, "Ultrawide (21:9 / 32:9)");
    }
    if (config_.graphics.fps_target >= 90) {
        check_one(kPatchFpsTarget, "90-240 FPS Target");
    }
    if (config_.graphics.upscaler == "aa_off" || config_.graphics.upscaler == "smaa") {
        check_one(kPatchAaMode, "Disable Engine AA / SMAA 1x");
    }
    return issues;
}

bool LauncherUI::HasAaModePatchFallback(std::string* out_reason) const {
    const bool wants_aa_off =
        (config_.graphics.upscaler == "aa_off" || config_.graphics.upscaler == "smaa");
    if (!wants_aa_off) {
        if (out_reason) out_reason->clear();
        return false;
    }
    if (!config_.graphics.use_binary_patches) {
        if (out_reason) {
            *out_reason = "Game Patches switch is disabled; aa_mode.toml is inactive and Engine TAA/IGTI will remain active.";
        }
        return true;
    }
    std::string detail;
    if (CheckManagedPatchState(kPatchAaMode, &detail) != ManagedPatchState::Ready) {
        if (out_reason) {
            *out_reason = detail + "; Engine TAA/IGTI will remain active.";
        }
        return true;
    }
    if (out_reason) out_reason->clear();
    return false;
}

void LauncherUI::SyncAaModePatch(bool save_immediately) {
    const bool wants_aa_off =
        (config_.graphics.upscaler == "aa_off" || config_.graphics.upscaler == "smaa");
    const bool changed = EnsurePatchActive(kPatchAaMode, wants_aa_off);
    if (save_immediately && changed) {
        SaveActivePatches();
    }
}

bool LauncherUI::HasFpsPatchFallback(std::string* out_reason) const {
    if (config_.graphics.fps_target < 90) {
        if (out_reason) out_reason->clear();
        return false;
    }
    if (!config_.graphics.use_binary_patches) {
        if (out_reason) {
            *out_reason = "Game Patches switch is disabled; 90-240 FPS patch is inactive and framerate is capped at 60 FPS.";
        }
        return true;
    }
    std::string detail;
    if (CheckManagedPatchState(kPatchFpsTarget, &detail) != ManagedPatchState::Ready) {
        if (out_reason) {
            *out_reason = detail + "; framerate is capped at 60 FPS.";
        }
        return true;
    }
    if (out_reason) out_reason->clear();
    return false;
}

int LauncherUI::GetActiveFpsTarget() const {
    if (config_.graphics.use_binary_patches &&
        active_patch_filenames_.count(kPatchFpsTarget) > 0 &&
        CheckManagedPatchState(kPatchFpsTarget) == ManagedPatchState::Ready) {
        const PatchCardInfo* fps_patch = FindPatchCard(loaded_patches_, kPatchFpsTarget);
        if (fps_patch) {
            for (const auto& param : fps_patch->params) {
                if (param.name == "fps") {
                    if (param.current_value.rfind("90", 0) == 0) return 90;
                    if (param.current_value.rfind("120", 0) == 0) return 120;
                    if (param.current_value.rfind("144", 0) == 0) return 144;
                    if (param.current_value.rfind("240", 0) == 0) return 240;
                }
            }
        }
        return (config_.graphics.fps_target >= 90) ? config_.graphics.fps_target : 120;
    }
    return config_.graphics.force_60fps ? 60 : 30;
}

void LauncherUI::ApplyFpsTarget(int target_fps, bool sync_fps_limit) {
    static constexpr int kStops[] = {30, 60, 90, 120, 144, 240};
    int snapped = kStops[0];
    int best_diff = std::abs(target_fps - snapped);
    for (int i = 1; i < 6; ++i) {
        int diff = std::abs(target_fps - kStops[i]);
        if (diff < best_diff) {
            best_diff = diff;
            snapped = kStops[i];
        }
    }

    if (snapped >= 90) {
        std::string detail;
        if (CheckManagedPatchState(kPatchFpsTarget, &detail) != ManagedPatchState::Ready) {
            process_manager_.AppendLog("[" + GetCurrentTimeString() + "] [Launcher Warning] Cannot enable " +
                                       std::to_string(snapped) + " FPS: " + detail + ". Falling back to 60 FPS.");
            snapped = 60;
        }
    }

    config_.graphics.fps_target = snapped;
    if (snapped <= 30) {
        config_.graphics.force_60fps = false;
        config_.graphics.disable_vblank = false;
        EnsurePatchActive(kPatchFpsTarget, false);
    } else if (snapped == 60) {
        config_.graphics.force_60fps = true;
        config_.graphics.disable_vblank = false;
        EnsurePatchActive(kPatchFpsTarget, false);
    } else {
        config_.graphics.force_60fps = true;
        config_.graphics.disable_vblank = true;
        config_.graphics.use_binary_patches = true;
        EnsurePatchActive(kPatchFpsTarget, true);
        SetPatchPresetParam(kPatchFpsTarget, "fps", std::to_string(snapped) + " FPS");
    }

    if (sync_fps_limit) {
        config_.graphics.fps_limit = snapped;
    }

    SaveActivePatches();
    ApplyGameFilesPatch(false);
    UpdateManualCommandFromConfig();
    SaveConfig();
}

void LauncherUI::SeedDefaultPatchesIfFirstRun() {
    if (config_.launcher.default_patches_seeded) {
        return;
    }

    for (const char* default_patch : {kPatchBinkTearingFix, kPatchDlcBouncer}) {
        if (HasPatchAvailable(loaded_patches_, app_dir_, default_patch)) {
            EnsurePatchActive(default_patch, true);
        }
    }

    config_.graphics.use_binary_patches = true;
    config_.launcher.default_patches_seeded = true;
    SaveActivePatches();
    SaveConfig();
}

bool LauncherUI::EnsurePatchActive(const std::string& filename, bool active) {
    bool changed = false;
    const PatchCardInfo* loaded = FindPatchCard(loaded_patches_, filename);
    if (active) {
        if (!loaded) {
            return false;
        }
        changed = active_patch_filenames_.insert(filename).second;
    } else {
        changed = (active_patch_filenames_.erase(filename) > 0);
    }

    for (auto& patch : loaded_patches_) {
        if (patch.filename == filename) {
            if (patch.is_active != active) {
                patch.is_active = active;
                changed = true;
            }
            break;
        }
    }
    return changed;
}

bool LauncherUI::SetPatchPresetParam(const std::string& filename,
                                     const std::string& param_name,
                                     const std::string& opt_key) {
    for (auto& patch : loaded_patches_) {
        if (patch.filename != filename) continue;
        for (auto& param : patch.params) {
            if (param.name != param_name) continue;
            if (!param.options.empty() && param.options.find(opt_key) == param.options.end()) {
                return false;
            }
            param.current_value = opt_key;
            UpdatePatchParamInFile(patch.file_path, param.name, opt_key);
            return true;
        }
    }
    return false;
}

bool LauncherUI::SetPatchIntParam(const std::string& filename,
                                  const std::string& param_name,
                                  int val) {
    for (auto& patch : loaded_patches_) {
        if (patch.filename != filename) continue;
        for (auto& param : patch.params) {
            if (param.name != param_name) continue;
            param.current_value = std::to_string(val);
            UpdatePatchParamInFile(patch.file_path, param.name, param.current_value);
            return true;
        }
    }
    return false;
}

std::pair<int, int> LauncherUI::ComputeScaledRenderSize(int output_w, int output_h, const std::string& tier) {
    auto scale_pair = [output_w, output_h](float rw_raw, float rh_raw) -> std::pair<int, int> {
        const int rw = Align4Clamped(static_cast<int>(std::lround(rw_raw)), 320, output_w);
        const int rh = Align4Clamped(static_cast<int>(std::lround(rh_raw)), 180, output_h);
        return {rw, rh};
    };

    if (tier == "ultra_quality") {
        return scale_pair(output_w * 0.77f, output_h * 0.77f);
    }
    if (tier == "quality") {
        return scale_pair(output_w / 1.5f, output_h / 1.5f);
    }
    if (tier == "balanced") {
        return scale_pair(output_w / 1.7f, output_h / 1.7f);
    }
    if (tier == "performance") {
        return scale_pair(output_w / 2.0f, output_h / 2.0f);
    }
    if (tier == "1440p_neo") {
        return {2560, 1440};
    }
    return {output_w, output_h};
}

void LauncherUI::RecomputeAutomaticMemory() {
    const bool aspect_patch_active =
        config_.graphics.use_binary_patches &&
        (active_patch_filenames_.count(kPatchAspect16_10) > 0 ||
         active_patch_filenames_.count(kPatchUltrawide) > 0);

    const int ow = (config_.graphics.internal_width > 0) ? config_.graphics.internal_width : 1920;
    const int oh = (config_.graphics.internal_height > 0) ? config_.graphics.internal_height : 1080;
    const int rw = (config_.graphics.render_width > 0) ? config_.graphics.render_width : ow;
    const int rh = (config_.graphics.render_height > 0) ? config_.graphics.render_height : oh;

    const bool high_res =
        ow > 1920 || oh > 1080 || rw > 1920 || rh > 1080;

    if (aspect_patch_active || high_res) {
        if (config_.graphics.resolution_mode == "1440p_neo") {
            config_.graphics.unlock_alloc_limits = false;
            config_.graphics.direct_memory_gb = 6;
        } else {
            config_.graphics.unlock_alloc_limits = true;
            const int64_t out_pixels = static_cast<int64_t>(ow) * static_cast<int64_t>(oh);
            const int64_t ren_pixels = static_cast<int64_t>(rw) * static_cast<int64_t>(rh);
            const int64_t max_pixels = std::max(out_pixels, ren_pixels);

            if (max_pixels > static_cast<int64_t>(7680) * 2160) {
                config_.graphics.direct_memory_gb = 18;
            } else if (max_pixels > static_cast<int64_t>(5120) * 2160) {
                config_.graphics.direct_memory_gb = 12;
            } else if (max_pixels > static_cast<int64_t>(3840) * 2160) {
                config_.graphics.direct_memory_gb = 10;
            } else {
                config_.graphics.direct_memory_gb = 8;
            }
        }
    } else if (config_.graphics.resolution_mode == "1440p_neo") {
        config_.graphics.unlock_alloc_limits = false;
        config_.graphics.direct_memory_gb = 6;
    } else {
        config_.graphics.unlock_alloc_limits = false;
        config_.graphics.direct_memory_gb = 5;
    }
}

ActiveResolutionInfo LauncherUI::GetActiveResolutionInfo() const {
    ActiveResolutionInfo info;
    auto is_patch_active = [this](const char* filename) {
        return config_.graphics.use_binary_patches &&
               active_patch_filenames_.count(filename) > 0 &&
               FindPatchCard(loaded_patches_, filename) != nullptr;
    };

    if (config_.graphics.aspect_ratio == "16:10") {
        info.aspect = AspectMode::Aspect16_10;
    } else if (config_.graphics.aspect_ratio == "ultrawide") {
        info.aspect = AspectMode::Ultrawide;
    } else if (is_patch_active(kPatchAspect16_10)) {
        info.aspect = AspectMode::Aspect16_10;
    } else if (is_patch_active(kPatchUltrawide)) {
        info.aspect = AspectMode::Ultrawide;
    } else {
        info.aspect = AspectMode::Aspect16_9;
    }

    info.is_neo = (config_.graphics.resolution_mode == "1440p_neo");
    info.upscale_tier = config_.graphics.upscale_quality.empty()
        ? std::string("native")
        : config_.graphics.upscale_quality;

    const int fallback_ow = (config_.graphics.internal_width > 0) ? config_.graphics.internal_width : 1920;
    const int fallback_oh = (config_.graphics.internal_height > 0) ? config_.graphics.internal_height : 1080;
    const int fallback_rw = (config_.graphics.render_width > 0) ? config_.graphics.render_width : fallback_ow;
    const int fallback_rh = (config_.graphics.render_height > 0) ? config_.graphics.render_height : fallback_oh;

    const bool res_needed =
        (!info.is_neo) &&
        ((info.aspect != AspectMode::Aspect16_9) ||
         (fallback_ow != 1920) || (fallback_oh != 1080) ||
         (fallback_rw != fallback_ow) || (fallback_rh != fallback_oh));

    const bool res_patch_ready = (CheckManagedPatchState(kPatchResolution) == ManagedPatchState::Ready);
    info.uses_patch = res_patch_ready && is_patch_active(kPatchResolution);

    if (info.is_neo) {
        info.output_w = 3840;
        info.output_h = 2160;
        info.render_w = 2560;
        info.render_h = 1440;
        info.effective_output_w = 3840;
        info.effective_output_h = 2160;
        info.effective_render_w = 2560;
        info.effective_render_h = 1440;
        return info;
    }

    if (info.uses_patch) {
        info.output_w = ReadPatchIntParam(loaded_patches_, kPatchResolution, "output_width", fallback_ow);
        info.output_h = ReadPatchIntParam(loaded_patches_, kPatchResolution, "output_height", fallback_oh);
        info.render_w = ReadPatchIntParam(loaded_patches_, kPatchResolution, "render_width", fallback_rw);
        info.render_h = ReadPatchIntParam(loaded_patches_, kPatchResolution, "render_height", fallback_rh);
    } else {
        info.output_w = fallback_ow;
        info.output_h = fallback_oh;
        info.render_w = fallback_rw;
        info.render_h = fallback_rh;
    }

    std::string reason;
    if (res_needed) {
        if (!config_.graphics.use_binary_patches) {
            info.patch_fallback = true;
            reason = "Game Patches switch is disabled";
        } else {
            std::string detail;
            if (CheckManagedPatchState(kPatchResolution, &detail) != ManagedPatchState::Ready) {
                info.patch_fallback = true;
                reason = detail;
            } else if (!info.uses_patch) {
                info.patch_fallback = true;
                reason = "patches/resolution.toml is not enabled in active.txt";
            } else if (info.aspect == AspectMode::Aspect16_10) {
                if (CheckManagedPatchState(kPatchAspect16_10, &detail) != ManagedPatchState::Ready) {
                    info.patch_fallback = true;
                    reason = detail;
                } else if (!is_patch_active(kPatchAspect16_10)) {
                    info.patch_fallback = true;
                    reason = "patches/aspect_16_10.toml is not enabled in active.txt";
                }
            } else if (info.aspect == AspectMode::Ultrawide) {
                if (CheckManagedPatchState(kPatchUltrawide, &detail) != ManagedPatchState::Ready) {
                    info.patch_fallback = true;
                    reason = detail;
                } else if (!is_patch_active(kPatchUltrawide)) {
                    info.patch_fallback = true;
                    reason = "patches/ultrawide.toml is not enabled in active.txt";
                }
            }
        }
    }

    if (info.patch_fallback) {
        info.fallback_reason = std::move(reason);
        info.effective_output_w = 1920;
        info.effective_output_h = 1080;
        info.effective_render_w = 1920;
        info.effective_render_h = 1080;
    } else {
        info.effective_output_w = info.output_w;
        info.effective_output_h = info.output_h;
        info.effective_render_w = info.render_w;
        info.effective_render_h = info.render_h;
    }

    return info;
}

void LauncherUI::ApplyDisplayResolution(AspectMode aspect, int output_w, int output_h,
                                        const std::string& tier,
                                        int custom_render_w, int custom_render_h) {
    output_w = Align4Clamped(output_w, 640, 7680);
    output_h = Align4Clamped(output_h, 360, 4320);

    config_.graphics.aspect_ratio = AspectModeToString(aspect);
    config_.graphics.internal_width = output_w;
    config_.graphics.internal_height = output_h;
    config_.graphics.upscale_quality = tier.empty() ? std::string("native") : tier;

    if (tier == "1440p_neo" && aspect == AspectMode::Aspect16_9 &&
        output_w == 3840 && output_h == 2160) {
        config_.graphics.resolution_mode = "1440p_neo";
        config_.graphics.framebuffer_1080 = false;
        config_.graphics.render_width = 2560;
        config_.graphics.render_height = 1440;
        EnsurePatchActive(kPatchResolution, false);
        EnsurePatchActive(kPatchAspect16_10, false);
        EnsurePatchActive(kPatchUltrawide, false);
    } else {
        config_.graphics.resolution_mode = "1080p";
        config_.graphics.framebuffer_1080 = false;

        int rw = output_w;
        int rh = output_h;
        if (tier == "custom" && custom_render_w > 0 && custom_render_h > 0) {
            rw = Align4Clamped(custom_render_w, 320, output_w);
            rh = Align4Clamped(custom_render_h, 180, output_h);
        } else {
            const auto scaled = ComputeScaledRenderSize(output_w, output_h, tier);
            rw = scaled.first;
            rh = scaled.second;
        }

        config_.graphics.render_width = rw;
        config_.graphics.render_height = rh;

        if (aspect == AspectMode::Aspect16_10) {
            EnsurePatchActive(kPatchAspect16_10, true);
            EnsurePatchActive(kPatchUltrawide, false);
        } else if (aspect == AspectMode::Ultrawide) {
            EnsurePatchActive(kPatchUltrawide, true);
            EnsurePatchActive(kPatchAspect16_10, false);
        } else {
            EnsurePatchActive(kPatchAspect16_10, false);
            EnsurePatchActive(kPatchUltrawide, false);
        }

        const bool needs_res_patch =
            (aspect != AspectMode::Aspect16_9) ||
            (output_w != 1920) || (output_h != 1080) ||
            (rw != output_w) || (rh != output_h);

        EnsurePatchActive(kPatchResolution, needs_res_patch);

        SetPatchIntParam(kPatchResolution, "output_width", output_w);
        SetPatchIntParam(kPatchResolution, "output_height", output_h);
        SetPatchIntParam(kPatchResolution, "render_width", rw);
        SetPatchIntParam(kPatchResolution, "render_height", rh);

        if (needs_res_patch) {
            config_.graphics.use_binary_patches = true;
        }
    }

    RecomputeAutomaticMemory();
    SaveActivePatches();
    ApplyGameFilesPatch(false);
    UpdateManualCommandFromConfig();
    SaveConfig();
}

void LauncherUI::ApplySmartPreset(const std::string& preset_id) {
    config_.ApplyPreset(preset_id);

    for (const char* default_patch : {kPatchBinkTearingFix, kPatchDlcBouncer}) {
        if (HasPatchAvailable(loaded_patches_, app_dir_, default_patch)) {
            EnsurePatchActive(default_patch, true);
        }
    }
    EnsurePatchActive(kPatchFpsTarget, false);
    EnsurePatchActive(kPatchAaMode, false);
    config_.graphics.disable_vblank = false;
    config_.graphics.fps_target = (config_.preset == "deck_800p") ? 30 : 60;
    config_.graphics.fps_limit = config_.graphics.fps_target;

    if (config_.preset == "deck_800p") {
        ApplyDisplayResolution(AspectMode::Aspect16_10, 1280, 800, "native");
    } else if (config_.preset == "1440p_60") {
        ApplyDisplayResolution(AspectMode::Aspect16_9, 2560, 1440, "native");
    } else if (config_.preset == "4k_pro_60") {
        ApplyDisplayResolution(AspectMode::Aspect16_9, 3840, 2160, "native");
    } else {
        ApplyDisplayResolution(AspectMode::Aspect16_9, 1920, 1080, "native");
    }
}

std::string LauncherUI::DetectSmartPreset() const {
    const std::string base = config_.DetectMatchingPreset();
    if (base.empty()) {
        return "";
    }

    if (active_patch_filenames_.count(kPatchFpsTarget) > 0) {
        return "";
    }

    const bool res_active = active_patch_filenames_.count(kPatchResolution) > 0;
    const bool a16_10_active = active_patch_filenames_.count(kPatchAspect16_10) > 0;
    const bool uw_active = active_patch_filenames_.count(kPatchUltrawide) > 0;
    const ActiveResolutionInfo res = GetActiveResolutionInfo();
    if (res.patch_fallback || HasFpsPatchFallback()) {
        return "";
    }

    if (base == "deck_800p") {
        if (!a16_10_active || !res_active || uw_active) return "";
        if (res.output_w != 1280 || res.output_h != 800 ||
            res.render_w != 1280 || res.render_h != 800) {
            return "";
        }
        return base;
    }

    if (base == "1080p_60") {
        if (a16_10_active || uw_active) return "";
        if (res.output_w != 1920 || res.output_h != 1080 ||
            res.render_w != 1920 || res.render_h != 1080) {
            return "";
        }
        return base;
    }

    if (base == "1440p_60") {
        if (!res_active || a16_10_active || uw_active) return "";
        if (res.output_w != 2560 || res.output_h != 1440 ||
            res.render_w != 2560 || res.render_h != 1440) {
            return "";
        }
        return base;
    }

    if (base == "4k_pro_60") {
        if (!res_active || a16_10_active || uw_active) return "";
        if (res.output_w != 3840 || res.output_h != 2160 ||
            res.render_w != 3840 || res.render_h != 2160) {
            return "";
        }
        return base;
    }

    return "";
}

} // namespace rc
