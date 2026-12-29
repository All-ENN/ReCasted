#include "ui.h"
#include "ui_theme.h"
#include "ui_widgets.h"
#include <imgui_internal.h>
#include <SDL3/SDL.h>
#include <cstring>
#include <fstream>
#include <sstream>
#include <iostream>
#include <iomanip>
#include <chrono>
#include <algorithm>
#include <cctype>
#include <toml++/toml.hpp>

namespace rc {

std::string LauncherUI::GetUpscalerPipelineLabel(bool is_native, bool compact) const {
    const std::string& up = config_.graphics.upscaler;
    const std::string& fg = config_.graphics.frame_gen;
    std::string sr;
    if (up == "fsr3") {
        sr = compact ? "FSR 3.1" : (is_native ? "FSR 3.1.4 Native AA" : "FSR 3.1.4");
    } else if (up == "dlss") {
        if (config_.graphics.dlss_preset.empty() || config_.graphics.dlss_preset == "default") {
            sr = "DLSS";
        } else {
            sr = compact ? ("DLSS (" + config_.graphics.dlss_preset + ")")
                         : ("DLSS (Preset " + config_.graphics.dlss_preset + ")");
        }
    } else if (up == "fsr4") {
        sr = compact ? "FSR 4" : "FSR 4.1.2";
    } else if (up == "xess") {
        sr = compact ? "XeSS 2" : "XeSS 2.0.2 DP4a";
    } else if (up == "smaa") {
        std::string preset_lbl = "High";
        if (config_.graphics.smaa_preset == "low") preset_lbl = "Low";
        else if (config_.graphics.smaa_preset == "medium") preset_lbl = "Medium";
        else if (config_.graphics.smaa_preset == "ultra") preset_lbl = "Ultra";
        sr = compact ? "SMAA" : ("SMAA 1x (" + preset_lbl + ")");
    } else if (up == "aa_off") {
        sr = compact ? "AA Off" : "No Anti-Aliasing";
    } else {
        sr = is_native ? "Native TAA" : "Engine IGTI Upscaling";
    }
    if (up == "fsr3" || up == "dlss" || up == "fsr4" || up == "xess") {
        if (fg == "fsr3") sr += compact ? " + FG" : " + FSR 3.1.4 FG";
        else if (fg == "xefg") sr += compact ? " + XeFG" : " + XeFG 1.3";
        else if (fg == "dlssg") sr += " + DLSS-G";
    }
    return sr;
}

std::string LauncherUI::GetCurrentTimeString() {
    auto now = std::chrono::system_clock::now();
    auto in_time_t = std::chrono::system_clock::to_time_t(now);
    std::stringstream ss;
    ss << std::put_time(std::localtime(&in_time_t), "%H:%M:%S");
    return ss.str();
}

bool LauncherUI::CaseInsensitiveFind(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return true;
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needle.begin(), needle.end(),
        [](char ch1, char ch2) {
            return std::tolower(static_cast<unsigned char>(ch1)) ==
                   std::tolower(static_cast<unsigned char>(ch2));
        }
    );
    return it != haystack.end();
}

static std::string ReadSmallTextFile(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::in | std::ios::binary);
    if (!f.is_open()) return "";
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

LauncherUI::LauncherUI(const std::filesystem::path& app_dir)
    : app_dir_(app_dir)
{
    config_path_ = app_dir_ / "recasted_config.json";
    config_ = LauncherConfig::LoadFromFile(config_path_);

    // If default game_path doesn't exist, try auto-detecting
    if (!std::filesystem::exists(app_dir_ / config_.game_path)) {
        auto candidates = DetectGameInstallations();
        if (!candidates.empty()) {
            config_.game_path = candidates[0];
        }
    }

    // Read external edits in pkg_settings.set / commandline.txt before UI/CLI initialization
    SyncConfigFromGameFiles(true, false, false);

    // Initialize path buffer
    std::strncpy(game_path_buf_, config_.game_path.c_str(), sizeof(game_path_buf_) - 1);
    game_path_buf_[sizeof(game_path_buf_) - 1] = '\0';

    RefreshTrophies();
    RefreshPatches();
    SeedDefaultPatchesIfFirstRun();
    SyncAaModePatch(true);
    if (config_.graphics.use_binary_patches &&
        active_patch_filenames_.count("fps_target.toml") > 0 &&
        CheckManagedPatchState("fps_target.toml") == ManagedPatchState::Ready) {
        config_.graphics.force_60fps = true;
        config_.graphics.disable_vblank = true;
        config_.graphics.fps_target = GetActiveFpsTarget();
    } else if (config_.graphics.fps_target < 90) {
        config_.graphics.fps_target = config_.graphics.force_60fps ? 60 : 30;
    }
    RecomputeAutomaticMemory();

    if (config_.manual_override.enabled && !config_.manual_override.custom_command.empty()) {
        std::strncpy(manual_command_buf_, config_.manual_override.custom_command.c_str(), sizeof(manual_command_buf_) - 1);
        manual_command_buf_[sizeof(manual_command_buf_) - 1] = '\0';
    } else {
        UpdateManualCommandFromConfig();
    }

    intel_modal_pending_ = ShouldShowIntelWarning() && !config_.launcher.intel_warning_accepted;

    // Initial diagnostic boot logs
    std::string t = GetCurrentTimeString();
    process_manager_.AppendLog("[" + t + "] ReCasted Launcher initialized.");
    if (ShouldShowIntelWarning()) {
        process_manager_.AppendLog("[" + t + "] [Hardware] Intel CPU on Windows detected (Red Zone Protection mode: " +
                                   config_.experimental.red_zone_mode + ").");
    }

    auto info = CheckGameIntegrity(config_.game_path);
    if (info.is_ready()) {
        process_manager_.AppendLog("[" + t + "] Checking " + config_.game_path + ": gamecore.so and assets detected (Ready to launch).");
    } else if (info.has_eboot && info.has_asset_archive) {
        process_manager_.AppendLog("[" + t + "] Checking " + config_.game_path + ": eboot.bin detected. Preparation required in Game Setup.");
    } else if (info.has_eboot && !info.has_asset_archive) {
        process_manager_.AppendLog("[" + t + "] Warning: asset_archive/ missing in " + config_.game_path + ". Use 'Game Setup' tab to check game files.");
    } else {
        const std::string path_label = info.path_configured ? config_.game_path : "<Not set>";
        process_manager_.AppendLog("[" + t + "] Warning: Game files not found in " + path_label + ". Use 'Game Setup' tab to locate game.");
    }

    const ActiveResolutionInfo res = GetActiveResolutionInfo();
    const std::string active_preset = DetectSmartPreset();
    std::string preset_desc = "Custom";
    if (active_preset == "deck_800p") preset_desc = "Steam Deck 800p";
    else if (active_preset == "1080p_60") preset_desc = "Standard 1080p 60 FPS";
    else if (active_preset == "1440p_60") preset_desc = "High 1440p 60 FPS";
    else if (active_preset == "4k_pro_60") preset_desc = "Ultra 4K Pro 60 FPS";

    process_manager_.AppendLog(
        "[" + t + "] Profile: " + preset_desc +
        " | Render " + std::to_string(res.effective_render_w) + "x" + std::to_string(res.effective_render_h) +
        " -> Output " + std::to_string(res.effective_output_w) + "x" + std::to_string(res.effective_output_h) +
        (config_.graphics.upscaler != "off"
             ? (" (" + GetUpscalerPipelineLabel(res.effective_render_w == res.effective_output_w &&
                                                res.effective_render_h == res.effective_output_h, true) + ")")
             : "") +
        " | Memory: " + std::to_string(config_.graphics.direct_memory_gb) + " GiB (Auto)."
    );
    if (res.patch_fallback) {
        process_manager_.AppendLog("[" + t + "] [WARNING] Display fallback active (" + res.fallback_reason + ") - running at 1920x1080.");
    }
    std::string fps_warn;
    if (HasFpsPatchFallback(&fps_warn)) {
        process_manager_.AppendLog("[" + t + "] [WARNING] " + fps_warn);
    }
    std::string aa_warn;
    if (HasAaModePatchFallback(&aa_warn)) {
        process_manager_.AppendLog("[" + t + "] [WARNING] " + aa_warn);
    }
}

LauncherUI::~LauncherUI() {
    fetch_cancel_.store(true);
    if (fetch_thread_.joinable()) {
        fetch_thread_.join();
    }
    if (prep_thread_.joinable()) {
        prep_thread_.join();
    }
    SaveConfig();
}

void LauncherUI::SaveConfig() {
    config_.game_path = game_path_buf_;
    if (config_.manual_override.enabled) {
        config_.manual_override.custom_command = manual_command_buf_;
    }
    config_.SaveToFile(config_path_);
}

void LauncherUI::UpdateManualCommandFromConfig() {
#if defined(_WIN32)
    bool is_win = true;
#else
    bool is_win = false;
#endif
    std::string cmd = ProcessManager::GenerateCommandLine(config_, is_win);
    std::strncpy(manual_command_buf_, cmd.c_str(), sizeof(manual_command_buf_) - 1);
    manual_command_buf_[sizeof(manual_command_buf_) - 1] = '\0';
}

bool LauncherUI::SyncConfigFromGameFiles(bool force_all, bool throttle, bool log_changes) {
    std::error_code ec;
    std::filesystem::path game_dir = app_dir_ / config_.game_path;

    if (game_dir != synced_game_dir_) {
        synced_game_dir_ = game_dir;
        has_pkg_mtime_ = false;
        has_cmd_mtime_ = false;
        force_all = true;
    }

    auto now = std::chrono::steady_clock::now();
    if (!force_all && throttle && last_file_sync_check_.time_since_epoch().count() != 0) {
        if (now - last_file_sync_check_ < std::chrono::milliseconds(500)) {
            return false;
        }
    }
    last_file_sync_check_ = now;

    if (!std::filesystem::exists(game_dir, ec)) {
        return false;
    }

    std::vector<std::string> notes;
    bool changed = false;

    std::filesystem::path pkg_path = game_dir / "pkg_settings.set";
    if (std::filesystem::exists(pkg_path, ec)) {
        auto mtime = std::filesystem::last_write_time(pkg_path, ec);
        if (!ec && (force_all || !has_pkg_mtime_ || mtime != last_pkg_mtime_)) {
            last_pkg_mtime_ = mtime;
            has_pkg_mtime_ = true;
            if (FilePatcher::SyncFromPkgSettings(ReadSmallTextFile(pkg_path), config_, &notes)) {
                changed = true;
            }
        }
    } else {
        has_pkg_mtime_ = false;
    }

    std::filesystem::path cmd_path = game_dir / "commandline.txt";
    if (std::filesystem::exists(cmd_path, ec)) {
        auto mtime = std::filesystem::last_write_time(cmd_path, ec);
        if (!ec && (force_all || !has_cmd_mtime_ || mtime != last_cmd_mtime_)) {
            last_cmd_mtime_ = mtime;
            has_cmd_mtime_ = true;
            if (FilePatcher::SyncFromCommandLine(ReadSmallTextFile(cmd_path), config_, &notes)) {
                changed = true;
            }
        }
    } else {
        has_cmd_mtime_ = false;
    }

    if (changed) {
        RecomputeAutomaticMemory();
        UpdateManualCommandFromConfig();
        SaveConfig();
        if (log_changes && !notes.empty()) {
            std::string summary;
            for (size_t i = 0; i < notes.size(); ++i) {
                if (i > 0) summary += ", ";
                summary += notes[i];
            }
            process_manager_.AppendLog("[" + GetCurrentTimeString() + "] [Sync] Detected changes in game files: " + summary);
        }
    }
    return changed;
}

bool LauncherUI::ApplyGameFilesPatch(bool create_if_missing, std::string* error_msg) {
    std::error_code ec;
    std::filesystem::path game_dir = app_dir_ / config_.game_path;
    if (!std::filesystem::exists(game_dir, ec)) {
        return false;
    }

    std::filesystem::path pkg_path = game_dir / "pkg_settings.set";
    std::filesystem::path cmd_path = game_dir / "commandline.txt";
    if (!create_if_missing && !std::filesystem::exists(pkg_path, ec) && !std::filesystem::exists(cmd_path, ec)) {
        return false;
    }

    if (!FilePatcher::ApplyAll(game_dir, config_, error_msg)) {
        return false;
    }

    synced_game_dir_ = game_dir;
    if (std::filesystem::exists(pkg_path, ec)) {
        auto mtime = std::filesystem::last_write_time(pkg_path, ec);
        if (!ec) { last_pkg_mtime_ = mtime; has_pkg_mtime_ = true; }
    }
    if (std::filesystem::exists(cmd_path, ec)) {
        auto mtime = std::filesystem::last_write_time(cmd_path, ec);
        if (!ec) { last_cmd_mtime_ = mtime; has_cmd_mtime_ = true; }
    }
    return true;
}

bool LauncherUI::ValidateGameDirectory(const std::filesystem::path& dir, bool& has_eboot, bool& has_core, bool& has_content) {
    std::error_code ec;
    has_eboot = std::filesystem::exists(dir / "eboot.bin", ec);
    has_core = std::filesystem::exists(app_dir_ / "gamecore.so", ec) ||
               std::filesystem::exists(app_dir_ / "out" / "rcps4-build" / "gamecore.so", ec) ||
               std::filesystem::exists(dir / "gamecore.so", ec);
    has_content = std::filesystem::exists(app_dir_ / "content.bin", ec) ||
                  std::filesystem::exists(app_dir_ / "out" / "rcps4-build" / "content.bin", ec) ||
                  std::filesystem::exists(dir / "content.bin", ec);
    return has_eboot || has_core;
}

std::vector<std::string> LauncherUI::DetectGameInstallations() {
    std::vector<std::string> results;
    std::vector<std::string> candidates = {
        "game/CUSA01073",
        "CUSA01073",
        "../game/CUSA01073",
        "../CUSA01073",
        "game/CUSA01047",
        "CUSA01047",
        "../game/CUSA01047",
        "../CUSA01047",
        "game",
        "../game"
    };

    std::error_code ec;
    for (const auto& rel : candidates) {
        std::filesystem::path p = app_dir_ / rel;
        if (std::filesystem::exists(p / "eboot.bin", ec) || std::filesystem::exists(p / "gamecore.so", ec)) {
            results.push_back(rel);
        }
    }
    return results;
}

GameIntegrityInfo LauncherUI::CheckGameIntegrity(const std::filesystem::path& path, bool force_refresh) {
    const std::string raw_path = path.string();
    const bool has_non_space = std::any_of(raw_path.begin(), raw_path.end(), [](unsigned char c) {
        return !std::isspace(c);
    });
    const std::filesystem::path resolved = has_non_space
        ? (path.is_absolute() ? path : (app_dir_ / path))
        : std::filesystem::path();
    const std::string cache_key = has_non_space ? resolved.string() : std::string();

    static std::string s_cached_integrity_key;
    static auto s_last_integrity_scan = std::chrono::steady_clock::time_point::min();
    static GameIntegrityInfo s_cached_integrity;
    const auto now_scan = std::chrono::steady_clock::now();
    if (!force_refresh && s_cached_integrity_key == cache_key &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now_scan - s_last_integrity_scan).count() < 1000) {
        return s_cached_integrity;
    }

    GameIntegrityInfo info;
    info.path_configured = has_non_space;
    info.resolved_path = resolved;
    std::error_code ec;
    info.folder_exists = has_non_space &&
                         std::filesystem::exists(info.resolved_path, ec) &&
                         std::filesystem::is_directory(info.resolved_path, ec);

    if (info.folder_exists) {
        auto eboot_path = info.resolved_path / "eboot.bin";
        info.has_eboot = std::filesystem::exists(eboot_path, ec);
        if (info.has_eboot) info.eboot_size = std::filesystem::file_size(eboot_path, ec);

        info.has_asset_archive = std::filesystem::exists(info.resolved_path / "asset_archive", ec);
        info.has_pkg_settings = std::filesystem::exists(info.resolved_path / "pkg_settings.set", ec);
        info.has_commandline = std::filesystem::exists(info.resolved_path / "commandline.txt", ec);
    }

    auto core_path = app_dir_ / "gamecore.so";
    if (!std::filesystem::exists(core_path, ec)) {
        core_path = app_dir_ / "out" / "rcps4-build" / "gamecore.so";
        if (!std::filesystem::exists(core_path, ec) && info.folder_exists) {
            core_path = info.resolved_path / "gamecore.so";
        }
    }
    info.has_core = std::filesystem::exists(core_path, ec);
    if (info.has_core) info.core_size = std::filesystem::file_size(core_path, ec);

    auto content_path = app_dir_ / "content.bin";
    if (!std::filesystem::exists(content_path, ec)) {
        content_path = app_dir_ / "out" / "rcps4-build" / "content.bin";
        if (!std::filesystem::exists(content_path, ec) && info.folder_exists) {
            content_path = info.resolved_path / "content.bin";
        }
    }
    info.has_content = std::filesystem::exists(content_path, ec);
    if (info.has_content) info.content_size = std::filesystem::file_size(content_path, ec);

    static std::string s_cached_path;
    static auto s_last_trophy_scan = std::chrono::steady_clock::time_point::min();
    static int s_cached_trophy_count = 0;

    auto now = std::chrono::steady_clock::now();
    if (s_cached_path != info.resolved_path.string() ||
        std::chrono::duration_cast<std::chrono::milliseconds>(now - s_last_trophy_scan).count() > 1000) {
        s_cached_path = info.resolved_path.string();
        s_last_trophy_scan = now;

        std::vector<std::filesystem::path> icon_dirs = {
            app_dir_ / "trophies" / "icons",
            info.resolved_path / "trophies" / "icons",
            std::filesystem::path("trophies") / "icons",
        };
        int max_icons = 0;
        for (const auto& dir : icon_dirs) {
            if (std::filesystem::exists(dir, ec) && std::filesystem::is_directory(dir, ec)) {
                int count = 0;
                for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                    if (ec) break;
                    if (!entry.is_regular_file(ec)) continue;
                    std::string fname = entry.path().filename().string();
                    if (fname.size() >= 4 &&
                        (fname.ends_with(".PNG") || fname.ends_with(".png"))) {
                        count++;
                    }
                }
                if (count > max_icons) {
                    max_icons = count;
                }
            }
        }
        s_cached_trophy_count = max_icons;
    }

    info.trophy_icons_count = s_cached_trophy_count;
    info.has_trophies = (s_cached_trophy_count >= rc::trophy::TOTAL_TROPHIES);

    s_cached_integrity_key = cache_key;
    s_last_integrity_scan = std::chrono::steady_clock::now();
    s_cached_integrity = info;
    return info;
}

void LauncherUI::HandleFileDrop(const char* dropped_path) {
    if (!dropped_path) return;
    std::filesystem::path p(dropped_path);
    std::error_code ec;
    if (std::filesystem::is_directory(p, ec)) {
        if (std::filesystem::exists(p / "CUSA01073" / "eboot.bin", ec)) {
            QueueNewGamePath((p / "CUSA01073").string());
        } else if (std::filesystem::exists(p / "CUSA01047" / "eboot.bin", ec)) {
            QueueNewGamePath((p / "CUSA01047").string());
        } else {
            QueueNewGamePath(p.string());
        }
    } else {
        QueueNewGamePath(p.parent_path().string());
    }
}

void LauncherUI::QueueNewGamePath(const std::string& path) {
    std::lock_guard<std::mutex> lock(pending_mutex_);
    pending_game_path_ = path;
    has_pending_game_path_ = true;
}

void LauncherUI::SetGamePath(const std::string& path) {
    config_.game_path = path;
    std::strncpy(game_path_buf_, path.c_str(), sizeof(game_path_buf_) - 1);
    game_path_buf_[sizeof(game_path_buf_) - 1] = '\0';
    SyncConfigFromGameFiles(true, false, true);
    RecomputeAutomaticMemory();
    UpdateManualCommandFromConfig();
    SaveConfig();
    RefreshTrophies();

    std::string t = GetCurrentTimeString();
    process_manager_.AppendLog("[" + t + "] [Launcher] Selected game folder: " + path);

    auto info = CheckGameIntegrity(path, true);
    if (info.is_ready()) {
        process_manager_.AppendLog("[" + t + "] [Launcher] Verified: gamecore.so and assets present (" + std::to_string(info.core_size / (1024 * 1024)) + " MB) - ready to play!");
    } else if (info.has_eboot && !info.has_asset_archive) {
        process_manager_.AppendLog("[" + t + "] [Launcher Warning] Detected eboot.bin, but asset_archive/ is missing in '" + info.resolved_path.string() + "'.");
    } else if (info.has_eboot) {
        process_manager_.AppendLog("[" + t + "] [Launcher] Detected eboot.bin (" + std::to_string(info.eboot_size / (1024 * 1024)) + " MB). Native image preparation required.");
    } else {
        process_manager_.AppendLog("[" + t + "] [Launcher Warning] Game files (eboot.bin) not found in '" + info.resolved_path.string() + "'.");
    }
}

bool LauncherUI::ProcessPendingUpdates() {
    std::string new_path;
    {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        if (has_pending_game_path_) {
            new_path = pending_game_path_;
            has_pending_game_path_ = false;
        }
    }
    if (!new_path.empty()) {
        SetGamePath(new_path);
        return true;
    }
    return false;
}

bool LauncherUI::PollIdleUpdates() {
    bool updated = ProcessPendingUpdates();
    if (SyncConfigFromGameFiles(false, true, true)) {
        updated = true;
    }
    if (current_tab_ == LauncherTab::Play) {
        process_manager_.LockLogs([&](const std::vector<std::string>& logs) {
            if (logs.size() != last_log_count_) {
                updated = true;
            }
        });
    }
    if (current_tab_ == LauncherTab::GameSetup) {
        const bool prep_now = is_preparing_.load();
        size_t prep_len = 0;
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            prep_len = prep_log_.size();
        }
        if (prep_now != last_is_preparing_ || prep_len != last_prep_log_len_) {
            updated = true;
        }
    }
    if (current_tab_ == LauncherTab::Trophies) {
        int prev_unlocked = unlocked_count_;
        CheckTrophiesRefresh();
        if (unlocked_count_ != prev_unlocked) {
            updated = true;
        }
    }
    return updated;
}

void LauncherUI::Render() {
    rc::ui::SetWidgetScale(scale_);
    ProcessPendingUpdates();
    SyncConfigFromGameFiles(false, true, true);

    if (auto_launch_pending_ && !intel_modal_pending_) {
        auto_launch_pending_ = false;
        process_manager_.AppendLog("[" + GetCurrentTimeString() + "] [Launcher] Auto-launch flag (--playnow) detected.");
        LaunchGame();
    }

    if (copy_feedback_timer_ > 0.0f) {
        copy_feedback_timer_ -= ImGui::GetIO().DeltaTime;
    }

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);

    ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoDecoration |
                                    ImGuiWindowFlags_NoMove |
                                    ImGuiWindowFlags_NoResize |
                                    ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_NoBringToFrontOnFocus |
                                    ImGuiWindowFlags_NoBackground;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::Begin("LauncherRootWindow", nullptr, window_flags);

    float header_height = UITheme::HeaderHeight(scale_);
    float body_height = vp->WorkSize.y - header_height;
    float sidebar_width = UITheme::SidebarWidth(scale_);
    float content_width = vp->WorkSize.x - sidebar_width;

    ImGui::SetCursorPos(ImVec2(0.0f, 0.0f));
    RenderHeader(vp->WorkSize.x, header_height);

    ImGui::SetCursorPos(ImVec2(0.0f, header_height));
    RenderSidebar(sidebar_width, body_height);

    ImGui::SetCursorPos(ImVec2(sidebar_width, header_height));
    RenderContentArea(content_width, body_height);

    RenderIntelWarningModal();
    HandleGameExitIfNeeded();
    RenderExitErrorModal();

    ImGui::PopStyleVar();
    ImGui::End();
}

void LauncherUI::RenderHeader(float width, float height) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f * scale_, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);

    ImGui::BeginChild("LauncherHeader", ImVec2(width, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 win_pos = ImGui::GetWindowPos();
    dl->AddLine(ImVec2(win_pos.x, win_pos.y + height - 1.0f),
                ImVec2(win_pos.x + width, win_pos.y + height - 1.0f),
                IM_COL32(56, 56, 56, 255));

    float title_y = (height - 28.0f * scale_) * 0.5f;
    ImGui::SetCursorPos(ImVec2(24.0f * scale_, title_y));

    if (LauncherFonts::Title) ImGui::PushFont(LauncherFonts::Title);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
    ImGui::TextUnformatted("ReCasted");
    ImGui::PopStyleColor();
    if (LauncherFonts::Title) ImGui::PopFont();

    // Subtle right-side build/status pill
    const ActiveResolutionInfo res = GetActiveResolutionInfo();
    const int active_fps = GetActiveFpsTarget();
    const bool is_native_hdr = (res.effective_render_w == res.effective_output_w &&
                                res.effective_render_h == res.effective_output_h);
    std::string status_txt = std::to_string(res.effective_output_w) + "x" + std::to_string(res.effective_output_h) +
                             "  |  " + std::to_string(active_fps) + " FPS" +
                             (config_.graphics.upscaler != "off"
                                  ? ("  |  " + GetUpscalerPipelineLabel(is_native_hdr, true))
                                  : "");
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImVec2 st_sz = ImGui::CalcTextSize(status_txt.c_str());
    float pill_pad_x = 12.0f * scale_;
    float pill_w = st_sz.x + pill_pad_x * 2.0f;
    float pill_h = 26.0f * scale_;
    float pill_x = width - pill_w - 20.0f * scale_;
    float pill_y = (height - pill_h) * 0.5f;
    if (pill_x > 220.0f * scale_) {
        ImVec2 pp(win_pos.x + pill_x, win_pos.y + pill_y);
        dl->AddRectFilled(pp, ImVec2(pp.x + pill_w, pp.y + pill_h), IM_COL32(28, 28, 28, 255));
        dl->AddRect(pp, ImVec2(pp.x + pill_w, pp.y + pill_h), IM_COL32(56, 56, 56, 255));
        dl->AddText(ImVec2(pp.x + pill_pad_x, pp.y + (pill_h - st_sz.y) * 0.5f),
                    IM_COL32(180, 200, 210, 255), status_txt.c_str());
    }
    if (LauncherFonts::Small) ImGui::PopFont();

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

void LauncherUI::RenderSidebar(float width, float height) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 12.0f * scale_));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);

    ImGui::BeginChild("LauncherSidebar", ImVec2(width, height), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 win_pos = ImGui::GetWindowPos();
    dl->AddLine(ImVec2(win_pos.x + width - 1.0f, win_pos.y),
                ImVec2(win_pos.x + width - 1.0f, win_pos.y + height),
                IM_COL32(56, 56, 56, 255));

    auto DrawNavTab = [this, width](const char* label, LauncherTab tab) {
        bool is_active = (current_tab_ == tab);
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImVec2 size(width, 48.0f * scale_);

        ImGui::InvisibleButton(label, size);
        bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemClicked()) {
            rebinding_action_.clear();
            current_tab_ = tab;
            if (tab == LauncherTab::Trophies) {
                RefreshTrophies();
            }
        }

        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        if (is_active) {
            draw_list->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), IM_COL32(36, 36, 36, 255));
            draw_list->AddRectFilled(p, ImVec2(p.x + 4.0f * scale_, p.y + size.y), IM_COL32(0, 210, 255, 255));
        } else if (hovered) {
            draw_list->AddRectFilled(p, ImVec2(p.x + size.x - 1.0f, p.y + size.y), IM_COL32(43, 43, 43, 255));
        }

        ImU32 text_col = (is_active || hovered) ? IM_COL32(255, 255, 255, 255) : IM_COL32(208, 208, 208, 255);
        if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
        ImVec2 text_sz = ImGui::CalcTextSize(label);
        ImVec2 text_pos(p.x + 22.0f * scale_, p.y + (size.y - text_sz.y) * 0.5f);
        draw_list->AddText(text_pos, text_col, label);
        if (LauncherFonts::Regular) ImGui::PopFont();
    };

    DrawNavTab("Play", LauncherTab::Play);
    DrawNavTab("Settings", LauncherTab::Settings);
    DrawNavTab("Patches", LauncherTab::Patches);
    DrawNavTab("Controls", LauncherTab::Controls);
    DrawNavTab("Trophies", LauncherTab::Trophies);
    DrawNavTab("Manual Edit", LauncherTab::ManualEdit);
    DrawNavTab("Game Setup", LauncherTab::GameSetup);

    // Bottom repository link buttons (GitLab / GitHub)
    {
        static constexpr const char* kGitLabUrl = "https://gitlab.com/AndyALRLabs/ReCasted";
        static constexpr const char* kGitHubUrl = "https://github.com/All-ENN/ReCasted";

        const float pad_x = 12.0f * scale_;
        const float gap = 8.0f * scale_;
        const float btn_h = 30.0f * scale_;
        const float btn_w = (width - pad_x * 2.0f - gap - 1.0f) * 0.5f;
        const float footer_y = height - btn_h - 14.0f * scale_;

        if (footer_y > ImGui::GetCursorPosY() + 12.0f * scale_ && btn_w > 40.0f * scale_) {
            const float sep_y = win_pos.y + footer_y - 10.0f * scale_;
            dl->AddLine(ImVec2(win_pos.x + pad_x, sep_y),
                        ImVec2(win_pos.x + width - pad_x - 1.0f, sep_y),
                        IM_COL32(48, 48, 48, 255));

            ImGui::SetCursorPos(ImVec2(pad_x, footer_y));
            if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
            ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(34, 34, 34, 255));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(52, 52, 52, 255));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(42, 42, 42, 255));
            ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(68, 68, 68, 255));
            ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f * scale_);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f * scale_);

            if (ImGui::Button("GitLab##SidebarGitLab", ImVec2(btn_w, btn_h))) {
                SDL_OpenURL(kGitLabUrl);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", kGitLabUrl);
            }

            ImGui::SameLine(0.0f, gap);
            if (ImGui::Button("GitHub##SidebarGitHub", ImVec2(btn_w, btn_h))) {
                SDL_OpenURL(kGitHubUrl);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", kGitHubUrl);
            }

            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(5);
            if (LauncherFonts::Small) ImGui::PopFont();
        }
    }

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

void LauncherUI::RenderContentArea(float width, float height) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f * scale_, 16.0f * scale_));

    ImGui::BeginChild("LauncherContentArea", ImVec2(width, height), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_None);
    if (initial_scroll_y_ > 0.0f) {
        ImGui::SetScrollY(initial_scroll_y_);
    }

    switch (current_tab_) {
        case LauncherTab::Play:       RenderPlayTab(); break;
        case LauncherTab::Settings:   RenderSettingsTab(); break;
        case LauncherTab::Patches:    RenderPatchesTab(); break;
        case LauncherTab::Controls:   RenderControlsTab(); break;
        case LauncherTab::Trophies:   RenderTrophiesTab(); break;
        case LauncherTab::ManualEdit: RenderManualEditTab(); break;
        case LauncherTab::GameSetup:  RenderGameSetupTab(); break;
    }

    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

bool LauncherUI::LaunchGame() {
    std::string t = GetCurrentTimeString();
    process_manager_.AppendLog("[" + t + "] --- INITIATING GAME LAUNCH ---");

    auto game_info = CheckGameIntegrity(config_.game_path, true);

    if (!game_info.is_ready()) {
        if (!game_info.path_configured) {
            process_manager_.AppendLog("[" + t + "] [ERROR] Target game path is not set.");
            process_manager_.AppendLog("[" + t + "] Please select your game directory (CUSA01073 / CUSA01047) in the 'Game Setup' tab.");
        } else if (!game_info.folder_exists || !game_info.has_eboot) {
            process_manager_.AppendLog("[" + t + "] [ERROR] Game files (eboot.bin) not found in '" + config_.game_path + "'.");
            process_manager_.AppendLog("[" + t + "] Please select your game directory (CUSA01073 / CUSA01047) in the 'Game Setup' tab.");
        } else if (!game_info.has_asset_archive) {
            process_manager_.AppendLog("[" + t + "] [ERROR] Game assets (asset_archive/) not found in '" + config_.game_path + "'.");
            process_manager_.AppendLog("[" + t + "] Make sure you selected the full game dump folder in the 'Game Setup' tab.");
        } else {
            process_manager_.AppendLog("[" + t + "] [WARNING] gamecore.so not found! Game must be prepared from eboot.bin first.");
            process_manager_.AppendLog("[" + t + "] Switching to 'Game Setup' tab. Click 'PREPARE GAME NOW' to build native image.");
        }
        current_tab_ = LauncherTab::GameSetup;
        return false;
    }

    SyncConfigFromGameFiles(false, false, true);
    RecomputeAutomaticMemory();
    SaveConfig();
    if (config_.graphics.use_binary_patches) {
        RefreshPatches();
        SaveActivePatches();
    }

    std::string err;
    if (!ApplyGameFilesPatch(true, &err)) {
        process_manager_.AppendLog("[" + t + "] [Launcher Warning] File patcher: " + err);
    }

    if (config_.manual_override.enabled && !config_.manual_override.custom_command.empty()) {
        process_manager_.AppendLog("[" + t + "] [Manual Override] Custom command line active; launcher environment overrides bypassed.");
    } else {
        const ActiveResolutionInfo res = GetActiveResolutionInfo();
        const bool is_native_render = (res.effective_render_w == res.effective_output_w && res.effective_render_h == res.effective_output_h);
        const std::string aa_tag = " [" + GetUpscalerPipelineLabel(is_native_render, false) + "]";
        process_manager_.AppendLog(
            "[" + t + "] [Display] Render " + std::to_string(res.effective_render_w) + "x" + std::to_string(res.effective_render_h) +
            " -> Output " + std::to_string(res.effective_output_w) + "x" + std::to_string(res.effective_output_h) +
            (res.is_neo ? " (PS4 Pro / Neo)" : "") +
            aa_tag
        );
        if (res.patch_fallback) {
            process_manager_.AppendLog("[" + t + "] [Launcher Warning] Display fallback active (" + res.fallback_reason + ") - game will run at 1920x1080.");
        }
        std::string fps_warn;
        if (HasFpsPatchFallback(&fps_warn)) {
            process_manager_.AppendLog("[" + t + "] [Launcher Warning] " + fps_warn);
        }
        std::string aa_warn;
        if (HasAaModePatchFallback(&aa_warn)) {
            process_manager_.AppendLog("[" + t + "] [Launcher Warning] " + aa_warn);
        }
        process_manager_.AppendLog("[" + t + "] [Memory] Auto budget: " + std::to_string(config_.graphics.direct_memory_gb) + " GiB" +
                                   (config_.graphics.unlock_alloc_limits ? " (Allocation limits unlocked)" : " (Standard PS4 caps)"));
    }

    if (!process_manager_.Launch(config_, app_dir_, &err)) {
        process_manager_.AppendLog("[" + t + "] [Launcher Launch Error] " + err);
        return false;
    }

    if (config_.graphics.rebuild_shader_cache_once) {
        config_.graphics.rebuild_shader_cache_once = false;
        UpdateManualCommandFromConfig();
    }
    game_launched_in_session_ = true;
    stopped_by_user_ = false;
    exit_error_kind_ = ExitErrorKind::None;
    exit_error_modal_pending_ = false;
    exit_error_modal_opened_ = false;
    exit_error_detail_.clear();
    process_manager_.AppendLog("[" + t + "] Process spawned successfully. Game running in background.");
    return true;
}

void LauncherUI::HandleGameExitIfNeeded() {
    if (!game_launched_in_session_) {
        return;
    }
    if (process_manager_.IsRunning()) {
        return;
    }
    game_launched_in_session_ = false;
    if (stopped_by_user_) {
        stopped_by_user_ = false;
        return;
    }
    const int code = process_manager_.GetLastExitCode();
    if (code == 24) {
        exit_error_kind_ = ExitErrorKind::UnsupportedCpu;
        exit_error_detail_.clear();
        process_manager_.LockLogs([&](const std::vector<std::string>& logs) {
            for (auto it = logs.rbegin(); it != logs.rend(); ++it) {
                if (it->find("ERROR: this CPU lacks ") != std::string::npos) {
                    exit_error_detail_ = *it;
                    break;
                }
            }
        });
        exit_error_modal_pending_ = true;
        exit_error_modal_opened_ = false;
    } else if (code == 20) {
        exit_error_kind_ = ExitErrorKind::UnsupportedBuild;
        exit_error_detail_.clear();
        process_manager_.LockLogs([&](const std::vector<std::string>& logs) {
            for (auto it = logs.rbegin(); it != logs.rend(); ++it) {
                if (it->find("STOP: first unsupported PS4 import:") != std::string::npos ||
                    it->find("Import:") != std::string::npos) {
                    exit_error_detail_ = *it;
                    break;
                }
            }
        });
        exit_error_modal_pending_ = true;
        exit_error_modal_opened_ = false;
    }
}

bool LauncherUI::ShouldCloseAfterGameExit() {
    if (!game_launched_in_session_) {
        return false;
    }
    if (process_manager_.IsRunning()) {
        return false;
    }
    HandleGameExitIfNeeded();
    if (exit_error_modal_pending_) {
        return false;
    }
    return config_.launcher.close_on_game_exit || force_close_on_exit_;
}

// =============================================================================
// Patch Engine Helpers (Shared across Settings, Presets & Patches tabs)
// =============================================================================

bool LauncherUI::IsSettingActive(const std::string& key) const {
    if (key.size() > 5 && key.substr(key.size() - 5) == ".toml") {
        return active_patch_filenames_.count(key) > 0;
    }
    if (key == "neo_mode" || key == "1440p_neo") return config_.graphics.resolution_mode == "1440p_neo";
    if (key == "disable_vblank" || key == "vblank_disabled") return config_.graphics.disable_vblank;
    if (key == "unlock_alloc_limits" || key == "unlock_memory") return config_.graphics.unlock_alloc_limits;
    if (key == "1080p") return config_.graphics.resolution_mode == "1080p";
    if (key == "900p") return config_.graphics.resolution_mode == "900p";
    if (key == "720p") return config_.graphics.resolution_mode == "720p";
    if (key == "480p") return config_.graphics.resolution_mode == "480p";
    if (key == "240p") return config_.graphics.resolution_mode == "240p";
    if (key == "force_60fps") return config_.graphics.force_60fps;
    if (key == "motion_blur") return config_.graphics.motion_blur;
    if (key == "disable_bloom") return config_.graphics.disable_bloom;
    if (key == "cap_texture_streaming") return config_.graphics.cap_texture_streaming;
    if (key == "fullscreen") return config_.graphics.fullscreen;
    if (key == "occlude_all") return config_.experimental.occlude_all;
    if (key == "red_zone") return config_.experimental.red_zone_mode != "off";
    if (key == "sync_readbacks") return config_.experimental.sync_readbacks;
    if (key == "vk_backend") return config_.graphics.vk_backend;
    if (key == "cp_async") return config_.graphics.cp_async;
    return false;
}

std::string LauncherUI::GetSettingDisplayName(const std::string& key) const {
    if (key.size() > 5 && key.substr(key.size() - 5) == ".toml") {
        for (const auto& p : loaded_patches_) {
            if (p.filename == key) return p.title;
        }
        return key;
    }
    if (key == "neo_mode" || key == "1440p_neo") return "4K Pro (Neo) Mode";
    if (key == "disable_vblank" || key == "vblank_disabled") return "High-Refresh Pacing";
    if (key == "unlock_alloc_limits" || key == "unlock_memory") return "Expanded Memory (Auto)";
    if (key == "1080p") return "1080p Render Mode";
    if (key == "900p") return "900p Render Scale";
    if (key == "720p") return "720p Render Scale";
    if (key == "480p") return "480p Render Scale";
    if (key == "240p") return "240p Render Scale";
    if (key == "force_60fps") return "60 FPS Mode";
    if (key == "motion_blur") return "Motion Blur";
    if (key == "disable_bloom") return "Disable Bloom";
    if (key == "cap_texture_streaming") return "Low VRAM Texture Limit";
    if (key == "fullscreen") return "Fullscreen Mode";
    if (key == "occlude_all") return "Disable Occlusion Queries";
    if (key == "red_zone") return "Intel Red Zone Protection";
    if (key == "sync_readbacks") return "Safe Sync Readbacks";
    if (key == "vk_backend") return "Multithreaded GPU Worker";
    if (key == "cp_async") return "Async Cache Worker";
    return key;
}

void LauncherUI::RefreshPatchLocks() {
    for (auto& patch : loaded_patches_) {
        patch.is_locked = false;
        patch.lock_reason.clear();

        for (const auto& req : patch.requires_settings) {
            // Allocation limits are now managed automatically whenever a resolution/aspect patch is enabled.
            if (req == "unlock_alloc_limits" || req == "unlock_memory") {
                continue;
            }
            if (!IsSettingActive(req)) {
                patch.is_locked = true;
                patch.lock_reason = "Requires: " + GetSettingDisplayName(req);
                break;
            }
        }
        if (!patch.is_locked) {
            for (const auto& inc : patch.incompatible_settings) {
                if (IsSettingActive(inc)) {
                    patch.is_locked = true;
                    patch.lock_reason = "Conflicts with: " + GetSettingDisplayName(inc);
                    break;
                }
            }
        }
    }
}

void LauncherUI::SaveActivePatches() {
    RefreshPatchLocks();

    std::filesystem::path patches_dir = app_dir_ / "patches";
    std::error_code ec;
    std::filesystem::create_directories(patches_dir, ec);
    std::filesystem::path active_file = patches_dir / "active.txt";

    std::ofstream af(active_file);
    if (!af.is_open()) return;

    af << "# ReCasted active patches list\n";
    af << "# Managed automatically by ReCasted Launcher\n";
    for (const auto& name : active_patch_filenames_) {
        bool exists = false;
        bool locked = false;
        for (const auto& patch : loaded_patches_) {
            if (patch.filename == name) {
                exists = true;
                locked = patch.is_locked;
                break;
            }
        }
        if (exists && !locked) {
            af << name << "\n";
        }
    }
}

static bool UpdateTomlParamValueInPlace(const std::filesystem::path& file_path,
                                        const std::string& param_name,
                                        const std::string& type,
                                        const std::string& new_val) {
    std::ifstream ifs(file_path, std::ios::binary);
    if (!ifs.is_open()) return false;

    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    ifs.close();

    std::string formatted_val;
    if (type == "int") {
        formatted_val = std::to_string(std::stoi(new_val));
    } else if (type == "float") {
        formatted_val = new_val;
    } else {
        std::string escaped;
        escaped.reserve(new_val.size() + 4);
        for (char c : new_val) {
            if (c == '\\' || c == '"') escaped.push_back('\\');
            escaped.push_back(c);
        }
        formatted_val = "\"" + escaped + "\"";
    }

    const std::string target_section = "[param." + param_name + "]";
    std::vector<std::string> lines;
    std::string line_ending = "\n";
    if (content.find("\r\n") != std::string::npos) line_ending = "\r\n";

    std::istringstream iss(content);
    std::string line;
    bool in_target = false;
    bool replaced = false;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();

        size_t first = line.find_first_not_of(" \t");
        std::string trimmed = (first == std::string::npos) ? "" : line.substr(first);
        if (!trimmed.empty() && trimmed.front() == '[') {
            in_target = (trimmed == target_section);
        } else if (in_target && !replaced) {
            if (trimmed.rfind("value", 0) == 0) {
                size_t after_key = trimmed.find_first_not_of(" \t", 5);
                if (after_key != std::string::npos && trimmed[after_key] == '=') {
                    size_t eq_pos = line.find('=');
                    std::string comment_suffix;
                    bool in_str = false;
                    char quote = '\0';
                    for (size_t i = eq_pos + 1; i < line.size(); ++i) {
                        char c = line[i];
                        if (in_str) {
                            if (c == '\\' && quote == '"' && i + 1 < line.size()) {
                                ++i;
                            } else if (c == quote) {
                                in_str = false;
                            }
                        } else {
                            if (c == '"' || c == '\'') {
                                in_str = true;
                                quote = c;
                            } else if (c == '#') {
                                comment_suffix = " " + line.substr(i);
                                break;
                            }
                        }
                    }
                    line = line.substr(0, eq_pos + 1) + " " + formatted_val + comment_suffix;
                    replaced = true;
                }
            }
        }
        lines.push_back(std::move(line));
    }

    if (!replaced) return false;

    std::ofstream ofs(file_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    for (size_t i = 0; i < lines.size(); ++i) {
        ofs << lines[i];
        if (i + 1 < lines.size() || (!content.empty() && content.back() == '\n')) {
            ofs << line_ending;
        }
    }
    return true;
}

void LauncherUI::UpdatePatchParamInFile(const std::filesystem::path& file_path,
                                        const std::string& param_name,
                                        const std::string& new_val) {
    try {
        auto tbl = toml::parse_file(file_path.string());
        if (auto params = tbl["param"].as_table()) {
            if (auto p = (*params)[param_name].as_table()) {
                std::string type = (*p)["type"].value_or("int");
                if (UpdateTomlParamValueInPlace(file_path, param_name, type, new_val)) {
                    return;
                }
                if (type == "int") {
                    (*p).insert_or_assign("value", std::stoi(new_val));
                } else if (type == "float") {
                    (*p).insert_or_assign("value", std::stod(new_val));
                } else {
                    (*p).insert_or_assign("value", new_val);
                }
                std::ofstream ofs(file_path);
                if (ofs.is_open()) {
                    ofs << tbl << "\n";
                }
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "[Launcher] Failed to update param in " << file_path << ": " << e.what() << "\n";
    }
}

void LauncherUI::RefreshPatches() {
    loaded_patches_.clear();
    active_patch_filenames_.clear();

    std::filesystem::path patches_dir = app_dir_ / "patches";
    if (!std::filesystem::exists(patches_dir)) {
        std::error_code ec;
        std::filesystem::create_directories(patches_dir, ec);
        return;
    }

    std::filesystem::path active_file = patches_dir / "active.txt";
    if (std::filesystem::exists(active_file)) {
        std::ifstream af(active_file);
        std::string line;
        while (std::getline(af, line)) {
            size_t first = line.find_first_not_of(" \t\r\n");
            if (first == std::string::npos) continue;
            size_t last = line.find_last_not_of(" \t\r\n");
            std::string name = line.substr(first, last - first + 1);
            if (!name.empty() && name[0] != '#' && name[0] != ';') {
                if (!name.ends_with(".toml")) name += ".toml";
                active_patch_filenames_.insert(name);
            }
        }
    }

    std::vector<std::filesystem::path> toml_files;
    for (const auto& entry : std::filesystem::directory_iterator(patches_dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".toml") {
            toml_files.push_back(entry.path());
        }
    }
    std::sort(toml_files.begin(), toml_files.end());

    for (const auto& file_path : toml_files) {
        try {
            auto tbl = toml::parse_file(file_path.string());
            PatchCardInfo patch;
            patch.file_path = file_path;
            patch.filename = file_path.filename().string();
            patch.title = file_path.stem().string();

            if (auto meta = tbl["meta"].as_table()) {
                if (auto t = (*meta)["title"].value<std::string>()) patch.title = *t;
                if (auto a = (*meta)["author"].value<std::string>()) patch.author = *a;
                if (auto v = (*meta)["version"].value<std::string>()) patch.version = *v;
                if (auto d = (*meta)["description"].value<std::string>()) patch.description = *d;
                else if (auto n = (*meta)["note"].value<std::string>()) patch.description = *n;

                if (auto req_arr = (*meta)["requires"].as_array()) {
                    for (const auto& r : *req_arr) {
                        if (auto str = r.value<std::string>()) patch.requires_settings.push_back(*str);
                    }
                } else if (auto req_str = (*meta)["requires"].value<std::string>()) {
                    patch.requires_settings.push_back(*req_str);
                } else if (auto req_str2 = (*meta)["require"].value<std::string>()) {
                    patch.requires_settings.push_back(*req_str2);
                }

                if (auto inc_arr = (*meta)["incompatible"].as_array()) {
                    for (const auto& r : *inc_arr) {
                        if (auto str = r.value<std::string>()) patch.incompatible_settings.push_back(*str);
                    }
                } else if (auto inc_str = (*meta)["incompatible"].value<std::string>()) {
                    patch.incompatible_settings.push_back(*inc_str);
                } else if (auto conf_str = (*meta)["conflict"].value<std::string>()) {
                    patch.incompatible_settings.push_back(*conf_str);
                }
            }

            if (auto params = tbl["param"].as_table()) {
                for (const auto& [param_key, param_node] : *params) {
                    if (auto p_tbl = param_node.as_table()) {
                        PatchParam param;
                        param.name = std::string(param_key.str());
                        param.label = (*p_tbl)["label"].value_or((*p_tbl)["name"].value_or(param.name));
                        param.type = (*p_tbl)["type"].value_or("int");

                        param.int_min = static_cast<int>((*p_tbl)["min"].value_or(0));
                        param.int_max = static_cast<int>((*p_tbl)["max"].value_or(240));
                        param.int_step = static_cast<int>((*p_tbl)["step"].value_or(1));

                        param.float_min = static_cast<float>((*p_tbl)["min"].value_or(0.0));
                        param.float_max = static_cast<float>((*p_tbl)["max"].value_or(10.0));
                        param.float_step = static_cast<float>((*p_tbl)["step"].value_or(0.1));

                        if (param.type == "preset") {
                            param.current_value = (*p_tbl)["value"].value_or((*p_tbl)["default"].value_or(""));
                            if (auto opts = (*p_tbl)["options"].as_table()) {
                                for (const auto& [opt_k, opt_node] : *opts) {
                                    std::string ok = std::string(opt_k.str());
                                    param.option_keys.push_back(ok);
                                    PatchParamOption opt;
                                    if (auto o_tbl = opt_node.as_table()) {
                                        opt.label = (*o_tbl)["label"].value_or(ok);
                                        if (auto consts = (*o_tbl)["constants"].as_table()) {
                                            for (const auto& [ck, cv] : *consts) {
                                                std::ostringstream oss;
                                                if (cv.is_integer()) oss << cv.as_integer()->get();
                                                else if (cv.is_floating_point()) oss << cv.as_floating_point()->get();
                                                else if (cv.is_string()) oss << cv.as_string()->get();
                                                opt.constants[std::string(ck.str())] = oss.str();
                                            }
                                        }
                                    } else {
                                        opt.label = ok;
                                    }
                                    param.options[ok] = opt;
                                }
                            }
                        } else {
                            std::ostringstream oss;
                            if (auto v = (*p_tbl)["value"].node()) {
                                if (v->is_integer()) oss << v->as_integer()->get();
                                else if (v->is_floating_point()) oss << v->as_floating_point()->get();
                                else if (v->is_string()) oss << v->as_string()->get();
                            } else if (auto d = (*p_tbl)["default"].node()) {
                                if (d->is_integer()) oss << d->as_integer()->get();
                                else if (d->is_floating_point()) oss << d->as_floating_point()->get();
                                else if (d->is_string()) oss << d->as_string()->get();
                            }
                            param.current_value = oss.str();
                        }
                        patch.params.push_back(param);
                    }
                }
            }

            patch.is_active = (active_patch_filenames_.count(patch.filename) > 0);
            loaded_patches_.push_back(patch);
        } catch (const std::exception& e) {
            std::cerr << "[Launcher] Error parsing patch " << file_path << ": " << e.what() << "\n";
        }
    }
}

} // namespace rc
