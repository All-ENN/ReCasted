#include "ui.h"
#include "ui_theme.h"
#include "../tools/rc_prepare/rc_prepare.h"
#include <imgui_internal.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_dialog.h>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>
#include <atomic>
#include <iostream>
#include <iomanip>
#include <chrono>
#include <algorithm>
#include <cctype>
#include <set>
#include <toml++/toml.hpp>

namespace rc {

static float s_ui_scale = 1.0f;

static std::string FormatTrophyTimestamp(int64_t ts) {
    if (ts <= 0) return "";
    std::time_t t = static_cast<std::time_t>(ts);
    std::tm tm_buf{};
#if defined(_WIN32)
    localtime_s(&tm_buf, &t);
#else
    localtime_r(&t, &tm_buf);
#endif
    char buf[64];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm_buf);
    return std::string(buf);
}

static bool CaseInsensitiveFind(std::string_view haystack, std::string_view needle) {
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

static ImU32 GetTrophyGradeColor(char grade) {
    switch (grade) {
        case 'P': return IM_COL32(108, 226, 255, 255); // Platinum #6ce2ff
        case 'G': return IM_COL32(255, 215, 0, 255);   // Gold #ffd700
        case 'S': return IM_COL32(192, 192, 192, 255); // Silver #c0c0c0
        case 'B': return IM_COL32(205, 127, 50, 255);  // Bronze #cd7f32
        default:  return IM_COL32(180, 180, 180, 255);
    }
}

static const char* GetTrophyGradeName(char grade) {
    switch (grade) {
        case 'P': return "PLATINUM";
        case 'G': return "GOLD";
        case 'S': return "SILVER";
        case 'B': return "BRONZE";
        default:  return "TROPHY";
    }
}

static std::string GetCurrentTimeString() {
    auto now = std::chrono::system_clock::now();
    auto in_time_t = std::chrono::system_clock::to_time_t(now);
    std::stringstream ss;
    ss << std::put_time(std::localtime(&in_time_t), "%H:%M:%S");
    return ss.str();
}

static void SDLCALL OnFolderDialogCallback(void* userdata, const char* const* filelist, int filter) {
    (void)filter;
    if (!filelist || !*filelist) return;
    LauncherUI* ui = static_cast<LauncherUI*>(userdata);
    if (ui && *filelist) {
        ui->QueueNewGamePath(*filelist);
    }
}

static void SDLCALL OnFileDialogCallback(void* userdata, const char* const* filelist, int filter) {
    (void)filter;
    if (!filelist || !*filelist) return;
    LauncherUI* ui = static_cast<LauncherUI*>(userdata);
    if (ui && *filelist) {
        std::filesystem::path p(*filelist);
        if (p.filename() == "eboot.bin" || p.filename() == "gamecore.so" || p.filename() == "pkg_settings.set" || p.filename() == "commandline.txt") {
            ui->QueueNewGamePath(p.parent_path().string());
        } else if (std::filesystem::is_directory(p)) {
            ui->QueueNewGamePath(p.string());
        } else {
            ui->QueueNewGamePath(p.parent_path().string());
        }
    }
}

struct LanguageEntry {
    int id;
    const char* label;      // Full display label for settings dropdown
    const char* short_name; // Short name for footer
    const char* name;       // Name for table
};

static const LanguageEntry kLanguages[] = {
    { 1,  "1 - English (United States)",     "English (US)",    "English (US) (1)" },
    { 2,  "2 - French (Fran\xC3\xA7\x61is)",  "French",          "French (2)" },
    { 3,  "3 - Spanish (Espa\xC3\xB1ol)",    "Spanish",         "Spanish (3)" },
    { 4,  "4 - German (Deutsch)",           "German",          "German (4)" },
    { 5,  "5 - Italian (Italiano)",         "Italian",         "Italian (5)" },
    { 6,  "6 - Dutch (Nederlands)",         "Dutch",           "Dutch (6)" },
    { 7,  "7 - Portuguese (Portugu\xC3\xAA\x73)", "Portuguese", "Portuguese (7)" },
    { 8,  "8 - Russian (\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9)", "Russian", "Russian (8)" },
    { 12, "12 - Finnish (Suomi)",           "Finnish",         "Finnish (12)" },
    { 13, "13 - Swedish (Svenska)",         "Swedish",         "Swedish (13)" },
    { 14, "14 - Danish (Dansk)",           "Danish",          "Danish (14)" },
    { 15, "15 - Norwegian (Norsk)",         "Norwegian",       "Norwegian (15)" },
    { 16, "16 - Polish (Polski)",           "Polish",          "Polish (16)" },
    { 17, "17 - Portuguese (Brazil)",       "Portuguese (BR)", "Portuguese (Brazil) (17)" },
    { 18, "18 - English (United Kingdom)",  "English (UK)",    "English (UK) (18)" },
    { 19, "19 - Turkish (T\xC3\xBCrk\xC3\xA7\x65)", "Turkish",    "Turkish (19)" },
    { 20, "20 - Spanish (Latin America)",   "Spanish (LA)",    "Spanish (Latin America) (20)" },
    { 21, "21 - Arabic",                    "Arabic",          "Arabic (21)" },
    { 22, "22 - French (Canada)",           "French (CA)",     "French (Canada) (22)" }
};
static const int kLanguageCount = sizeof(kLanguages) / sizeof(kLanguages[0]);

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

    // Initialize string buffers
    std::strncpy(game_path_buf_, config_.game_path.c_str(), sizeof(game_path_buf_) - 1);
    game_path_buf_[sizeof(game_path_buf_) - 1] = '\0';

    if (config_.manual_override.enabled && !config_.manual_override.custom_command.empty()) {
        std::strncpy(manual_command_buf_, config_.manual_override.custom_command.c_str(), sizeof(manual_command_buf_) - 1);
    } else {
#if defined(_WIN32)
        bool is_win = true;
#else
        bool is_win = false;
#endif
        std::string cmd = ProcessManager::GenerateCommandLine(config_, is_win);
        std::strncpy(manual_command_buf_, cmd.c_str(), sizeof(manual_command_buf_) - 1);
    }
    manual_command_buf_[sizeof(manual_command_buf_) - 1] = '\0';

    RefreshTrophies();
    RefreshPatches();

    // Initial diagnostic boot logs matching web prototype app.js
    std::string t = GetCurrentTimeString();
    process_manager_.AppendLog("[" + t + "] ReCasted Launcher initialized.");
    if (ShouldShowIntelWarning()) {
        process_manager_.AppendLog("[" + t + "] [Hardware] Intel CPU on Windows detected (11th+ Gen may require Red Zone AOT Protection if crashing).");
    }

    auto info = CheckGameIntegrity(config_.game_path);
    if (info.has_core) {
        process_manager_.AppendLog("[" + t + "] Checking " + config_.game_path + ": gamecore.so detected (ELF linked).");
    } else if (info.has_eboot) {
        process_manager_.AppendLog("[" + t + "] Checking " + config_.game_path + ": eboot.bin detected. Preparation required in Game Setup.");
    } else {
        process_manager_.AppendLog("[" + t + "] Warning: Game files not found in " + config_.game_path + ". Use 'Game Setup' tab to locate game.");
    }

    process_manager_.AppendLog("[" + t + "] Platform: Linux / Windows x86-64 (Vulkan GPU translation).");
    const std::string active_preset = config_.DetectMatchingPreset();
    std::string preset_desc = "Custom configuration";
    if (active_preset == "neo_60") preset_desc = "Neo 60 fps (1440p -> 4K Reconstructed, RC_NEO_MODE=1)";
    else if (active_preset == "1080p_60") preset_desc = "1080p 60 FPS (Native 1080p, Forced 60 FPS)";
    else if (active_preset == "1080p_30") preset_desc = "Original 1080p 30 FPS (PS4 Base experience)";
    else if (active_preset == "deck_720") preset_desc = "Steam Deck 720p (30 FPS, Blur=off, Bloom=off)";
    process_manager_.AppendLog("[" + t + "] Active profile: " + preset_desc + ".");
}

LauncherUI::~LauncherUI() {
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

static std::string ReadSmallTextFile(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::in | std::ios::binary);
    if (!f.is_open()) return "";
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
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
    const std::filesystem::path resolved = path.is_absolute() ? path : (app_dir_ / path);
    static std::string s_cached_integrity_key;
    static auto s_last_integrity_scan = std::chrono::steady_clock::time_point::min();
    static GameIntegrityInfo s_cached_integrity;
    const auto now_scan = std::chrono::steady_clock::now();
    if (!force_refresh && s_cached_integrity_key == resolved.string() &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now_scan - s_last_integrity_scan).count() < 1000) {
        return s_cached_integrity;
    }

    GameIntegrityInfo info;
    info.resolved_path = resolved;
    std::error_code ec;
    info.folder_exists = std::filesystem::exists(info.resolved_path, ec) && std::filesystem::is_directory(info.resolved_path, ec);

    if (info.folder_exists) {
        auto eboot_path = info.resolved_path / "eboot.bin";
        info.has_eboot = std::filesystem::exists(eboot_path, ec);
        if (info.has_eboot) info.eboot_size = std::filesystem::file_size(eboot_path, ec);

        // Core and content image are located in app_dir_ alongside launcher and runtime
        auto core_path = app_dir_ / "gamecore.so";
        if (!std::filesystem::exists(core_path, ec)) {
            core_path = app_dir_ / "out" / "rcps4-build" / "gamecore.so";
            if (!std::filesystem::exists(core_path, ec)) {
                core_path = info.resolved_path / "gamecore.so";
            }
        }
        info.has_core = std::filesystem::exists(core_path, ec);
        if (info.has_core) info.core_size = std::filesystem::file_size(core_path, ec);

        auto content_path = app_dir_ / "content.bin";
        if (!std::filesystem::exists(content_path, ec)) {
            content_path = app_dir_ / "out" / "rcps4-build" / "content.bin";
            if (!std::filesystem::exists(content_path, ec)) {
                content_path = info.resolved_path / "content.bin";
            }
        }
        info.has_content = std::filesystem::exists(content_path, ec);
        if (info.has_content) info.content_size = std::filesystem::file_size(content_path, ec);

        info.has_asset_archive = std::filesystem::exists(info.resolved_path / "asset_archive", ec);
        info.has_pkg_settings = std::filesystem::exists(info.resolved_path / "pkg_settings.set", ec);
        info.has_commandline = std::filesystem::exists(info.resolved_path / "commandline.txt", ec);
    }

    // Trophy icons check (cached for 1 second to avoid stat storms every frame)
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

    s_cached_integrity_key = resolved.string();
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
        if (p.filename() == "eboot.bin" || p.filename() == "gamecore.so" || p.filename() == "pkg_settings.set" || p.filename() == "commandline.txt") {
            QueueNewGamePath(p.parent_path().string());
        } else {
            QueueNewGamePath(p.parent_path().string());
        }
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
    UpdateManualCommandFromConfig();
    SaveConfig();
    RefreshTrophies();

    std::string t = GetCurrentTimeString();
    process_manager_.AppendLog("[" + t + "] [Launcher] Selected game folder: " + path);

    auto info = CheckGameIntegrity(path, true);
    if (info.has_core) {
        process_manager_.AppendLog("[" + t + "] [Launcher] Verified: gamecore.so is present (" + std::to_string(info.core_size / (1024 * 1024)) + " MB) - ready to play!");
    } else if (info.has_eboot) {
        process_manager_.AppendLog("[" + t + "] [Launcher] Detected eboot.bin (" + std::to_string(info.eboot_size / (1024 * 1024)) + " MB). Native image preparation required.");
    } else {
        process_manager_.AppendLog("[" + t + "] [Launcher Warning] Neither gamecore.so nor eboot.bin found in '" + info.resolved_path.string() + "'.");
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

// =============================================================================
// Helper: Section Panel (matching .section-panel and .section-title from style.css)
// =============================================================================
static void BeginSectionPanel(const char* id, const char* title, const char* desc = nullptr, float custom_height = 0.0f, ImGuiWindowFlags extra_flags = 0) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgCard());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f * s_ui_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f * s_ui_scale, 12.0f * s_ui_scale));

    ImGuiChildFlags child_flags = ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding;
    ImGuiWindowFlags flags = extra_flags | ImGuiWindowFlags_NoScrollbar;
    if (custom_height <= 0.0f) {
        child_flags |= ImGuiChildFlags_AutoResizeY;
    }
    ImGui::BeginChild(id, ImVec2(0.0f, custom_height > 0.0f ? custom_height : 0.0f), child_flags, flags);

    if (title) {
        ImGui::PushFont(LauncherFonts::Regular);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
        ImGui::TextUnformatted(title);
        ImGui::PopStyleColor();
        ImGui::PopFont();

        // CursorScreenPos.y is already ItemRectMax.y + ItemSpacing.y (12px), matching top WindowPadding.y (12px).
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 cur = ImGui::GetCursorScreenPos();
        float avail = ImGui::GetContentRegionAvail().x;
        dl->AddLine(cur, ImVec2(cur.x + avail, cur.y), IM_COL32(56, 56, 56, 255));
        ImGui::Dummy(ImVec2(0, 6 * s_ui_scale));
    }

    if (desc) {
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextWrapped("%s", desc);
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, 8 * s_ui_scale));
    }
}

static void EndSectionPanel() {
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

// =============================================================================
// Helper: Setting Label Group
// =============================================================================
static void DrawSettingLabel(const char* label, const char* subtext, float max_width = 0.0f) {
    ImGui::BeginGroup();
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
    ImGui::TextUnformatted(label);
    ImGui::PopStyleColor();

    if (subtext) {
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        if (max_width > 0.0f) {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + max_width);
            ImGui::TextWrapped("%s", subtext);
            ImGui::PopTextWrapPos();
        } else {
            ImGui::TextUnformatted(subtext);
        }
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();
    }
    ImGui::EndGroup();
}

// =============================================================================
// Helper: Setting Row with Dropdown Combobox
// =============================================================================
static void RenderSettingRowDropdown(const char* label, const char* subtext, const char* combo_id,
                                     int* current_idx, const char* const items[], int item_count, bool* out_changed) {
    float avail_w = ImGui::GetContentRegionAvail().x;
    bool side_by_side = (avail_w >= 440.0f * s_ui_scale);
    float combo_w = side_by_side ? std::min(260.0f * s_ui_scale, avail_w * 0.50f) : avail_w;
    float max_label_w = side_by_side ? (avail_w - combo_w - 12.0f * s_ui_scale) : avail_w;

    DrawSettingLabel(label, subtext, max_label_w);

    if (side_by_side) {
        float target_x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - combo_w;
        ImGui::SameLine();
        if (target_x > ImGui::GetCursorPosX()) {
            ImGui::SetCursorPosX(target_x);
        }
    } else {
        ImGui::Dummy(ImVec2(0, 3.0f * s_ui_scale));
    }

    ImGui::SetNextItemWidth(combo_w);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * s_ui_scale, 6.0f * s_ui_scale));
    if (ImGui::BeginCombo(combo_id, items[*current_idx])) {
        for (int i = 0; i < item_count; ++i) {
            bool is_selected = (*current_idx == i);
            if (ImGui::Selectable(items[i], is_selected)) {
                *current_idx = i;
                if (out_changed) *out_changed = true;
            }
            if (is_selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::PopStyleVar();
}

// =============================================================================
// Helper: Setting Row with Custom Sharp Checkbox (matching .checkbox-custom)
// =============================================================================
static void RenderSettingRowCheckbox(const char* label, const char* subtext, const char* chk_id,
                                     bool* v, const char* chk_label, bool* out_changed) {
    float avail_w = ImGui::GetContentRegionAvail().x;
    float box_sz = 24.0f * s_ui_scale;
    float chk_area_w = box_sz + (chk_label ? 130.0f * s_ui_scale : 0.0f);
    float max_label_w = avail_w - chk_area_w - 12.0f * s_ui_scale;
    if (max_label_w < 60.0f * s_ui_scale) max_label_w = 60.0f * s_ui_scale;

    DrawSettingLabel(label, subtext, max_label_w);

    float target_x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - chk_area_w;
    ImGui::SameLine();
    if (target_x > ImGui::GetCursorPosX()) {
        ImGui::SetCursorPosX(target_x);
    }

    ImVec2 cp = ImGui::GetCursorScreenPos();
    cp.y += 2.0f * s_ui_scale;
    ImGui::InvisibleButton(chk_id, ImVec2(chk_area_w, box_sz));
    bool hovered = ImGui::IsItemHovered();
    if (ImGui::IsItemClicked()) {
        *v = !(*v);
        if (out_changed) *out_changed = true;
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (*v) {
        dl->AddRectFilled(cp, ImVec2(cp.x + box_sz, cp.y + box_sz), IM_COL32(0, 210, 255, 255));
        dl->AddRect(cp, ImVec2(cp.x + box_sz, cp.y + box_sz), IM_COL32(0, 210, 255, 255));
        ImFont* font = LauncherFonts::Regular ? LauncherFonts::Regular : ImGui::GetFont();
        float font_sz = 16.0f * s_ui_scale;
        ImVec2 text_sz = font->CalcTextSizeA(font_sz, FLT_MAX, 0.0f, "X");
        float tx = cp.x + (box_sz - text_sz.x) * 0.5f;
        float ty = cp.y + (box_sz - text_sz.y) * 0.5f;
        dl->AddText(font, font_sz, ImVec2(tx, ty), IM_COL32(0, 0, 0, 255), "X");
    } else {
        dl->AddRectFilled(cp, ImVec2(cp.x + box_sz, cp.y + box_sz), IM_COL32(27, 27, 27, 255));
        dl->AddRect(cp, ImVec2(cp.x + box_sz, cp.y + box_sz), hovered ? IM_COL32(0, 210, 255, 255) : IM_COL32(78, 78, 78, 255));
    }

    if (chk_label) {
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        dl->AddText(ImVec2(cp.x + box_sz + 8.0f * s_ui_scale, cp.y + 4.0f * s_ui_scale), IM_COL32(160, 160, 160, 255), chk_label);
        if (LauncherFonts::Small) ImGui::PopFont();
    }
}

// =============================================================================
// Helper: Setting Row with Slider (Sensitivity slider + cyan multiplier)
// =============================================================================
static void RenderSettingRowSlider(const char* label, const char* subtext, const char* sld_id,
                                   float* v, float min_v, float max_v, bool* out_changed) {
    float avail_w = ImGui::GetContentRegionAvail().x;
    bool side_by_side = (avail_w >= 440.0f * s_ui_scale);
    float sld_box_w = side_by_side ? std::min(240.0f * s_ui_scale, avail_w * 0.48f) : avail_w;
    float max_label_w = side_by_side ? (avail_w - sld_box_w - 12.0f * s_ui_scale) : avail_w;

    DrawSettingLabel(label, subtext, max_label_w);

    if (side_by_side) {
        float target_x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - sld_box_w;
        ImGui::SameLine();
        if (target_x > ImGui::GetCursorPosX()) {
            ImGui::SetCursorPosX(target_x);
        }
    } else {
        ImGui::Dummy(ImVec2(0, 3.0f * s_ui_scale));
    }

    float value_text_w = 52.0f * s_ui_scale;
    ImGui::SetNextItemWidth(sld_box_w - value_text_w - 8.0f * s_ui_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * s_ui_scale, 6.0f * s_ui_scale));
    if (ImGui::SliderFloat(sld_id, v, min_v, max_v, "")) {
        if (out_changed) *out_changed = true;
    }
    ImGui::PopStyleVar();

    ImGui::SameLine(0, 8.0f * s_ui_scale);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
    if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
    ImGui::Text("%.2fx", *v);
    if (LauncherFonts::Regular) ImGui::PopFont();
    ImGui::PopStyleColor();
}

// =============================================================================
// Helper: Setting Row with Integer Slider (Volume slider + percentage unit)
// =============================================================================
static void RenderSettingRowIntSlider(const char* label, const char* subtext, const char* sld_id,
                                      int* v, int min_v, int max_v, const char* unit, bool* out_changed) {
    float avail_w = ImGui::GetContentRegionAvail().x;
    bool side_by_side = (avail_w >= 440.0f * s_ui_scale);
    float sld_box_w = side_by_side ? std::min(240.0f * s_ui_scale, avail_w * 0.48f) : avail_w;
    float max_label_w = side_by_side ? (avail_w - sld_box_w - 12.0f * s_ui_scale) : avail_w;

    DrawSettingLabel(label, subtext, max_label_w);

    if (side_by_side) {
        float target_x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - sld_box_w;
        ImGui::SameLine();
        if (target_x > ImGui::GetCursorPosX()) {
            ImGui::SetCursorPosX(target_x);
        }
    } else {
        ImGui::Dummy(ImVec2(0, 3.0f * s_ui_scale));
    }

    float value_text_w = 52.0f * s_ui_scale;
    ImGui::SetNextItemWidth(sld_box_w - value_text_w - 8.0f * s_ui_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * s_ui_scale, 6.0f * s_ui_scale));
    if (ImGui::SliderInt(sld_id, v, min_v, max_v, "")) {
        if (out_changed) *out_changed = true;
    }
    ImGui::PopStyleVar();

    ImGui::SameLine(0, 8.0f * s_ui_scale);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
    if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
    if (*v == 0 && unit && std::string(unit).find("FPS") != std::string::npos) {
        ImGui::TextUnformatted("Off");
    } else {
        ImGui::Text("%d%s", *v, unit ? unit : "");
    }
    if (LauncherFonts::Regular) ImGui::PopFont();
    ImGui::PopStyleColor();
}

// =============================================================================
// Helper: Setting Row with Resolution Pair Inputs ([ Width ] x [ Height ])
// =============================================================================
static void RenderSettingRowResolution(const char* label, const char* subtext,
                                       const char* id_w, const char* id_h,
                                       int* w, int* h, bool* out_changed) {
    float avail_w = ImGui::GetContentRegionAvail().x;
    float box_w = 80.0f * s_ui_scale;
    float sep_w = 16.0f * s_ui_scale;
    float total_w = box_w * 2.0f + sep_w + 16.0f * s_ui_scale;
    bool side_by_side = (avail_w >= 440.0f * s_ui_scale);
    float max_label_w = side_by_side ? (avail_w - total_w - 12.0f * s_ui_scale) : avail_w;

    DrawSettingLabel(label, subtext, max_label_w);

    if (side_by_side) {
        float target_x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - total_w;
        ImGui::SameLine();
        if (target_x > ImGui::GetCursorPosX()) {
            ImGui::SetCursorPosX(target_x);
        }
    } else {
        ImGui::Dummy(ImVec2(0, 3.0f * s_ui_scale));
    }

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * s_ui_scale, 6.0f * s_ui_scale));
    ImGui::SetNextItemWidth(box_w);
    if (ImGui::InputInt(id_w, w, 0, 0)) {
        if (*w < 0) *w = 0;
        if (out_changed) *out_changed = true;
    }

    ImGui::SameLine(0, 4.0f * s_ui_scale);
    ImGui::TextUnformatted("x");

    ImGui::SameLine(0, 4.0f * s_ui_scale);
    ImGui::SetNextItemWidth(box_w);
    if (ImGui::InputInt(id_h, h, 0, 0)) {
        if (*h < 0) *h = 0;
        if (out_changed) *out_changed = true;
    }
    ImGui::PopStyleVar();
}

// =============================================================================
// Helper: Key Badge (matching .key-badge from style.css: #1a1a1a bg, #4e4e4e border, cyan text)
// =============================================================================
static void DrawKeyBadge(const char* key) {
    if (!key || std::strcmp(key, "-") == 0) {
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextUnformatted("-");
        ImGui::PopStyleColor();
        return;
    }

    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImVec2 text_size = ImGui::CalcTextSize(key);
    ImVec2 badge_size(text_size.x + 16.0f * s_ui_scale, text_size.y + 6.0f * s_ui_scale);
    ImVec2 pos = ImGui::GetCursorScreenPos();
    pos.y += 1.0f * s_ui_scale;
    ImDrawList* draw_list = ImGui::GetWindowDrawList();

    draw_list->AddRectFilled(pos, ImVec2(pos.x + badge_size.x, pos.y + badge_size.y), IM_COL32(26, 26, 26, 255));
    draw_list->AddRect(pos, ImVec2(pos.x + badge_size.x, pos.y + badge_size.y), IM_COL32(78, 78, 78, 255));
    draw_list->AddText(ImVec2(pos.x + 8.0f * s_ui_scale, pos.y + 3.0f * s_ui_scale), IM_COL32(0, 210, 255, 255), key);

    ImGui::Dummy(badge_size);
    if (LauncherFonts::Small) ImGui::PopFont();
}

// =============================================================================
// Main Render Pass: 3-Tier Layout (Header 56px, Body, Footer 56px scaled)
// =============================================================================
void LauncherUI::Render() {
    s_ui_scale = scale_;
    ProcessPendingUpdates();
    SyncConfigFromGameFiles(false, true, true);

    if (auto_launch_pending_) {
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

    float header_height = 56.0f * scale_;
    float body_height = vp->WorkSize.y - header_height;
    float sidebar_width = 220.0f * scale_;
    float content_width = vp->WorkSize.x - sidebar_width;

    // 1. Top Header (Full width, 56px)
    ImGui::SetCursorPos(ImVec2(0.0f, 0.0f));
    RenderHeader(vp->WorkSize.x, header_height);

    // 2. Main Body: Sidebar (220px) + Content Area (Remaining width)
    ImGui::SetCursorPos(ImVec2(0.0f, header_height));
    RenderSidebar(sidebar_width, body_height);

    ImGui::SetCursorPos(ImVec2(sidebar_width, header_height));
    RenderContentArea(content_width, body_height);

    ImGui::PopStyleVar();
    ImGui::End();
}

// =============================================================================
// Header (Pure minimalist brand block: "ReCasted" in white, no subtitles)
// =============================================================================
void LauncherUI::RenderHeader(float width, float height) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f * scale_, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);

    ImGui::BeginChild("LauncherHeader", ImVec2(width, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);

    // Draw bottom border line
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 win_pos = ImGui::GetWindowPos();
    dl->AddLine(ImVec2(win_pos.x, win_pos.y + height - 1.0f), ImVec2(win_pos.x + width, win_pos.y + height - 1.0f), IM_COL32(56, 56, 56, 255));

    // Brand: "ReCasted" (28px title font, pure white, vertically centered)
    float title_y = (height - 28.0f * scale_) * 0.5f;
    ImGui::SetCursorPos(ImVec2(24.0f * scale_, title_y));

    if (LauncherFonts::Title) ImGui::PushFont(LauncherFonts::Title);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
    ImGui::TextUnformatted("ReCasted");
    ImGui::PopStyleColor();
    if (LauncherFonts::Title) ImGui::PopFont();

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

// =============================================================================
// Sidebar Navigation (matching .sidebar & .nav-tab-btn from style.css)
// =============================================================================
void LauncherUI::RenderSidebar(float width, float height) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 12.0f * scale_));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);

    ImGui::BeginChild("LauncherSidebar", ImVec2(width, height), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);

    // Draw right border line first so active tab connects seamlessly to content area
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 win_pos = ImGui::GetWindowPos();
    dl->AddLine(ImVec2(win_pos.x + width - 1.0f, win_pos.y), ImVec2(win_pos.x + width - 1.0f, win_pos.y + height), IM_COL32(56, 56, 56, 255));

    auto DrawNavTab = [this, width](const char* label, LauncherTab tab) {
        bool is_active = (current_tab_ == tab);
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImVec2 size(width, 50.0f * scale_);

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
            // Background matches content area #242424 and spans full width across right divider line
            draw_list->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), IM_COL32(36, 36, 36, 255));
            // 4px left cyan accent bar
            draw_list->AddRectFilled(p, ImVec2(p.x + 4.0f * scale_, p.y + size.y), IM_COL32(0, 210, 255, 255));
        } else if (hovered) {
            // Hover background #2b2b2b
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

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

// =============================================================================
// Content Area Container
// =============================================================================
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

    // Check if gamecore.so exists
    if (!game_info.has_core) {
        if (game_info.has_eboot) {
            process_manager_.AppendLog("[" + t + "] [WARNING] gamecore.so not found! Game must be prepared from eboot.bin first.");
            process_manager_.AppendLog("[" + t + "] Switching to 'Game Setup' tab. Click 'PREPARE GAME NOW' to build native image.");
            current_tab_ = LauncherTab::GameSetup;
        } else {
            process_manager_.AppendLog("[" + t + "] [ERROR] Game files not found in '" + config_.game_path + "'.");
            process_manager_.AppendLog("[" + t + "] Please select your game directory (CUSA01073 / CUSA01047) in the 'Game Setup' tab.");
            current_tab_ = LauncherTab::GameSetup;
        }
        return false;
    }

    SyncConfigFromGameFiles(false, false, true);
    SaveConfig();
    if (config_.graphics.use_binary_patches) {
        RefreshPatches();
        SaveActivePatches();
    }

    // Apply engine file modifications
    std::string err;
    if (!ApplyGameFilesPatch(true, &err)) {
        process_manager_.AppendLog("[" + t + "] [Launcher Warning] File patcher: " + err);
    } else {
        if (config_.graphics.force_60fps) {
            process_manager_.AppendLog("[" + t + "] [pkg_settings.set] Appending: Game.Force60FPS = true");
        }
        if (config_.graphics.motion_blur) {
            process_manager_.AppendLog("[" + t + "] [pkg_settings.set] Render block: MotionBlurEnable = true");
        } else {
            process_manager_.AppendLog("[" + t + "] [pkg_settings.set] Render block: MotionBlurEnable = false");
        }
        if (config_.graphics.unlock_alloc_limits) {
            process_manager_.AppendLog("[" + t + "] [pkg_settings.set] Allocation limits unlocked: XMemGpu=3072MB, SystemMemorySize=8192MB, EnforceLimits=false");
        } else {
            process_manager_.AppendLog("[" + t + "] [pkg_settings.set] Allocation limits standard: XMemGpu=1165MB, SystemMemorySize=4608MB, EnforceLimits=true");
        }
        if (config_.graphics.resolution_mode != "1080p" && config_.graphics.resolution_mode != "1440p_neo") {
            process_manager_.AppendLog("[" + t + "] [commandline.txt] Adding flag: -framebuffer " + config_.graphics.resolution_mode);
        }
        if (config_.graphics.disable_bloom) {
            process_manager_.AppendLog("[" + t + "] [commandline.txt] Adding flag: -no_bloom");
        }
        if (config_.graphics.cap_texture_streaming) {
            process_manager_.AppendLog("[" + t + "] [commandline.txt] Adding flag: -disable_texture_streaming");
        }
        if (config_.graphics.skip_intro) {
            process_manager_.AppendLog("[" + t + "] [commandline.txt] Skip Intro enabled: #-legal");
        }
    }

    if (config_.manual_override.enabled && !config_.manual_override.custom_command.empty()) {
        process_manager_.AppendLog("[" + t + "] [Manual Override] Custom command line active; launcher environment overrides bypassed.");
    } else {
        if (config_.graphics.resolution_mode == "1440p_neo") {
            process_manager_.AppendLog("[" + t + "] [Environment] RC_NEO_MODE=1 (PS4 Pro / Neo)");
        }
        process_manager_.AppendLog("[" + t + "] [Environment] RC_DMEM_MB=" + std::to_string(config_.graphics.direct_memory_gb * 1024) +
                                   " (" + std::to_string(config_.graphics.direct_memory_gb) + " GiB Direct Memory)");
        if (config_.graphics.present_mode == "Fifo") {
            process_manager_.AppendLog("[" + t + "] [Environment] RC_PRESENT_MODE=Fifo (Strict V-Sync)");
        }
        if (config_.graphics.fsr3) {
            process_manager_.AppendLog("[" + t + "] [Environment] RC_FSR3=1 (FidelityFX FSR 3.1.4, RCAS Sharpness=" +
                                       std::to_string(std::clamp(config_.graphics.fsr3_sharpness, 0, 100)) + "%)");
        }
        if (config_.experimental.occlude_all) {
            process_manager_.AppendLog("[" + t + "] [Environment] RC_OCCLUDE_ALL=1 (Freeze occlusion counter / no flare wall-bleed)");
        }
        if (config_.experimental.red_zone) {
            process_manager_.AppendLog("[" + t + "] [Environment] RC_RED_ZONE=1 (AOT Red Zone trampolines enabled for Intel 11th+ Gen)");
        }
        if (config_.experimental.sync_readbacks) {
            process_manager_.AppendLog("[" + t + "] [Environment] RC_READBACK_LINEAR_ASYNC=0 (Synchronous linear readbacks enabled)");
        }
        if (config_.graphics.vk_backend) {
            process_manager_.AppendLog("[" + t + "] [Environment] RC_VK_BACKEND=1 (Async Vulkan command worker enabled)");
        }
        if (config_.graphics.cp_async) {
            process_manager_.AppendLog("[" + t + "] [Environment] RC_CP_ASYNC=1 (Async CP-Cache worker enabled)");
        }
        if (!config_.graphics.precompile_shaders) {
            process_manager_.AppendLog("[" + t + "] [Environment] RC_PRECOMPILE=0 (Startup shader precompilation disabled)");
        } else if (config_.graphics.rebuild_shader_cache_once) {
            process_manager_.AppendLog("[" + t + "] [Environment] RC_PRECOMPILE_FORCE=1 (One-time shader cache rebuild queued)");
        }
        if (!config_.graphics.async_shaders) {
            process_manager_.AppendLog("[" + t + "] [Environment] RC_ASYNC_SHADERS=0 (Synchronous runtime shader compilation)");
        }
    }

    // Execute game binary
    if (!process_manager_.Launch(config_, app_dir_, &err)) {
        process_manager_.AppendLog("[" + t + "] [Launcher Launch Error] " + err);
        return false;
    } else {
        if (config_.graphics.rebuild_shader_cache_once) {
            config_.graphics.rebuild_shader_cache_once = false;
            UpdateManualCommandFromConfig();
        }
        game_launched_in_session_ = true;
        stopped_by_user_ = false;
        process_manager_.AppendLog("[" + t + "] Process spawned successfully.");
        process_manager_.AppendLog("[" + t + "] Game core running in background.");
        return true;
    }
}

bool LauncherUI::ShouldCloseAfterGameExit() {
    if (!game_launched_in_session_) {
        return false;
    }
    if (process_manager_.IsRunning()) {
        return false;
    }
    game_launched_in_session_ = false;
    if (stopped_by_user_) {
        stopped_by_user_ = false;
        return false;
    }
    return config_.launcher.close_on_game_exit || force_close_on_exit_;
}

// =============================================================================
// TAB 1: PLAY (Presets Cards, Launch Button, Console Output)
// =============================================================================
void LauncherUI::RenderPlayTab() {
    const std::string matched_preset = config_.DetectMatchingPreset();
    const bool is_custom_profile = matched_preset.empty();

    // 1. Presets Section Panel (Auto-sizes height)
    BeginSectionPanel("PlayPresetsPanel", nullptr, nullptr);

    // Custom header row with "PRESETS" on left and "CUSTOM" / preset indicator badge on right
    {
        if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
        ImGui::TextUnformatted("PRESETS");
        ImGui::PopStyleColor();
        if (LauncherFonts::Regular) ImGui::PopFont();

        ImGui::SameLine();
        const char* badge_txt = is_custom_profile ? "CUSTOM" : "PRESET ACTIVE";
        if (matched_preset == "neo_60") badge_txt = "NEO 60 FPS";
        else if (matched_preset == "1080p_60") badge_txt = "1080P 60 FPS";
        else if (matched_preset == "1080p_30") badge_txt = "1080P 30 FPS";
        else if (matched_preset == "deck_720") badge_txt = "DECK 720P";

        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImVec2 txt_sz = ImGui::CalcTextSize(badge_txt);
        float pad_x = 10.0f * scale_;
        float badge_w = txt_sz.x + pad_x * 2.0f;
        float badge_h = 22.0f * scale_;
        float avail_right = ImGui::GetContentRegionAvail().x;
        if (avail_right > badge_w) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail_right - badge_w);
        }

        ImVec2 bp = ImGui::GetCursorScreenPos();
        bp.y -= 1.0f * scale_;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (is_custom_profile) {
            dl->AddRectFilled(bp, ImVec2(bp.x + badge_w, bp.y + badge_h), IM_COL32(56, 36, 8, 255));
            dl->AddRect(bp, ImVec2(bp.x + badge_w, bp.y + badge_h), IM_COL32(255, 140, 0, 255));
            dl->AddText(ImVec2(bp.x + pad_x, bp.y + (badge_h - txt_sz.y) * 0.5f), IM_COL32(255, 175, 64, 255), badge_txt);
        } else {
            dl->AddRectFilled(bp, ImVec2(bp.x + badge_w, bp.y + badge_h), IM_COL32(22, 42, 48, 255));
            dl->AddRect(bp, ImVec2(bp.x + badge_w, bp.y + badge_h), IM_COL32(0, 210, 255, 180));
            dl->AddText(ImVec2(bp.x + pad_x, bp.y + (badge_h - txt_sz.y) * 0.5f), IM_COL32(0, 210, 255, 255), badge_txt);
        }
        ImGui::Dummy(ImVec2(badge_w, badge_h));
        if (is_custom_profile && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Graphics, Patches, or Manual Command settings differ from the quick presets (click any preset card to restore defaults)");
        }
        if (LauncherFonts::Small) ImGui::PopFont();

        ImVec2 cur = ImGui::GetCursorScreenPos();
        cur.y -= 4.0f * scale_;
        float avail = ImGui::GetContentRegionAvail().x;
        dl->AddLine(cur, ImVec2(cur.x + avail, cur.y), IM_COL32(56, 56, 56, 255));
        ImGui::Dummy(ImVec2(0, 4 * scale_));
    }

    float avail_w = ImGui::GetContentRegionAvail().x;
    float gap = 12.0f * scale_;
    float card_w = (avail_w - 3.0f * gap) / 4.0f;
    float card_h = 86.0f * scale_;

    auto DrawPresetCard = [this, &matched_preset](const char* id, const char* title, const char* desc, float w, float h) {
        bool is_active = (matched_preset == id);
        ImVec2 p = ImGui::GetCursorScreenPos();

        ImGui::InvisibleButton(id, ImVec2(w, h));
        bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemClicked()) {
            config_.ApplyPreset(id);
            ApplyGameFilesPatch(false);
            UpdateManualCommandFromConfig();
            SaveConfig();

            std::string t = GetCurrentTimeString();
            if (std::string(id) == "neo_60") {
                process_manager_.AppendLog("[" + t + "] Preset applied: Neo 60 FPS (PS4 Pro 1440p Native, Force60FPS=on, RC_NEO_MODE=1).");
            } else if (std::string(id) == "1080p_60") {
                process_manager_.AppendLog("[" + t + "] Preset applied: 1080p 60 FPS (Native 1080p, Force60FPS=on, Base PS4).");
            } else if (std::string(id) == "1080p_30") {
                process_manager_.AppendLog("[" + t + "] Preset applied: Original 1080p 30 FPS (PS4 Base experience).");
            } else if (std::string(id) == "deck_720") {
                process_manager_.AppendLog("[" + t + "] Preset applied: Steam Deck 720p 30 FPS (720p, 30 FPS, Blur=off, Bloom=off).");
            }
        }

        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImU32 bg_col = is_active ? IM_COL32(32, 39, 44, 255) : (hovered ? IM_COL32(38, 38, 38, 255) : IM_COL32(33, 33, 33, 255));
        ImU32 border_col = is_active ? IM_COL32(0, 210, 255, 255) : (hovered ? IM_COL32(78, 78, 78, 255) : IM_COL32(56, 56, 56, 255));

        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), bg_col);
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), border_col);

        // Title
        ImU32 title_col = is_active ? IM_COL32(0, 210, 255, 255) : IM_COL32(255, 255, 255, 255);
        if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
        dl->AddText(ImVec2(p.x + 14.0f * scale_, p.y + 12.0f * scale_), title_col, title);
        if (LauncherFonts::Regular) ImGui::PopFont();

        // Desc
        if (LauncherFonts::Small) {
            dl->AddText(LauncherFonts::Small, 14.0f * scale_, ImVec2(p.x + 14.0f * scale_, p.y + 36.0f * scale_), IM_COL32(160, 160, 160, 255), desc, nullptr, w - 24.0f * scale_);
        } else {
            dl->AddText(ImVec2(p.x + 14.0f * scale_, p.y + 36.0f * scale_), IM_COL32(160, 160, 160, 255), desc);
        }
    };

    DrawPresetCard("neo_60", "Neo 60 FPS", "1440p Native.\n60 FPS. Pro mode.", card_w, card_h);
    ImGui::SameLine(0, gap);
    DrawPresetCard("1080p_60", "1080p 60 FPS", "1080p Native.\n60 FPS. Base mode.", card_w, card_h);
    ImGui::SameLine(0, gap);
    DrawPresetCard("1080p_30", "1080p 30 FPS", "1080p Native.\n30 FPS. Original.", card_w, card_h);
    ImGui::SameLine(0, gap);
    DrawPresetCard("deck_720", "Deck 720p 30 FPS", "720p Window. 30 FPS.\nBlur & Bloom disabled.", card_w, card_h);

    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 8.0f * scale_));

    // Active Game Folder Quick Status Bar
    GameIntegrityInfo game_info = CheckGameIntegrity(config_.game_path);
    ImGui::BeginGroup();
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
    ImGui::TextUnformatted("Target Game: ");
    ImGui::SameLine(0, 0);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
    ImGui::TextUnformatted(config_.game_path.c_str());
    ImGui::PopStyleColor();

    ImGui::SameLine(0, 8.0f * scale_);
    if (game_info.has_core) {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorGreen());
        ImGui::TextUnformatted("[Ready: gamecore.so]");
        ImGui::PopStyleColor();
    } else if (game_info.has_eboot) {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorOrange());
        ImGui::TextUnformatted("[Needs Preparation: eboot.bin detected]");
        ImGui::PopStyleColor();
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorRed());
        ImGui::TextUnformatted("[Game folder missing or empty]");
        ImGui::PopStyleColor();
    }
    ImGui::PopStyleColor();

    ImGui::SameLine();
    float change_w = 120.0f * scale_;
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - change_w - 20.0f * scale_);
    if (ImGui::Button("Change Game...", ImVec2(change_w, 24.0f * scale_))) {
        current_tab_ = LauncherTab::GameSetup;
    }
    if (LauncherFonts::Small) ImGui::PopFont();
    ImGui::EndGroup();

    ImGui::Dummy(ImVec2(0, 8.0f * scale_));

    // 2. Big Action Button: LAUNCH GAME (Orange #ff8c00 with bold black text, height 54px)
    bool running = process_manager_.IsRunning();
    float action_w = ImGui::GetContentRegionAvail().x;
    ImVec2 action_sz(action_w, 54.0f * scale_);

    if (running) {
        ImGui::PushStyleColor(ImGuiCol_Button, UITheme::ColorRed());
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.42f, 0.38f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.85f, 0.20f, 0.20f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, UITheme::ColorRed());
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 255, 255, 255));

        if (LauncherFonts::Button) ImGui::PushFont(LauncherFonts::Button);
        if (ImGui::Button("STOP GAME", action_sz)) {
            stopped_by_user_ = true;
            process_manager_.Terminate();
        }
        if (LauncherFonts::Button) ImGui::PopFont();
        ImGui::PopStyleColor(5);
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, UITheme::ColorOrange());
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, UITheme::ColorOrangeHover());
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.88f, 0.48f, 0.00f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, UITheme::ColorOrange());
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(0, 0, 0, 255)); // Strict black bold text

        if (LauncherFonts::Button) ImGui::PushFont(LauncherFonts::Button);
        if (ImGui::Button("LAUNCH GAME", action_sz)) {
            LaunchGame();
        }
        if (LauncherFonts::Button) ImGui::PopFont();
        ImGui::PopStyleColor(5);
    }

    ImGui::Dummy(ImVec2(0, 10.0f * scale_));

    // 3. Console Log Panel (Fills remaining height)
    float log_h = ImGui::GetContentRegionAvail().y;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgCard());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f * scale_);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));

    ImGui::BeginChild("LogPanel", ImVec2(0.0f, log_h), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);

    // Header bar (height 34px, bg #212121)
    ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgCardSub());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * scale_, 0.0f));
    ImGui::BeginChild("LogHeader", ImVec2(0.0f, 34.0f * scale_), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);

    float hdr_y = (34.0f * scale_ - 20.0f * scale_) * 0.5f;
    ImGui::SetCursorPos(ImVec2(14.0f * scale_, hdr_y));
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
    ImGui::TextUnformatted("CONSOLE LOG");
    ImGui::PopStyleColor();

    // Copy and Clear buttons on right
    float btn_w = 60.0f * scale_;
    float btn_gap = 8.0f * scale_;
    ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - 2.0f * btn_w - btn_gap - 14.0f * scale_, (34.0f * scale_ - 24.0f * scale_) * 0.5f));
    if (ImGui::Button("Copy", ImVec2(btn_w, 24.0f * scale_))) {
        if (!flat_log_text_.empty()) {
            ImGui::SetClipboardText(flat_log_text_.c_str());
        }
    }
    ImGui::SameLine(0, btn_gap);
    if (ImGui::Button("Clear", ImVec2(btn_w, 24.0f * scale_))) {
        process_manager_.ClearLogs();
        flat_log_text_.clear();
        last_log_count_ = 0;
    }
    if (LauncherFonts::Small) ImGui::PopFont();

    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();

    // Sync log string
    process_manager_.LockLogs([&](const std::vector<std::string>& logs) {
        if (logs.size() != last_log_count_) {
            flat_log_text_.clear();
            for (const auto& l : logs) {
                flat_log_text_ += l;
                flat_log_text_ += '\n';
            }
            last_log_count_ = logs.size();
            should_scroll_bottom_ = true;
        }
    });

    // Native console text box: supports full click-and-drag mouse text selection,
    // word selection on double-click, line selection on triple-click, Ctrl+C to copy selection,
    // Ctrl+A to select all, and right-click context menu.
    ImGui::PushStyleColor(ImGuiCol_FrameBg, UITheme::BgConsole());
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
    ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, IM_COL32(0, 120, 215, 200));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14.0f, 8.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);

    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);

    ImGuiInputTextFlags input_flags = ImGuiInputTextFlags_ReadOnly;
    ImVec2 log_body_size = ImGui::GetContentRegionAvail();
    ImGui::InputTextMultiline("##ConsoleLogBuffer", (char*)flat_log_text_.c_str(), flat_log_text_.size() + 1,
                              log_body_size, input_flags);

    ImGuiID child_id = ImGui::GetID("##ConsoleLogBuffer");
    if (auto_scroll_log_ && should_scroll_bottom_ && ImGui::GetActiveID() != child_id) {
        ImGuiWindow* child_win = ImGui::FindWindowByID(child_id);
        if (child_win != nullptr) {
            child_win->Scroll.y = child_win->ScrollMax.y;
            should_scroll_bottom_ = false;
        }
    }

    if (LauncherFonts::Small) ImGui::PopFont();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(3);

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

// =============================================================================
// Helper: Intel CPU on Windows Warning Banner (Red frame at top of Settings)
// =============================================================================
static void RenderIntelWarningBanner() {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(32, 18, 18, 255));
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::ColorRed());
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.5f * s_ui_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * s_ui_scale, 12.0f * s_ui_scale));

    ImGuiChildFlags child_flags = ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY;
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar;

    ImGui::BeginChild("IntelWarningBanner", ImVec2(0.0f, 0.0f), child_flags, flags);

    if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorRed());
    ImGui::TextUnformatted("Intel CPU on Windows detected, please read the following information carefully:");
    ImGui::PopStyleColor();
    if (LauncherFonts::Regular) ImGui::PopFont();

    ImGui::Dummy(ImVec2(0, 4.0f * s_ui_scale));

    if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
    ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(235, 235, 235, 255));
    ImGui::TextWrapped("If you have an 11th Gen or newer CPU, the game may crash on start or show vertex explosions without Red Zone protection. If you encounter crashes on start, enable \"Red Zone AOT Protection\" in Experimental settings below. If you see exploding vertices or stretched geometry, check the CPU Skinning Red Zone Fix patches in the \"Patches\" tab (use Extended v2 as an alternative for broader coverage).");
    ImGui::PopStyleColor();
    if (LauncherFonts::Regular) ImGui::PopFont();

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);

    ImGui::Dummy(ImVec2(0, 10.0f * s_ui_scale));
}

// =============================================================================
// TAB 2: SETTINGS (Display, Graphics & Experimental)
// =============================================================================
void LauncherUI::RenderSettingsTab() {
    bool changed = false;

    if (ShouldShowIntelWarning()) {
        RenderIntelWarningBanner();
    }

    // 1. DISPLAY & WINDOW Panel
    BeginSectionPanel("DisplayPanel", "DISPLAY & WINDOW", nullptr);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("DisplayGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);

        // --- ROW 1 ---
        ImGui::TableNextRow(0, 0.0f);

        // Column 1: Fullscreen Mode
        ImGui::TableSetColumnIndex(0);
        RenderSettingRowCheckbox("Fullscreen Mode", "Sets RC_FULLSCREEN=1 environment variable",
                                 "##Fullscreen", &config_.graphics.fullscreen, nullptr, &changed);

        // Column 2: Disable VBLANK
        ImGui::TableSetColumnIndex(1);
        RenderSettingRowCheckbox("Disable VBLANK", "Sets RC_VBLANK_HZ=0. Eliminates 60 Hz pacing penalties (required for high FPS)",
                                 "##DisableVblank", &config_.graphics.disable_vblank, nullptr, &changed);

        // --- ROW 2 ---
        ImGui::TableNextRow(0, 0.0f);

        // Column 1: Window Dimensions
        ImGui::TableSetColumnIndex(0);
        RenderSettingRowResolution("Window Dimensions", "Desktop window size (RC_WINDOW_WIDTH x RC_WINDOW_HEIGHT)",
                                   "##WinW", "##WinH",
                                   &config_.graphics.window_width, &config_.graphics.window_height, &changed);

        // Column 2: Internal Render Resolution
        ImGui::TableSetColumnIndex(1);
        RenderSettingRowResolution("Internal Render Resolution", "Console output reported to game (RC_INTERNAL_WIDTH x RC_INTERNAL_HEIGHT)",
                                   "##IntW", "##IntH",
                                   &config_.graphics.internal_width, &config_.graphics.internal_height, &changed);

        // --- ROW 3 ---
        ImGui::TableNextRow(0, 0.0f);

        // Column 1: FPS Limit
        ImGui::TableSetColumnIndex(0);
        RenderSettingRowIntSlider("FPS Limit", "Frame rate limiter (RC_FPS_LIMIT). 0 = Uncapped",
                                  "##FpsLimit", &config_.graphics.fps_limit, 0, 240, " FPS", &changed);

        // Column 2: Present Mode
        ImGui::TableSetColumnIndex(1);
        const char* present_modes[] = {
            "Mailbox (Low-Latency V-Sync)",
            "Fifo (Strict V-Sync)"
        };
        const char* present_values[] = { "Mailbox", "Fifo" };
        int present_idx = (config_.graphics.present_mode == "Fifo") ? 1 : 0;
        bool present_changed = false;
        RenderSettingRowDropdown("Present Mode", "Vulkan swapchain presentation mode (RC_PRESENT_MODE)",
                                 "##PresentMode", &present_idx, present_modes, 2, &present_changed);
        if (present_changed) {
            config_.graphics.present_mode = present_values[present_idx];
            changed = true;
        }

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();

    ImGui::Dummy(ImVec2(0, 4.0f * scale_));

    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
    ImGui::TextUnformatted("NOTE: Engine Rendering & IGTI Scaling");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 2.0f * scale_));
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
    ImGui::TextWrapped(
        "- When Internal Render Resolution matches Resolution Mode, the engine uses native TAA.\n"
        "- If Internal Resolution is higher than Resolution Mode, Luna Engine engages IGTI (temporal injection) as an upscaler.\n"
        "- At any Internal Resolution above 1080p with Neo Mode active, the engine automatically targets 4K and uses IGTI for reprojection."
    );
    ImGui::PopStyleColor();
    if (LauncherFonts::Small) ImGui::PopFont();

    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    // 1.5. FIDELITYFX FSR Panel
    BeginSectionPanel("Fsr3Panel", "FIDELITYFX FSR", nullptr);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("Fsr3Grid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableNextRow(0, 0.0f);

        // Column 1: Enable FSR 3.1.4
        ImGui::TableSetColumnIndex(0);
        RenderSettingRowCheckbox("FidelityFX FSR 3.1.4",
                                 "Sets RC_FSR3=1. Replaces Luna TAA / IGTI pass with FSR 3.1.4 + RCAS",
                                 "##Fsr3Enable", &config_.graphics.fsr3, nullptr, &changed);

        // Column 2: RCAS Sharpness
        ImGui::TableSetColumnIndex(1);
        const bool fsr3_disabled = !config_.graphics.fsr3;
        if (fsr3_disabled) {
            ImGui::BeginDisabled();
        }
        RenderSettingRowIntSlider("RCAS Sharpness",
                                  "Sharpening strength (RC_FSR3_SHARPNESS). 0% disables sharpening pass",
                                  "##Fsr3Sharpness", &config_.graphics.fsr3_sharpness, 0, 100, "%", &changed);
        if (fsr3_disabled) {
            ImGui::EndDisabled();
        }

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();

    ImGui::Dummy(ImVec2(0, 4.0f * scale_));

    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
    ImGui::TextUnformatted("NOTE: FidelityFX FSR 3.1.4 & RCAS Behavior");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 2.0f * scale_));
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
    ImGui::TextWrapped("%s",
        "- TAA / IGTI Replacement: Replaces Luna Engine's native TAA / IGTI pass and built-in sharpen filter. When Internal Render Resolution matches Resolution Mode, it acts as Native AA; when Internal Resolution is higher (or in PS4 Pro / Neo mode), it acts as a temporal upscaler.\n"
        "- RCAS Sharpness (0-100%, Default 50%): Controls FidelityFX RCAS sharpening intensity (0% disables sharpening). When FSR 3.1.4 is enabled, the post-process swapchain RCAS filter (RC_RCAS) is bypassed automatically unless explicitly overridden.\n"
        "- Compatibility: Requires Vulkan 1.3 storage image extended/formatless support and falls back safely to native TAA on unsupported GPUs. Uses FP32 by default on Intel GPUs for stability (overridable via RC_FSR3_FP16=1/0)."
    );
    ImGui::PopStyleColor();
    if (LauncherFonts::Small) ImGui::PopFont();

    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    // 2. MULTITHREADED RENDERER Panel
    BeginSectionPanel("MultithreadedPanel", "MULTITHREADED RENDERER", nullptr);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("MultithreadedGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableNextRow(0, 0.0f);

        // Column 1: Async Vulkan Backend
        ImGui::TableSetColumnIndex(0);
        RenderSettingRowCheckbox("Async Vulkan Backend",
                                 "Sets RC_VK_BACKEND=1. Offloads Vulkan command recording & submits to a dedicated worker thread",
                                 "##VkBackend", &config_.graphics.vk_backend, nullptr, &changed);

        // Column 2: Async CP-Cache Pipeline
        ImGui::TableSetColumnIndex(1);
        RenderSettingRowCheckbox("Async CP-Cache Pipeline",
                                 "Sets RC_CP_ASYNC=1. Offloads buffer, texture & pipeline cache work from the main GPU command thread",
                                 "##CpAsync", &config_.graphics.cp_async, nullptr, &changed);

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();

    ImGui::Dummy(ImVec2(0, 4.0f * scale_));

    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
    ImGui::TextUnformatted("NOTE: Pipeline Modes & Hardware Recommendations");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 2.0f * scale_));
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
    ImGui::TextWrapped("%s",
        "- Both Off (Default): Runs synchronously on a single GPU thread - lowest latency, minimal L3 cache traffic, and the safest baseline stability (generally recommended starting point for 4-core/8-thread CPUs, Steam Deck, and power-limited laptops with <= 8 MB L3 cache).\n"
        "- Async Vulkan Backend only (RC_VK_BACKEND=1): Moves Vulkan driver/command-buffer work to a dedicated VkBackend thread. A good first option to test if CPU draw submission is your bottleneck, even on 4-6+ core CPUs.\n"
        "- Both Enabled (Vulkan Backend + CP-Cache Pipeline): Splits work into 3 parallel stages (CP-Front -> CacheWorker -> VkBackend). Primarily intended for CPUs with 6+ fast performance cores (8+ threads), 16+ MB L3 cache, and unlocked / high-refresh setups (120-240 Hz) where the GPU still has headroom.\n"
        "- Tip: Behavior depends heavily on CPU topology, memory bandwidth, and drivers - feel free to test either option on your setup and revert to defaults if frame pacing or stability regresses."
    );
    ImGui::PopStyleColor();
    if (LauncherFonts::Small) ImGui::PopFont();

    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    // 2.5. SHADER COMPILATION & CACHE Panel
    BeginSectionPanel("ShaderCachePanel", "SHADER COMPILATION & CACHE", nullptr);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("ShaderCacheGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableNextRow(0, 0.0f);

        // Column 1: Startup Shader Precompilation
        ImGui::TableSetColumnIndex(0);
        bool precompile_changed = false;
        RenderSettingRowCheckbox("Startup Shader Precompilation",
                                 "Sets RC_PRECOMPILE=1/0. Precompiles shaders & Vulkan pipelines on startup from recasted.rcm",
                                 "##PrecompileShaders", &config_.graphics.precompile_shaders, nullptr, &precompile_changed);
        if (precompile_changed) {
            if (!config_.graphics.precompile_shaders) {
                config_.graphics.rebuild_shader_cache_once = false;
            }
            changed = true;
        }

        // Column 2: Async Shader Compilation
        ImGui::TableSetColumnIndex(1);
        RenderSettingRowCheckbox("Async Shader Compilation",
                                 "Sets RC_ASYNC_SHADERS=1/0. Compiles remaining unseen shaders in background threads to avoid stutters",
                                 "##AsyncShaders", &config_.graphics.async_shaders, nullptr, &changed);

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();

    ImGui::Dummy(ImVec2(0, 4.0f * scale_));

    {
        const bool precompile_on = config_.graphics.precompile_shaders;
        const bool rebuild_queued = precompile_on && config_.graphics.rebuild_shader_cache_once;
        if (!precompile_on) {
            ImGui::BeginDisabled();
        }
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f * scale_, 6.0f * scale_));
        if (rebuild_queued) {
            ImGui::PushStyleColor(ImGuiCol_Button, UITheme::ColorOrange());
            ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(0, 0, 0, 255));
            if (ImGui::Button("Cancel Pending Cache Rebuild##RebuildShaderCache")) {
                config_.graphics.rebuild_shader_cache_once = false;
                UpdateManualCommandFromConfig();
            }
            ImGui::PopStyleColor(2);
        } else {
            if (ImGui::Button("Rebuild Shader Cache on Next Launch##RebuildShaderCache")) {
                config_.graphics.rebuild_shader_cache_once = true;
                UpdateManualCommandFromConfig();
            }
        }
        ImGui::PopStyleVar();
        if (!precompile_on) {
            ImGui::EndDisabled();
        }

        ImGui::SameLine(0, 10.0f * scale_);
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::AlignTextToFramePadding();
        if (!precompile_on) {
            ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
            ImGui::TextUnformatted("Enable Startup Shader Precompilation to queue a rebuild");
            ImGui::PopStyleColor();
        } else if (rebuild_queued) {
            ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorOrange());
            ImGui::TextUnformatted("Queued: next Play will force-rebuild the shader & pipeline cache (RC_PRECOMPILE_FORCE=1)");
            ImGui::PopStyleColor();
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
            ImGui::TextUnformatted("Queues a clean one-time rebuild on next Play without deleting files beforehand");
            ImGui::PopStyleColor();
        }
        if (LauncherFonts::Small) ImGui::PopFont();
    }

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
    ImGui::TextUnformatted("NOTE: Shader Precompilation & Runtime Behavior");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 2.0f * scale_));
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
    ImGui::TextWrapped("%s",
        "- Startup Precompilation (Default On): Compiles known shaders and Vulkan pipelines from recasted.rcm ahead of gameplay. Press Esc (or Circle / B) at any time to skip and resume on the next launch. After GPU driver updates, only the fast Vulkan pipeline stage runs again.\n"
        "- Async Shader Compilation (Default On): Rare effects or late-game permutations missing from recasted.rcm compile on background threads instead of stalling the game. Because those draws wait in the background, newly encountered meshes, VFX, or shadows may briefly pop in or stay invisible for a few frames; turn this Off for traditional synchronous drawing (no pop-in, brief micro-stutters on unseen shaders).\n"
        "- Older GPUs & Drivers: Drivers without dynamic vertex input (such as legacy Intel Gen9 Windows drivers or AMD Adrenalin older than 23.3.2 on Polaris/Vega) still pre-translate SPIR-V shaders on startup, but must finish final graphics pipelines on first draw in-game.\n"
        "- Rebuild on Next Launch: Queues a one-time clean rebuild (RC_PRECOMPILE_FORCE=1) for your next Play session without deleting your cache beforehand, and resets automatically once launched."
    );
    ImGui::PopStyleColor();
    if (LauncherFonts::Small) ImGui::PopFont();

    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    // 3. GRAPHICS & PERFORMANCE Panel
    BeginSectionPanel("SettingsPanel", "GRAPHICS & PERFORMANCE", nullptr);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("SettingsGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);

        // --- ROW 1 ---
        ImGui::TableNextRow(0, 0.0f);

        // Column 1: Resolution Mode
        ImGui::TableSetColumnIndex(0);
        const char* res_modes[] = {
            "PS4 Pro (Neo) - 1440p Native",
            "Direct 1080p (Native 1920x1080)",
            "900p (-framebuffer 900)",
            "720p (-framebuffer 720) [Deck Native]",
            "480p (-framebuffer 480) [Performance]",
            "240p (-framebuffer 240) [Low / Retro]"
        };
        const char* res_values[] = { "1440p_neo", "1080p", "900p", "720p", "480p", "240p" };
        int res_idx = 0;
        for (int i = 0; i < 6; ++i) {
            if (config_.graphics.resolution_mode == res_values[i]) {
                res_idx = i;
                break;
            }
        }
        bool file_changed = false;
        bool res_changed = false;
        RenderSettingRowDropdown("Resolution Mode", "Render resolution / performance scaling",
                                 "##ResMode", &res_idx, res_modes, 6, &res_changed);
        if (res_changed) {
            config_.graphics.resolution_mode = res_values[res_idx];
            if (config_.graphics.resolution_mode == "1440p_neo" && config_.graphics.direct_memory_gb < 6) {
                config_.graphics.direct_memory_gb = 6;
            }
            changed = true;
            file_changed = true;
        }

        // Column 2: Direct Memory Budget
        ImGui::TableSetColumnIndex(1);
        const char* mem_modes[] = {
            "8 GiB (Required for 4K / Ultrawide)",
            "6 GiB (Required for Neo)",
            "5 GiB (PS4 Base)"
        };
        const int mem_values[] = { 8, 6, 5 };
        int mem_idx = 2;
        if (config_.graphics.direct_memory_gb >= 8) mem_idx = 0;
        else if (config_.graphics.direct_memory_gb >= 6) mem_idx = 1;
        else mem_idx = 2;

        const char* mem_subtext = config_.graphics.unlock_alloc_limits
            ? "Unified guest RAM allocation (RC_DMEM_MB; min 8 GiB with Unlock Allocation Limits)"
            : "Unified guest RAM allocation (RC_DMEM_MB)";

        bool mem_changed = false;
        RenderSettingRowDropdown("Direct Memory Budget", mem_subtext,
                                 "##MemBudget", &mem_idx, mem_modes, 3, &mem_changed);
        if (mem_changed) {
            int chosen_gb = mem_values[mem_idx];
            if (config_.graphics.unlock_alloc_limits && chosen_gb < 8) {
                chosen_gb = 8;
            } else if (config_.graphics.resolution_mode == "1440p_neo" && chosen_gb < 6) {
                chosen_gb = 6;
            }
            config_.graphics.direct_memory_gb = chosen_gb;
            changed = true;
        }

        // --- ROW 2 ---
        ImGui::TableNextRow(0, 0.0f);

        // Column 1: Force 60 FPS
        ImGui::TableSetColumnIndex(0);
        bool f60_changed = false;
        RenderSettingRowCheckbox("Force 60 FPS", "Writes Game.Force60FPS = true to pkg_settings.set",
                                 "##Force60FPS", &config_.graphics.force_60fps, nullptr, &f60_changed);
        if (f60_changed) { changed = true; file_changed = true; }

        // Column 2: Disable Motion Blur
        ImGui::TableSetColumnIndex(1);
        bool disable_motion_blur = !config_.graphics.motion_blur;
        bool mb_changed = false;
        RenderSettingRowCheckbox("Disable Motion Blur", "Writes MotionBlurEnable = false to pkg_settings.set",
                                 "##DisableMotionBlur", &disable_motion_blur, nullptr, &mb_changed);
        if (mb_changed) {
            config_.graphics.motion_blur = !disable_motion_blur;
            changed = true;
            file_changed = true;
        }

        // --- ROW 3 ---
        ImGui::TableNextRow(0, 0.0f);

        // Column 1: Disable Bloom
        ImGui::TableSetColumnIndex(0);
        bool bloom_changed = false;
        RenderSettingRowCheckbox("Disable Bloom", "Adds -no_bloom to commandline.txt",
                                 "##DisableBloom", &config_.graphics.disable_bloom, nullptr, &bloom_changed);
        if (bloom_changed) { changed = true; file_changed = true; }

        // Column 2: Cap Texture Streaming
        ImGui::TableSetColumnIndex(1);
        bool tex_changed = false;
        RenderSettingRowCheckbox("Cap Texture Streaming", "Adds -disable_texture_streaming (for <= 4GB VRAM)",
                                 "##CapTexStreaming", &config_.graphics.cap_texture_streaming, nullptr, &tex_changed);
        if (tex_changed) { changed = true; file_changed = true; }

        // --- ROW 4 ---
        ImGui::TableNextRow(0, 0.0f);

        // Column 1: Unlock Allocation Limits
        ImGui::TableSetColumnIndex(0);
        bool unlock_changed = false;
        RenderSettingRowCheckbox("Unlock Allocation Limits", "Unlocks pkg_settings.set memory caps (XMemGpu 3072 MB, EnforceLimits=false, SystemMemory 8192 MB)",
                                 "##UnlockAllocLimits", &config_.graphics.unlock_alloc_limits, nullptr, &unlock_changed);
        if (unlock_changed) {
            if (config_.graphics.unlock_alloc_limits && config_.graphics.direct_memory_gb < 8) {
                config_.graphics.direct_memory_gb = 8;
            }
            changed = true;
            file_changed = true;
        }

        // Column 2: Skip Intro
        ImGui::TableSetColumnIndex(1);
        bool skip_intro_changed = false;
        RenderSettingRowCheckbox("Skip Intro Screens", "Replaces -legal with #-legal in commandline.txt",
                                 "##SkipIntro", &config_.graphics.skip_intro, nullptr, &skip_intro_changed);
        if (skip_intro_changed) { changed = true; file_changed = true; }

        ImGui::EndTable();

        if (file_changed) {
            ApplyGameFilesPatch(false);
        }
    }
    ImGui::PopStyleVar();
    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    // 4. AUDIO & LOCALIZATION Panel
    BeginSectionPanel("AudioLocalizationPanel", "AUDIO & LOCALIZATION", nullptr);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("AudioLocalizationGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableNextRow(0, 0.0f);

        // Column 1: Audio Master Volume
        ImGui::TableSetColumnIndex(0);
        bool vol_changed = false;
        RenderSettingRowIntSlider("Master Audio Volume", "Scales SDL3 output gain (RC_AUDIO_VOLUME). 100% is default (0 dB)",
                                  "##AudioVol", &config_.audio.volume, 100, 500, "%", &vol_changed);
        if (vol_changed) {
            changed = true;
        }

        // Column 2: Game Language
        ImGui::TableSetColumnIndex(1);
        const char* lang_labels[kLanguageCount];
        int lang_idx = 0;
        for (int i = 0; i < kLanguageCount; ++i) {
            lang_labels[i] = kLanguages[i].label;
            if (config_.language == kLanguages[i].id) {
                lang_idx = i;
            }
        }
        bool lang_changed = false;
        RenderSettingRowDropdown("Game Language", "Sets RC_LANGUAGE environment variable",
                                 "##GameLang", &lang_idx, lang_labels, kLanguageCount, &lang_changed);
        if (lang_changed) {
            config_.language = kLanguages[lang_idx].id;
            changed = true;
        }

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();
    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    // 5. LAUNCHER Panel
    BeginSectionPanel("LauncherBehaviorPanel", "LAUNCHER", nullptr);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("LauncherBehaviorGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableNextRow(0, 0.0f);

        ImGui::TableSetColumnIndex(0);
        RenderSettingRowCheckbox("Close Launcher on Game Exit",
                                 "Automatically closes the launcher when the game exits (useful with --playnow, or pass --close-on-exit)",
                                 "##CloseOnGameExit", &config_.launcher.close_on_game_exit, nullptr, &changed);

        ImGui::TableSetColumnIndex(1);
        ImGui::EndTable();
    }
    ImGui::PopStyleVar();
    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    // 6. EXPERIMENTAL Panel
    BeginSectionPanel("ExperimentalPanel", "EXPERIMENTAL", nullptr);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("ExperimentalGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableNextRow(0, 0.0f);
        ImGui::TableSetColumnIndex(0);
        RenderSettingRowCheckbox("Occlude All Lights", "Sets RC_OCCLUDE_ALL=1 (freezes ZpassDone counter to stop wall-bleed glow)",
                                 "##OccludeAll", &config_.experimental.occlude_all, nullptr, &changed);

        ImGui::TableSetColumnIndex(1);
        RenderSettingRowCheckbox("Red Zone AOT Protection", "Sets RC_RED_ZONE=1 (trampolines for Intel 11th+ Gen XSTATE crashes; keep disabled for max FPS)",
                                 "##RedZoneAot", &config_.experimental.red_zone, nullptr, &changed);

        ImGui::TableNextRow(0, 0.0f);
        ImGui::TableSetColumnIndex(0);
        RenderSettingRowCheckbox("Synchronous Readbacks",
                                 "Sets RC_READBACK_LINEAR_ASYNC=0 (may fix visual bugs, but heavily reduces performance)",
                                 "##SyncReadbacks", &config_.experimental.sync_readbacks, nullptr, &changed);
        ImGui::EndTable();
    }
    ImGui::PopStyleVar();
    EndSectionPanel();

    if (changed) {
        UpdateManualCommandFromConfig();
        SaveConfig();
    }
}

// =============================================================================
// TAB: PATCHES (TOML / AOB Modular Patch Manager)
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
    if (key == "red_zone") return config_.experimental.red_zone;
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
    if (key == "neo_mode" || key == "1440p_neo") return "PS4 Pro / Neo Mode (1440p)";
    if (key == "disable_vblank" || key == "vblank_disabled") return "Disable VBLANK (PC Frametime)";
    if (key == "unlock_alloc_limits" || key == "unlock_memory") return "Unlock Allocation Limits (Settings -> Graphics)";
    if (key == "1080p") return "1080p Resolution Mode";
    if (key == "900p") return "900p Performance Mode";
    if (key == "720p") return "720p Performance Mode";
    if (key == "480p") return "480p Performance Mode";
    if (key == "240p") return "240p Performance Mode";
    if (key == "force_60fps") return "Force 60 FPS Target";
    if (key == "motion_blur") return "Motion Blur";
    if (key == "disable_bloom") return "Disable Bloom";
    if (key == "cap_texture_streaming") return "Cap Texture Streaming";
    if (key == "fullscreen") return "Fullscreen Mode";
    if (key == "occlude_all") return "Occlude All Lights";
    if (key == "red_zone") return "Red Zone AOT Protection";
    if (key == "sync_readbacks") return "Synchronous Readbacks";
    if (key == "vk_backend") return "Async Vulkan Backend";
    if (key == "cp_async") return "Async CP-Cache Pipeline";
    return key;
}

void LauncherUI::RefreshPatchLocks() {
    for (auto& patch : loaded_patches_) {
        patch.is_locked = false;
        patch.lock_reason.clear();

        for (const auto& req : patch.requires_settings) {
            if (!IsSettingActive(req)) {
                patch.is_locked = true;
                patch.lock_reason = "Requires setting: " + GetSettingDisplayName(req);
                break;
            }
        }
        if (!patch.is_locked) {
            for (const auto& inc : patch.incompatible_settings) {
                if (IsSettingActive(inc)) {
                    patch.is_locked = true;
                    patch.lock_reason = "Incompatible with: " + GetSettingDisplayName(inc);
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
        bool locked = false;
        for (const auto& patch : loaded_patches_) {
            if (patch.filename == name) {
                locked = patch.is_locked;
                break;
            }
        }
        if (!locked) {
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

void LauncherUI::UpdatePatchParamInFile(const std::filesystem::path& file_path, const std::string& param_name, const std::string& new_val) {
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

void LauncherUI::RenderPatchesTab() {
    bool config_changed = false;

    // Header Panel: Master switch & Action buttons
    BeginSectionPanel("PatchesHeaderPanel", "PATCH ENGINE CONFIGURATION", nullptr);

    ImGui::BeginGroup();
    bool master_enabled = config_.graphics.use_binary_patches;
    if (ImGui::Checkbox("##MasterPatchSwitch", &master_enabled)) {
        config_.graphics.use_binary_patches = master_enabled;
        config_changed = true;
    }
    ImGui::SameLine();
    ImGui::TextColored(master_enabled ? ImVec4(0.2f, 1.0f, 0.4f, 1.0f) : ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                       master_enabled ? "GAME PATCHES ENABLED (TOML / AOB ENGINE)" : "GAME PATCHES DISABLED (--no-patches)");

    if (!master_enabled) {
        ImGui::TextDisabled("Enable the master switch above to activate game modifications.");
    } else {
        ImGui::TextDisabled("Active patches are loaded dynamically at game startup via patches/active.txt.");
    }
    ImGui::EndGroup();

    ImGui::SameLine();
    float buttons_width = 330.0f * scale_;
    float avail = ImGui::GetContentRegionAvail().x;
    if (avail > buttons_width) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - buttons_width));
    }

    if (ImGui::Button("Open Patches Folder", ImVec2(160.0f * scale_, 32.0f * scale_))) {
        std::filesystem::path p_dir = app_dir_ / "patches";
        std::filesystem::create_directories(p_dir);
#if defined(_WIN32)
        std::string cmd = "explorer \"" + p_dir.string() + "\"";
        system(cmd.c_str());
#else
        std::string cmd = "xdg-open \"" + p_dir.string() + "\" &";
        system(cmd.c_str());
#endif
    }
    ImGui::SameLine();
    if (ImGui::Button("Reload Patches", ImVec2(150.0f * scale_, 32.0f * scale_))) {
        RefreshPatches();
    }

    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 10.0f * scale_));

    // Evaluate dynamic locks before counting or rendering
    RefreshPatchLocks();

    // Stats bar: X active out of Y
    size_t active_count = 0;
    for (const auto& p : loaded_patches_) {
        if (p.is_active && !p.is_locked) active_count++;
    }

    std::string count_str = "Available Patches: " + std::to_string(loaded_patches_.size()) +
                            "  |  Active: " + std::to_string(active_count);
    BeginSectionPanel("PatchesListPanel", "INSTALLED PATCHES", count_str.c_str());

    if (loaded_patches_.empty()) {
        ImGui::TextDisabled("No .toml patch files found in patches/ directory.");
        ImGui::TextDisabled("Click 'Open Patches Folder' to place patch files there.");
    }

    // If master switch is off, visually dim and disable the list
    if (!master_enabled) {
        ImGui::BeginDisabled(true);
    }

    for (size_t i = 0; i < loaded_patches_.size(); ++i) {
        auto& patch = loaded_patches_[i];

        ImGui::PushID(static_cast<int>(i));

        ImGui::BeginGroup();

        // 1. Title + Toggle checkbox
        bool checked = patch.is_active && !patch.is_locked;
        bool checkbox_disabled = patch.is_locked || !master_enabled;

        if (checkbox_disabled) ImGui::BeginDisabled(true);

        std::string cb_id = "##cb_" + patch.filename;
        if (ImGui::Checkbox(cb_id.c_str(), &checked)) {
            patch.is_active = checked;
            if (checked) {
                active_patch_filenames_.insert(patch.filename);
            } else {
                active_patch_filenames_.erase(patch.filename);
            }
            SaveActivePatches();
        }

        if (checkbox_disabled) ImGui::EndDisabled();

        ImGui::SameLine();
        if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
        ImGui::Text("%s", patch.title.c_str());
        if (LauncherFonts::Regular) ImGui::PopFont();

        ImGui::SameLine();
        ImGui::TextDisabled("(%s)", patch.filename.c_str());

        if (!patch.author.empty()) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.5f, 0.7f, 1.0f, 1.0f), "by %s", patch.author.c_str());
        }

        // Lock / Dependency Warning Badge
        if (patch.is_locked) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.3f, 1.0f), "[ LOCKED: %s ]", patch.lock_reason.c_str());
        }

        // 2. Description
        if (!patch.description.empty()) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 28.0f * scale_);
            ImGui::TextWrapped("%s", patch.description.c_str());
        }

        // 3. Parameters
        if (!patch.params.empty()) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 28.0f * scale_);
            ImGui::Dummy(ImVec2(0, 4.0f * scale_));

            for (auto& param : patch.params) {
                ImGui::PushID(param.name.c_str());

                if (param.type == "preset") {
                    std::string combo_label = param.label.empty() ? param.name : param.label;
                    std::string current_opt_label = param.current_value;
                    if (param.options.count(param.current_value) > 0) {
                        current_opt_label = param.options[param.current_value].label;
                    }

                    ImGui::SetNextItemWidth(320.0f * scale_);
                    if (ImGui::BeginCombo(combo_label.c_str(), current_opt_label.c_str())) {
                        for (const auto& opt_key : param.option_keys) {
                            bool is_sel = (opt_key == param.current_value);
                            const auto& opt = param.options[opt_key];
                            if (ImGui::Selectable(opt.label.c_str(), is_sel)) {
                                param.current_value = opt_key;
                                UpdatePatchParamInFile(patch.file_path, param.name, opt_key);
                            }
                            if (is_sel) ImGui::SetItemDefaultFocus();
                        }
                        ImGui::EndCombo();
                    }
                } else if (param.type == "int") {
                    std::string slider_label = param.label.empty() ? param.name : param.label;
                    int ival = std::stoi(param.current_value.empty() ? "0" : param.current_value);
                    ImGui::SetNextItemWidth(220.0f * scale_);
                    if (ImGui::SliderInt(slider_label.c_str(), &ival, param.int_min, param.int_max, "%d", ImGuiSliderFlags_AlwaysClamp)) {
                        param.current_value = std::to_string(ival);
                        UpdatePatchParamInFile(patch.file_path, param.name, param.current_value);
                    }
                } else if (param.type == "float") {
                    std::string slider_label = param.label.empty() ? param.name : param.label;
                    float fval = std::stof(param.current_value.empty() ? "0" : param.current_value);
                    ImGui::SetNextItemWidth(220.0f * scale_);
                    if (ImGui::SliderFloat(slider_label.c_str(), &fval, param.float_min, param.float_max, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
                        param.current_value = std::to_string(fval);
                        UpdatePatchParamInFile(patch.file_path, param.name, param.current_value);
                    }
                }

                ImGui::PopID();
            }
        }

        ImGui::EndGroup();

        // Separator between cards
        ImGui::Dummy(ImVec2(0, 8.0f * scale_));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, 8.0f * scale_));

        ImGui::PopID();
    }

    if (!master_enabled) {
        ImGui::EndDisabled();
    }

    EndSectionPanel();

    if (config_changed) {
        UpdateManualCommandFromConfig();
        SaveConfig();
    }
}

// =============================================================================
// =============================================================================
// Helper: Map ImGuiKey to canonical SDL scancode name or mouse button name
// =============================================================================
static const char* GetKeyOrButtonName(ImGuiKey key) {
    switch (key) {
        case ImGuiKey_Tab: return SDL_GetScancodeName(SDL_SCANCODE_TAB);
        case ImGuiKey_LeftArrow: return SDL_GetScancodeName(SDL_SCANCODE_LEFT);
        case ImGuiKey_RightArrow: return SDL_GetScancodeName(SDL_SCANCODE_RIGHT);
        case ImGuiKey_UpArrow: return SDL_GetScancodeName(SDL_SCANCODE_UP);
        case ImGuiKey_DownArrow: return SDL_GetScancodeName(SDL_SCANCODE_DOWN);
        case ImGuiKey_PageUp: return SDL_GetScancodeName(SDL_SCANCODE_PAGEUP);
        case ImGuiKey_PageDown: return SDL_GetScancodeName(SDL_SCANCODE_PAGEDOWN);
        case ImGuiKey_Home: return SDL_GetScancodeName(SDL_SCANCODE_HOME);
        case ImGuiKey_End: return SDL_GetScancodeName(SDL_SCANCODE_END);
        case ImGuiKey_Insert: return SDL_GetScancodeName(SDL_SCANCODE_INSERT);
        case ImGuiKey_Delete: return SDL_GetScancodeName(SDL_SCANCODE_DELETE);
        case ImGuiKey_Backspace: return SDL_GetScancodeName(SDL_SCANCODE_BACKSPACE);
        case ImGuiKey_Space: return SDL_GetScancodeName(SDL_SCANCODE_SPACE);
        case ImGuiKey_Enter: return SDL_GetScancodeName(SDL_SCANCODE_RETURN);
        case ImGuiKey_Escape: return SDL_GetScancodeName(SDL_SCANCODE_ESCAPE);
        case ImGuiKey_Apostrophe: return SDL_GetScancodeName(SDL_SCANCODE_APOSTROPHE);
        case ImGuiKey_Comma: return SDL_GetScancodeName(SDL_SCANCODE_COMMA);
        case ImGuiKey_Minus: return SDL_GetScancodeName(SDL_SCANCODE_MINUS);
        case ImGuiKey_Period: return SDL_GetScancodeName(SDL_SCANCODE_PERIOD);
        case ImGuiKey_Slash: return SDL_GetScancodeName(SDL_SCANCODE_SLASH);
        case ImGuiKey_Semicolon: return SDL_GetScancodeName(SDL_SCANCODE_SEMICOLON);
        case ImGuiKey_Equal: return SDL_GetScancodeName(SDL_SCANCODE_EQUALS);
        case ImGuiKey_LeftBracket: return SDL_GetScancodeName(SDL_SCANCODE_LEFTBRACKET);
        case ImGuiKey_Backslash: return SDL_GetScancodeName(SDL_SCANCODE_BACKSLASH);
        case ImGuiKey_RightBracket: return SDL_GetScancodeName(SDL_SCANCODE_RIGHTBRACKET);
        case ImGuiKey_GraveAccent: return SDL_GetScancodeName(SDL_SCANCODE_GRAVE);
        case ImGuiKey_CapsLock: return SDL_GetScancodeName(SDL_SCANCODE_CAPSLOCK);
        case ImGuiKey_ScrollLock: return SDL_GetScancodeName(SDL_SCANCODE_SCROLLLOCK);
        case ImGuiKey_NumLock: return SDL_GetScancodeName(SDL_SCANCODE_NUMLOCKCLEAR);
        case ImGuiKey_PrintScreen: return SDL_GetScancodeName(SDL_SCANCODE_PRINTSCREEN);
        case ImGuiKey_Pause: return SDL_GetScancodeName(SDL_SCANCODE_PAUSE);
        case ImGuiKey_Keypad0: return SDL_GetScancodeName(SDL_SCANCODE_KP_0);
        case ImGuiKey_Keypad1: return SDL_GetScancodeName(SDL_SCANCODE_KP_1);
        case ImGuiKey_Keypad2: return SDL_GetScancodeName(SDL_SCANCODE_KP_2);
        case ImGuiKey_Keypad3: return SDL_GetScancodeName(SDL_SCANCODE_KP_3);
        case ImGuiKey_Keypad4: return SDL_GetScancodeName(SDL_SCANCODE_KP_4);
        case ImGuiKey_Keypad5: return SDL_GetScancodeName(SDL_SCANCODE_KP_5);
        case ImGuiKey_Keypad6: return SDL_GetScancodeName(SDL_SCANCODE_KP_6);
        case ImGuiKey_Keypad7: return SDL_GetScancodeName(SDL_SCANCODE_KP_7);
        case ImGuiKey_Keypad8: return SDL_GetScancodeName(SDL_SCANCODE_KP_8);
        case ImGuiKey_Keypad9: return SDL_GetScancodeName(SDL_SCANCODE_KP_9);
        case ImGuiKey_KeypadDecimal: return SDL_GetScancodeName(SDL_SCANCODE_KP_PERIOD);
        case ImGuiKey_KeypadDivide: return SDL_GetScancodeName(SDL_SCANCODE_KP_DIVIDE);
        case ImGuiKey_KeypadMultiply: return SDL_GetScancodeName(SDL_SCANCODE_KP_MULTIPLY);
        case ImGuiKey_KeypadSubtract: return SDL_GetScancodeName(SDL_SCANCODE_KP_MINUS);
        case ImGuiKey_KeypadAdd: return SDL_GetScancodeName(SDL_SCANCODE_KP_PLUS);
        case ImGuiKey_KeypadEnter: return SDL_GetScancodeName(SDL_SCANCODE_KP_ENTER);
        case ImGuiKey_KeypadEqual: return SDL_GetScancodeName(SDL_SCANCODE_KP_EQUALS);
        case ImGuiKey_LeftCtrl: return SDL_GetScancodeName(SDL_SCANCODE_LCTRL);
        case ImGuiKey_LeftShift: return SDL_GetScancodeName(SDL_SCANCODE_LSHIFT);
        case ImGuiKey_LeftAlt: return SDL_GetScancodeName(SDL_SCANCODE_LALT);
        case ImGuiKey_LeftSuper: return SDL_GetScancodeName(SDL_SCANCODE_LGUI);
        case ImGuiKey_RightCtrl: return SDL_GetScancodeName(SDL_SCANCODE_RCTRL);
        case ImGuiKey_RightShift: return SDL_GetScancodeName(SDL_SCANCODE_RSHIFT);
        case ImGuiKey_RightAlt: return SDL_GetScancodeName(SDL_SCANCODE_RALT);
        case ImGuiKey_RightSuper: return SDL_GetScancodeName(SDL_SCANCODE_RGUI);
        case ImGuiKey_Menu: return SDL_GetScancodeName(SDL_SCANCODE_APPLICATION);
        default: break;
    }
    if (key >= ImGuiKey_0 && key <= ImGuiKey_9) {
        SDL_Scancode sc = static_cast<SDL_Scancode>(SDL_SCANCODE_0 + (key - ImGuiKey_0));
        return SDL_GetScancodeName(sc);
    }
    if (key >= ImGuiKey_A && key <= ImGuiKey_Z) {
        SDL_Scancode sc = static_cast<SDL_Scancode>(SDL_SCANCODE_A + (key - ImGuiKey_A));
        return SDL_GetScancodeName(sc);
    }
    if (key >= ImGuiKey_F1 && key <= ImGuiKey_F12) {
        SDL_Scancode sc = static_cast<SDL_Scancode>(SDL_SCANCODE_F1 + (key - ImGuiKey_F1));
        return SDL_GetScancodeName(sc);
    }
    const char* imgui_name = ImGui::GetKeyName(key);
    if (imgui_name && imgui_name[0] != '\0') {
        SDL_Scancode sc = SDL_GetScancodeFromName(imgui_name);
        if (sc != SDL_SCANCODE_UNKNOWN) {
            return SDL_GetScancodeName(sc);
        }
    }
    return nullptr;
}

// =============================================================================
// TAB 3: CONTROLS (Mouse Settings & Current Keybindings Table)
// =============================================================================
void LauncherUI::RenderControlsTab() {
    bool changed = false;

    // 1. Mouse Settings Panel (Auto-sizes height)
    BeginSectionPanel("MouseSettingsPanel", "MOUSE SETTINGS", nullptr);

    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f * scale_, 6.0f * scale_));
    if (ImGui::BeginTable("MouseGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("col0", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("col1", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableNextRow(0, 0.0f);

        // Column 1: Enable Mouse Look
        ImGui::TableSetColumnIndex(0);
        RenderSettingRowCheckbox("Enable Mouse Look", "Controls camera via mouse movement (RC_MOUSE_LOOK)",
                                 "##EnableMouseLook", &config_.controls.mouse_look, nullptr, &changed);

        // Column 2: Mouse Input Mode
        ImGui::TableSetColumnIndex(1);
        const char* mouse_modes[] = {
            "Raw 1:1 Camera (Recommended)",
            "Right Stick Emulation"
        };
        int mouse_mode_idx = config_.controls.mouse_raw ? 0 : 1;
        const char* mode_subtext = config_.controls.mouse_raw
            ? "Direct 1:1 camera rotation without stick smoothing (RC_MOUSE_RAW=1)"
            : "Emulates PS4 right analog stick via mouse velocity (RC_MOUSE_RAW=0)";
        bool mode_changed = false;
        ImGui::BeginDisabled(!config_.controls.mouse_look);
        RenderSettingRowDropdown("Mouse Input Mode", mode_subtext,
                                 "##MouseInputMode", &mouse_mode_idx, mouse_modes, 2, &mode_changed);
        ImGui::EndDisabled();
        if (mode_changed) {
            config_.controls.mouse_raw = (mouse_mode_idx == 0);
            changed = true;
        }

        ImGui::TableNextRow(0, 0.0f);

        // Column 1: Mouse Sensitivity (shared across Raw & Stick modes)
        ImGui::TableSetColumnIndex(0);
        ImGui::BeginDisabled(!config_.controls.mouse_look);
        RenderSettingRowSlider("Mouse Sensitivity", "Shared speed multiplier for both modes (RC_MOUSE_SENSITIVITY)",
                               "##MouseSens", &config_.controls.mouse_sensitivity, 0.10f, 10.0f, &changed);
        ImGui::EndDisabled();

        // Column 2: Invert Y Axis
        ImGui::TableSetColumnIndex(1);
        ImGui::BeginDisabled(!config_.controls.mouse_look);
        RenderSettingRowCheckbox("Invert Y Axis", "Vertical camera inversion (RC_MOUSE_INVERT_Y)",
                                 "##InvertY", &config_.controls.mouse_invert_y, nullptr, &changed);
        ImGui::EndDisabled();

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();

    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 8.0f * scale_));

    // 2. Keybindings Panel
    BeginSectionPanel("KeybindingsPanel", "KEYBOARD & MOUSE BINDINGS", nullptr);

    // Instructions bar with Reset to Defaults button
    bool reset_clicked = false;
    {
        ImGui::AlignTextToFramePadding();
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextUnformatted("Click any slot to rebind, or right-click to clear. Supports keyboard keys, mouse buttons, and scroll wheel.");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();

        ImGui::SameLine();
        float reset_w = 150.0f * scale_;
        float reset_h = 28.0f * scale_;
        ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), ImGui::GetWindowWidth() - reset_w - 20.0f * scale_));
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * scale_, 4.0f * scale_));
        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, 0.5f));
        if (ImGui::Button("Reset to Defaults##reset_keys", ImVec2(reset_w, reset_h))) {
            reset_clicked = true;
            config_.controls.key_bindings = ControlsConfig::GetDefaultKeyBindings();
            rebinding_action_.clear();
            changed = true;
            process_manager_.AppendLog("[" + GetCurrentTimeString() + "] [Launcher] Keybindings reset to defaults.");
        }
        ImGui::PopStyleVar(2);
        if (LauncherFonts::Small) ImGui::PopFont();
    }

    ImGui::Dummy(ImVec2(0, 4.0f * scale_));

    // Rebinding Active Banner
    bool cancel_clicked = false;
    if (!rebinding_action_.empty()) {
        const ActionDef* cur_act_def = nullptr;
        for (const auto& a : ControlsConfig::GetActionDefinitions()) {
            if (a.id == rebinding_action_) {
                cur_act_def = &a;
                break;
            }
        }
        std::string act_name = cur_act_def ? cur_act_def->label : rebinding_action_;
        std::string slot_name = rebinding_is_secondary_ ? "Secondary" : "Primary";

        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.20f, 0.16f, 0.05f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.78f, 0.2f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f * scale_);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * scale_, 8.0f * scale_));
        ImGui::BeginChild("RebindingBanner", ImVec2(0.0f, 40.0f * scale_), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar);

        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.88f, 0.3f, 1.0f));
        ImGui::Text("PRESS ANY KEY, MOUSE BUTTON, OR SCROLL WHEEL FOR: %s (%s)", act_name.c_str(), slot_name.c_str());
        ImGui::PopStyleColor();

        ImGui::SameLine();
        float cancel_w = 120.0f * scale_;
        float cancel_h = 26.0f * scale_;
        ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), ImGui::GetWindowWidth() - cancel_w - 12.0f * scale_));
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * scale_, 3.0f * scale_));
        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, 0.5f));
        if (ImGui::Button("Cancel (ESC)##cancel_rebind", ImVec2(cancel_w, cancel_h))) {
            cancel_clicked = true;
            rebinding_action_.clear();
        }
        ImGui::PopStyleVar(2);
        if (LauncherFonts::Small) ImGui::PopFont();

        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(2);
        ImGui::Dummy(ImVec2(0, 4.0f * scale_));
    }

    // Input capture during active rebinding
    if (!rebinding_action_.empty() && !cancel_clicked && !reset_clicked) {
        if (rebinding_just_started_) {
            rebinding_just_started_ = false;
        } else {
            std::string new_input;
            if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                rebinding_action_.clear();
            } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                new_input = "Mouse Left";
            } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                new_input = "Mouse Right";
            } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Middle)) {
                new_input = "Mouse Middle";
            } else if (ImGui::IsMouseClicked(3)) {
                new_input = "Mouse X1";
            } else if (ImGui::IsMouseClicked(4)) {
                new_input = "Mouse X2";
            } else if (ImGui::GetIO().MouseWheel > 0.3f) {
                new_input = "Wheel Up";
            } else if (ImGui::GetIO().MouseWheel < -0.3f) {
                new_input = "Wheel Down";
            } else {
                for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; ++k) {
                    ImGuiKey key = static_cast<ImGuiKey>(k);
                    if (key >= ImGuiKey_MouseLeft && key <= ImGuiKey_MouseWheelY) continue;
                    if (ImGui::IsKeyPressed(key, false)) {
                        if (key == ImGuiKey_Escape) {
                            rebinding_action_.clear();
                            break;
                        }
                        const char* name = GetKeyOrButtonName(key);
                        if (name && name[0] != '\0') {
                            new_input = name;
                            break;
                        }
                    }
                }
            }

            if (!new_input.empty()) {
                if (rebinding_is_secondary_) {
                    config_.controls.key_bindings[rebinding_action_].second = new_input;
                } else {
                    config_.controls.key_bindings[rebinding_action_].first = new_input;
                }
                rebinding_action_.clear();
                changed = true;
            }
        }
    }

    // Interactive Keybindings Table
    if (ImGui::BeginTable("KeymapTable", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 220.0f * scale_);
        ImGui::TableSetupColumn("PS4 Input", ImGuiTableColumnFlags_WidthFixed, 180.0f * scale_);
        ImGui::TableSetupColumn("Primary Key / Button", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Secondary Key / Button", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Clear", ImGuiTableColumnFlags_WidthFixed, 50.0f * scale_);
        ImGui::TableHeadersRow();

        for (const auto& act : ControlsConfig::GetActionDefinitions()) {
            auto it = config_.controls.key_bindings.find(act.id);
            if (it == config_.controls.key_bindings.end()) {
                config_.controls.key_bindings[act.id] = {act.default_pri, act.default_sec};
                it = config_.controls.key_bindings.find(act.id);
            }
            std::string& pri = it->second.first;
            std::string& sec = it->second.second;

            ImGui::TableNextRow(0, 32.0f * scale_);

            // Column 0: Action Name
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(act.label.c_str());

            // Column 1: PS4 Input
            ImGui::TableSetColumnIndex(1);
            ImGui::AlignTextToFramePadding();
            ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
            ImGui::TextUnformatted(act.ps4_button.c_str());
            ImGui::PopStyleColor();

            // Column 2: Primary Binding
            ImGui::TableSetColumnIndex(2);
            bool is_rebinding_pri = (rebinding_action_ == act.id && !rebinding_is_secondary_);
            bool pri_empty = pri.empty();
            std::string pri_label = is_rebinding_pri ? "[ Press Key... ]" : (pri_empty ? "-" : pri);
            std::string pri_btn_id = pri_label + "##pri_" + act.id;

            ImVec2 slot_sz(ImGui::GetContentRegionAvail().x, 26.0f * scale_);
            ImGui::PushStyleColor(ImGuiCol_Button, is_rebinding_pri ? ImVec4(0.28f, 0.22f, 0.05f, 1.0f) : ImVec4(0.10f, 0.10f, 0.10f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, is_rebinding_pri ? ImVec4(0.38f, 0.30f, 0.08f, 1.0f) : ImVec4(0.16f, 0.16f, 0.16f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.0f, 0.50f, 0.70f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Border, is_rebinding_pri ? ImVec4(1.0f, 0.78f, 0.2f, 1.0f) : ImVec4(0.31f, 0.31f, 0.31f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, is_rebinding_pri ? ImVec4(1.0f, 0.88f, 0.3f, 1.0f) : (pri_empty ? UITheme::TextMuted() : UITheme::ColorCyan()));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f * scale_);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f * scale_);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f * scale_, 3.0f * scale_));
            ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, 0.5f));
            if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);

            if (ImGui::Button(pri_btn_id.c_str(), slot_sz)) {
                if (is_rebinding_pri) {
                    rebinding_action_.clear();
                } else {
                    rebinding_action_ = act.id;
                    rebinding_is_secondary_ = false;
                    rebinding_just_started_ = true;
                }
            }
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                pri.clear();
                changed = true;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Click to rebind, right-click to clear");
            }

            if (LauncherFonts::Small) ImGui::PopFont();
            ImGui::PopStyleVar(4);
            ImGui::PopStyleColor(5);

            // Column 3: Secondary Binding
            ImGui::TableSetColumnIndex(3);
            bool is_rebinding_sec = (rebinding_action_ == act.id && rebinding_is_secondary_);
            bool sec_empty = sec.empty();
            std::string sec_label = is_rebinding_sec ? "[ Press Key... ]" : (sec_empty ? "-" : sec);
            std::string sec_btn_id = sec_label + "##sec_" + act.id;

            ImGui::PushStyleColor(ImGuiCol_Button, is_rebinding_sec ? ImVec4(0.28f, 0.22f, 0.05f, 1.0f) : ImVec4(0.10f, 0.10f, 0.10f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, is_rebinding_sec ? ImVec4(0.38f, 0.30f, 0.08f, 1.0f) : ImVec4(0.16f, 0.16f, 0.16f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.0f, 0.50f, 0.70f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Border, is_rebinding_sec ? ImVec4(1.0f, 0.78f, 0.2f, 1.0f) : ImVec4(0.31f, 0.31f, 0.31f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, is_rebinding_sec ? ImVec4(1.0f, 0.88f, 0.3f, 1.0f) : (sec_empty ? UITheme::TextMuted() : UITheme::ColorCyan()));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f * scale_);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f * scale_);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f * scale_, 3.0f * scale_));
            ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, 0.5f));
            if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);

            if (ImGui::Button(sec_btn_id.c_str(), slot_sz)) {
                if (is_rebinding_sec) {
                    rebinding_action_.clear();
                } else {
                    rebinding_action_ = act.id;
                    rebinding_is_secondary_ = true;
                    rebinding_just_started_ = true;
                }
            }
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                sec.clear();
                changed = true;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Click to rebind, right-click to clear");
            }

            if (LauncherFonts::Small) ImGui::PopFont();
            ImGui::PopStyleVar(4);
            ImGui::PopStyleColor(5);

            // Column 4: Clear Button
            ImGui::TableSetColumnIndex(4);
            float col_avail = ImGui::GetContentRegionAvail().x;
            ImVec2 clr_sz(24.0f * scale_, 24.0f * scale_);
            float offset = (col_avail - clr_sz.x) * 0.5f;

            if (pri.empty() && sec.empty()) {
                ImVec2 dash_sz = ImGui::CalcTextSize("-");
                float dash_off = (col_avail - dash_sz.x) * 0.5f;
                if (dash_off > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + dash_off);
                ImGui::AlignTextToFramePadding();
                ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
                ImGui::TextUnformatted("-");
                ImGui::PopStyleColor();
            } else {
                if (offset > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offset);
                std::string clr_id = "X##clr_" + act.id;

                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, 0.5f));
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f * scale_);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f * scale_);
                if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);

                if (ImGui::Button(clr_id.c_str(), clr_sz)) {
                    if (!sec.empty()) {
                        sec.clear();
                    } else {
                        pri.clear();
                    }
                    changed = true;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Clear secondary binding (or primary if secondary is empty)");
                }

                if (LauncherFonts::Small) ImGui::PopFont();
                ImGui::PopStyleVar(4);
            }
        }

        ImGui::EndTable();
    }

    EndSectionPanel();

    if (changed) {
        UpdateManualCommandFromConfig();
        SaveConfig();
    }
}

std::filesystem::path LauncherUI::GetTrophiesLogPath() const {
    // 1. Direct trophies folder in app directory (where trophies/icons lives)
    std::filesystem::path p_app_trophies = app_dir_ / "trophies" / "trophies.log";
    if (std::filesystem::exists(p_app_trophies)) {
        return p_app_trophies;
    }

    // 2. Relative trophies folder in working directory
    std::filesystem::path p_cwd_trophies = "trophies/trophies.log";
    if (std::filesystem::exists(p_cwd_trophies)) {
        return p_cwd_trophies;
    }

    // 3. Custom user_dir trophies folder
    if (!config_.user_dir.empty()) {
        std::filesystem::path p(config_.user_dir);
        if (p.is_relative()) p = app_dir_ / p;
        if (std::filesystem::exists(p / "trophies" / "trophies.log")) {
            return p / "trophies" / "trophies.log";
        }
        if (std::filesystem::exists(p / "trophies.log")) {
            return p / "trophies.log";
        }
    }

    // 4. Game directory trophies folder
    std::filesystem::path game_p(config_.game_path);
    if (!game_p.empty()) {
        if (game_p.is_relative()) game_p = app_dir_ / game_p;
        std::filesystem::path p_game_trophies = game_p / "trophies" / "trophies.log";
        if (std::filesystem::exists(p_game_trophies)) {
            return p_game_trophies;
        }
        std::filesystem::path p_sibling = game_p.parent_path() / "trophies" / "trophies.log";
        if (std::filesystem::exists(p_sibling)) {
            return p_sibling;
        }
    }

    // 5. Legacy fallbacks in user/
    std::filesystem::path p_app_user = app_dir_ / "user" / "trophies.log";
    if (std::filesystem::exists(p_app_user)) {
        return p_app_user;
    }

    // Default: write and read from trophies/trophies.log
    return p_app_trophies;
}

void LauncherUI::RefreshTrophies() {
    for (auto& st : trophy_states_) {
        st.unlocked = false;
        st.timestamp = 0;
    }

    auto parse_log_file = [this](const std::filesystem::path& p) {
        if (!std::filesystem::exists(p)) return;
        std::ifstream file(p);
        if (!file.is_open()) return;
        std::string line;
        while (std::getline(file, line)) {
            if (line.empty()) continue;
            std::istringstream iss(line);
            int id = -1;
            int64_t ts = 0;
            if (iss >> id) {
                iss >> ts;
                if (id >= 0 && id < rc::trophy::TOTAL_TROPHIES) {
                    trophy_states_[id].unlocked = true;
                    if (trophy_states_[id].timestamp == 0 || (ts > 0 && ts < trophy_states_[id].timestamp)) {
                        trophy_states_[id].timestamp = ts;
                    }
                }
            }
        }
    };

    std::filesystem::path primary_log = GetTrophiesLogPath();
    parse_log_file(primary_log);

    // Also check and merge legacy locations
    std::vector<std::filesystem::path> extra_candidates = {
        app_dir_ / "user" / "trophies.log",
        app_dir_ / "trophies.log",
        std::filesystem::path("trophies/trophies.log"),
        app_dir_ / "trophies" / "trophies.log"
    };
    if (!config_.user_dir.empty()) {
        std::filesystem::path u(config_.user_dir);
        if (u.is_relative()) u = app_dir_ / u;
        extra_candidates.push_back(u / "trophies.log");
        extra_candidates.push_back(u / "trophies" / "trophies.log");
    }
    for (const auto& cp : extra_candidates) {
        if (cp != primary_log) {
            parse_log_file(cp);
        }
    }

    bool unlocked_arr[rc::trophy::TOTAL_TROPHIES];
    for (int i = 0; i < rc::trophy::TOTAL_TROPHIES; ++i) {
        unlocked_arr[i] = trophy_states_[i].unlocked;
    }

    if (rc::trophy::IsPlatinumDue(unlocked_arr)) {
        trophy_states_[rc::trophy::PLATINUM_ID].unlocked = true;
        if (trophy_states_[rc::trophy::PLATINUM_ID].timestamp == 0) {
            int64_t max_ts = 0;
            for (int i = 1; i < rc::trophy::TOTAL_TROPHIES; ++i) {
                if (trophy_states_[i].timestamp > max_ts) {
                    max_ts = trophy_states_[i].timestamp;
                }
            }
            trophy_states_[rc::trophy::PLATINUM_ID].timestamp = max_ts;
        }
    }

    unlocked_count_ = 0;
    count_p_ = 0;
    count_g_ = 0;
    count_s_ = 0;
    count_b_ = 0;

    for (int i = 0; i < rc::trophy::TOTAL_TROPHIES; ++i) {
        if (trophy_states_[i].unlocked) {
            unlocked_count_++;
            const auto* def = rc::trophy::GetTrophy(config_.language, i);
            char g = def ? def->grade : 'B';
            if (g == 'P') count_p_++;
            else if (g == 'G') count_g_++;
            else if (g == 'S') count_s_++;
            else if (g == 'B') count_b_++;
        }
    }
}

void LauncherUI::CheckTrophiesRefresh(bool force) {
    auto now = std::chrono::steady_clock::now();
    if (!force) {
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_trophy_refresh_).count() < 1000) {
            return;
        }
    }
    last_trophy_refresh_ = now;
    RefreshTrophies();
}

void LauncherUI::ResetTrophyProgress() {
    std::vector<std::filesystem::path> targets = {
        GetTrophiesLogPath(),
        app_dir_ / "trophies" / "trophies.log",
        std::filesystem::path("trophies/trophies.log"),
        app_dir_ / "user" / "trophies.log",
        app_dir_ / "trophies.log"
    };
    if (!config_.user_dir.empty()) {
        std::filesystem::path u(config_.user_dir);
        if (u.is_relative()) u = app_dir_ / u;
        targets.push_back(u / "trophies" / "trophies.log");
        targets.push_back(u / "trophies.log");
    }
    std::filesystem::path game_p(config_.game_path);
    if (!game_p.empty()) {
        if (game_p.is_relative()) game_p = app_dir_ / game_p;
        targets.push_back(game_p / "trophies" / "trophies.log");
        targets.push_back(game_p.parent_path() / "trophies" / "trophies.log");
    }

    std::error_code ec;
    for (const auto& p : targets) {
        if (std::filesystem::exists(p, ec)) {
            std::filesystem::remove(p, ec);
        }
    }

    RefreshTrophies();

    std::string t = GetCurrentTimeString();
    process_manager_.AppendLog("[" + t + "] [Trophies] All unlocked trophy progress has been deleted.");
}

// =============================================================================
// TAB: TROPHIES
// =============================================================================
void LauncherUI::RenderTrophiesTab() {
    CheckTrophiesRefresh(false);
    static bool s_open_reset_modal = false;

    // Top Overview Panel
    BeginSectionPanel("TrophiesOverviewPanel", "TROPHIES & ACHIEVEMENTS", nullptr);

    int unlocked = unlocked_count_;
    int total = rc::trophy::TOTAL_TROPHIES;
    float pct = (total > 0) ? static_cast<float>(unlocked) / static_cast<float>(total) : 0.0f;
    int pct_int = static_cast<int>(pct * 100.0f + 0.5f);

    // Progress text & bar
    if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
    ImGui::Text("Unlocked: %d / %d (%d%%)", unlocked, total, pct_int);
    ImGui::PopStyleColor();
    if (LauncherFonts::Regular) ImGui::PopFont();

    ImGui::Dummy(ImVec2(0, 4.0f));

    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, UITheme::ColorCyan());
    ImGui::PushStyleColor(ImGuiCol_FrameBg, UITheme::BgInput());
    ImGui::ProgressBar(pct, ImVec2(-1.0f, 10.0f), "");
    ImGui::PopStyleColor(2);

    ImGui::Dummy(ImVec2(0, 8.0f));

    // Custom Button with exact mathematical text centering and clean tooltip
    auto DrawCustomButton = [](const char* id, const char* label, ImVec2 pos, ImVec2 size,
                               ImU32 bg_col, ImU32 bg_hover, ImU32 border_col, ImU32 text_col,
                               ImFont* font, const char* tooltip) -> bool {
        ImGui::SetCursorScreenPos(pos);
        ImGui::InvisibleButton(id, size);
        bool clicked = ImGui::IsItemClicked();
        bool hovered = ImGui::IsItemHovered();

        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), hovered ? bg_hover : bg_col);
        dl->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y), border_col);

        if (font) ImGui::PushFont(font);
        ImVec2 txt_sz = ImGui::CalcTextSize(label);
        ImVec2 txt_pos(
            pos.x + (size.x - txt_sz.x) * 0.5f,
            pos.y + (size.y - txt_sz.y) * 0.5f
        );
        dl->AddText(txt_pos, text_col, label);
        if (font) ImGui::PopFont();

        if (hovered && tooltip && *tooltip) {
            ImGui::SetTooltip("%s", tooltip);
        }
        return clicked;
    };

    // Badges counters
    auto DrawBadgeCounter = [](const char* grade_name, int count, int grade_total, ImU32 col, ImU32 bg_col) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        char txt[64];
        snprintf(txt, sizeof(txt), "%s %d/%d", grade_name, count, grade_total);

        ImVec2 p = ImGui::GetCursorScreenPos();
        ImVec2 txt_sz;
        if (LauncherFonts::Small) {
            ImGui::PushFont(LauncherFonts::Small);
            txt_sz = ImGui::CalcTextSize(txt);
            ImGui::PopFont();
        } else {
            txt_sz = ImGui::CalcTextSize(txt);
        }

        float box_w = txt_sz.x + 16.0f;
        float box_h = 24.0f;

        dl->AddRectFilled(p, ImVec2(p.x + box_w, p.y + box_h), bg_col);
        dl->AddRect(p, ImVec2(p.x + box_w, p.y + box_h), col);
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        dl->AddText(ImVec2(p.x + 8.0f, p.y + (box_h - txt_sz.y) * 0.5f), col, txt);
        if (LauncherFonts::Small) ImGui::PopFont();

        ImGui::Dummy(ImVec2(box_w, box_h));
    };

    DrawBadgeCounter("Platinum", count_p_, 1, IM_COL32(108, 226, 255, 255), IM_COL32(18, 38, 48, 255));
    ImGui::SameLine(0, 8.0f);
    DrawBadgeCounter("Gold", count_g_, 2, IM_COL32(255, 215, 0, 255), IM_COL32(48, 40, 12, 255));
    ImGui::SameLine(0, 8.0f);
    DrawBadgeCounter("Silver", count_s_, 14, IM_COL32(192, 192, 192, 255), IM_COL32(36, 36, 36, 255));
    ImGui::SameLine(0, 8.0f);
    DrawBadgeCounter("Bronze", count_b_, 30, IM_COL32(205, 127, 50, 255), IM_COL32(42, 28, 16, 255));

    // Reset Progress Button (right-aligned in badge row)
    float reset_btn_w = 116.0f;
    float reset_btn_h = 24.0f;
    float avail_w = ImGui::GetContentRegionAvail().x;
    if (avail_w > reset_btn_w + 10.0f) {
        ImGui::SameLine(ImGui::GetCursorPosX() + avail_w - reset_btn_w);
    } else {
        ImGui::SameLine(0, 16.0f);
    }
    ImVec2 reset_pos = ImGui::GetCursorScreenPos();
    if (DrawCustomButton("##ResetTrophiesBtn", "Reset Progress", reset_pos, ImVec2(reset_btn_w, reset_btn_h),
                         IM_COL32(45, 22, 22, 255), IM_COL32(75, 28, 28, 255),
                         IM_COL32(140, 50, 50, 255), IM_COL32(255, 120, 120, 255),
                         LauncherFonts::Small, "Erase all unlocked trophy progress and reset to zero")) {
        s_open_reset_modal = true;
    }

    ImGui::Dummy(ImVec2(0, 10.0f));

    // Filter Buttons
    auto DrawFilterBtn = [this](const char* label, TrophyFilter filter_val, float btn_w) {
        bool is_sel = (trophy_filter_ == filter_val);
        float btn_h = 28.0f;
        ImVec2 p = ImGui::GetCursorScreenPos();

        ImGui::InvisibleButton(label, ImVec2(btn_w, btn_h));
        bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemClicked()) {
            trophy_filter_ = filter_val;
        }

        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImU32 bg_col = is_sel ? IM_COL32(0, 210, 255, 255) : (hovered ? IM_COL32(51, 51, 51, 255) : IM_COL32(33, 33, 33, 255));
        ImU32 border_col = is_sel ? IM_COL32(0, 210, 255, 255) : (hovered ? IM_COL32(78, 78, 78, 255) : IM_COL32(56, 56, 56, 255));
        ImU32 text_col = is_sel ? IM_COL32(0, 0, 0, 255) : (hovered ? IM_COL32(255, 255, 255, 255) : IM_COL32(208, 208, 208, 255));

        dl->AddRectFilled(p, ImVec2(p.x + btn_w, p.y + btn_h), bg_col);
        dl->AddRect(p, ImVec2(p.x + btn_w, p.y + btn_h), border_col);

        if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
        ImVec2 txt_sz = ImGui::CalcTextSize(label);
        ImVec2 txt_pos(
            p.x + (btn_w - txt_sz.x) * 0.5f,
            p.y + (btn_h - txt_sz.y) * 0.5f
        );
        dl->AddText(txt_pos, text_col, label);
        if (LauncherFonts::Regular) ImGui::PopFont();
    };

    float row_y = ImGui::GetCursorPosY();

    DrawFilterBtn("All", TrophyFilter::All, 72.0f);
    ImGui::SameLine(0, 6.0f);
    DrawFilterBtn("Unlocked", TrophyFilter::Unlocked, 100.0f);
    ImGui::SameLine(0, 6.0f);
    DrawFilterBtn("Locked", TrophyFilter::Locked, 86.0f);

    // Search filter input
    ImGui::SameLine(0, 18.0f);
    ImGui::SetCursorPosY(row_y + 1.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, UITheme::BgInput());
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, UITheme::BgInputHover());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, 4.0f));
    ImGui::SetNextItemWidth(220.0f);
    ImGui::InputTextWithHint("##TrophySearch", "Search trophy name...", trophy_search_buf_, sizeof(trophy_search_buf_));
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(3);

    // Show Hidden Checkbox
    ImGui::SameLine(0, 18.0f);
    ImGui::SetCursorPosY(row_y + 4.0f);
    ImGui::PushStyleColor(ImGuiCol_CheckMark, UITheme::ColorCyan());
    ImGui::Checkbox("Show Hidden Trophies", &show_hidden_trophies_);
    ImGui::PopStyleColor();

    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 4.0f));

    // Scrollable Trophy List (clean 8px card spacing)
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 8.0f));
    ImGui::BeginChild("TrophyListScroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_None);

    int visible_count = 0;

    for (int i = 0; i < rc::trophy::TOTAL_TROPHIES; ++i) {
        const rc::trophy::TrophyDef* def = rc::trophy::GetTrophy(config_.language, i);
        if (!def) continue;

        bool is_unlocked = trophy_states_[i].unlocked;
        int64_t unlock_ts = trophy_states_[i].timestamp;

        // Filter: All / Unlocked / Locked
        if (trophy_filter_ == TrophyFilter::Unlocked && !is_unlocked) continue;
        if (trophy_filter_ == TrophyFilter::Locked && is_unlocked) continue;

        // Title & Description resolution
        std::string title;
        std::string desc;
        if (is_unlocked) {
            title = def->name;
            desc = def->desc;
        } else {
            if (def->hidden && !show_hidden_trophies_) {
                title = "Hidden Trophy";
                desc = "This is a secret trophy. Keep playing to uncover it.";
            } else {
                title = def->name;
                desc = def->desc;
            }
        }

        // Search text filter
        if (trophy_search_buf_[0] != '\0') {
            if (!CaseInsensitiveFind(title, trophy_search_buf_)) {
                continue;
            }
        }

        visible_count++;

        ImGui::PushID(i);

        float card_w = ImGui::GetContentRegionAvail().x;
        ImVec2 p = ImGui::GetCursorScreenPos();

        float pad_x = 14.0f;
        float badge_w = 78.0f;
        float badge_h = 22.0f;
        float text_offset_x = pad_x + badge_w + 14.0f;
        float right_pad = 16.0f;

        std::string status_str;
        std::string time_str;
        if (is_unlocked) {
            status_str = "[UNLOCKED]";
            time_str = FormatTrophyTimestamp(unlock_ts);
        } else {
            status_str = "[LOCKED]";
        }

        float wrap_w = card_w - text_offset_x - right_pad;
        if (wrap_w < 100.0f) wrap_w = 100.0f;

        float card_h = 76.0f;
        if (LauncherFonts::Small) {
            ImVec2 desc_sz = LauncherFonts::Small->CalcTextSizeA(14.5f, FLT_MAX, wrap_w, desc.c_str());
            float needed_h = 40.0f + desc_sz.y + 12.0f;
            if (needed_h > card_h) card_h = needed_h;
        }

        ImGui::InvisibleButton("CardBtn", ImVec2(card_w, card_h));
        bool is_hovered = ImGui::IsItemHovered();

        ImDrawList* dl = ImGui::GetWindowDrawList();

        ImU32 bg_col;
        ImU32 border_col;
        if (is_unlocked) {
            bg_col = is_hovered ? IM_COL32(36, 42, 40, 255) : IM_COL32(30, 35, 33, 255);
            border_col = is_hovered ? IM_COL32(75, 130, 95, 255) : IM_COL32(48, 68, 56, 255);
            if (def->grade == 'P') {
                border_col = is_hovered ? IM_COL32(108, 226, 255, 255) : IM_COL32(50, 110, 135, 255);
            }
        } else {
            bg_col = is_hovered ? IM_COL32(35, 35, 35, 255) : IM_COL32(28, 28, 28, 255);
            border_col = is_hovered ? IM_COL32(68, 68, 68, 255) : IM_COL32(46, 46, 46, 255);
        }

        dl->AddRectFilled(p, ImVec2(p.x + card_w, p.y + card_h), bg_col);
        dl->AddRect(p, ImVec2(p.x + card_w, p.y + card_h), border_col);

        // Grade Badge
        const char* grade_name = GetTrophyGradeName(def->grade);
        ImU32 grade_col = GetTrophyGradeColor(def->grade);
        ImU32 badge_bg = IM_COL32(24, 24, 24, 255);
        if (def->grade == 'P') badge_bg = IM_COL32(18, 38, 48, 255);
        else if (def->grade == 'G') badge_bg = IM_COL32(48, 40, 12, 255);
        else if (def->grade == 'S') badge_bg = IM_COL32(36, 36, 36, 255);
        else if (def->grade == 'B') badge_bg = IM_COL32(42, 28, 16, 255);

        ImVec2 badge_p(p.x + pad_x, p.y + 11.0f);
        dl->AddRectFilled(badge_p, ImVec2(badge_p.x + badge_w, badge_p.y + badge_h), badge_bg);
        dl->AddRect(badge_p, ImVec2(badge_p.x + badge_w, badge_p.y + badge_h), grade_col);

        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImVec2 badge_txt_sz = ImGui::CalcTextSize(grade_name);
        dl->AddText(ImVec2(badge_p.x + (badge_w - badge_txt_sz.x) * 0.5f, badge_p.y + (badge_h - badge_txt_sz.y) * 0.5f), grade_col, grade_name);
        if (LauncherFonts::Small) ImGui::PopFont();

        // Right status block (calculate position first so title does not collide)
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImVec2 status_sz = ImGui::CalcTextSize(status_str.c_str());
        ImVec2 time_sz = time_str.empty() ? ImVec2(0, 0) : ImGui::CalcTextSize(time_str.c_str());
        float total_st_w = status_sz.x + (time_str.empty() ? 0.0f : (time_sz.x + 8.0f));

        float st_x = p.x + card_w - right_pad - total_st_w;
        float st_y = p.y + 13.0f;

        if (is_unlocked) {
            dl->AddText(ImVec2(st_x, st_y), IM_COL32(63, 185, 80, 255), status_str.c_str());
            if (!time_str.empty()) {
                dl->AddText(ImVec2(st_x + status_sz.x + 8.0f, st_y), IM_COL32(140, 140, 140, 255), time_str.c_str());
            }
        } else {
            dl->AddText(ImVec2(st_x, st_y), IM_COL32(140, 140, 140, 255), status_str.c_str());
        }
        if (LauncherFonts::Small) ImGui::PopFont();

        // Trophy Title
        ImU32 title_col;
        if (is_unlocked) {
            title_col = IM_COL32(255, 255, 255, 255);
        } else {
            title_col = (def->hidden && !show_hidden_trophies_) ? IM_COL32(140, 140, 140, 255) : IM_COL32(208, 208, 208, 255);
        }

        float max_title_w = st_x - (p.x + text_offset_x) - 10.0f;
        if (max_title_w < 50.0f) max_title_w = 50.0f;

        if (LauncherFonts::Regular) {
            dl->AddText(LauncherFonts::Regular, 18.0f, ImVec2(p.x + text_offset_x, p.y + 12.0f), title_col, title.c_str(), nullptr, max_title_w);
        } else {
            dl->AddText(ImVec2(p.x + text_offset_x, p.y + 12.0f), title_col, title.c_str());
        }

        // Description
        ImU32 desc_col = is_unlocked ? IM_COL32(200, 200, 200, 255) : IM_COL32(140, 140, 140, 255);
        if (LauncherFonts::Small) {
            dl->AddText(LauncherFonts::Small, 14.5f, ImVec2(p.x + text_offset_x, p.y + 38.0f), desc_col, desc.c_str(), nullptr, wrap_w);
        } else {
            dl->AddText(ImVec2(p.x + text_offset_x, p.y + 38.0f), desc_col, desc.c_str());
        }

        ImGui::PopID();
    }

    if (visible_count == 0) {
        ImGui::Dummy(ImVec2(0, 20.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextUnformatted("No trophies match the current filter or search criteria.");
        ImGui::PopStyleColor();
    }

    ImGui::EndChild();
    ImGui::PopStyleVar();

    // -------------------------------------------------------------------------
    // POPUP MODAL: Confirmation for Reset Trophy Progress
    // -------------------------------------------------------------------------
    if (s_open_reset_modal) {
        ImGui::OpenPopup("Reset Trophy Progress?");
        s_open_reset_modal = false;
    }

    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

    ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(24, 24, 28, 255));
    ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(180, 50, 50, 255));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f, 20.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);

    if (ImGui::BeginPopupModal("Reset Trophy Progress?", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 90, 90, 255));
        if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
        ImGui::TextUnformatted("WARNING: Irreversible Action");
        if (LauncherFonts::Regular) ImGui::PopFont();
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0, 8.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
        ImGui::TextWrapped("Are you sure you want to delete all unlocked trophy progress?\n\nThis will permanently erase your trophy log and reset all 47 trophies back to locked state.");
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0, 14.0f));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, 10.0f));

        float btn_h = 32.0f;
        float btn_w1 = 140.0f;
        float btn_w2 = 100.0f;

        ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(170, 40, 40, 255));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(210, 50, 50, 255));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(140, 30, 30, 255));
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 255, 255, 255));
        if (ImGui::Button("Yes, Delete All", ImVec2(btn_w1, btn_h))) {
            ResetTrophyProgress();
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor(4);

        ImGui::SameLine(0, 12.0f);

        ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(45, 45, 45, 255));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(65, 65, 65, 255));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(35, 35, 35, 255));
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(220, 220, 220, 255));
        if (ImGui::Button("Cancel", ImVec2(btn_w2, btn_h))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor(4);

        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

// =============================================================================
// TAB 4: MANUAL EDIT (File Overrides & Custom Launch Command Line)
// =============================================================================
void LauncherUI::RenderManualEditTab() {
    // 1. Applied Game File & Engine Modifications List
    BeginSectionPanel("AppliedFilesPanel", "ACTIVE CONFIGURATION & MODIFICATION TARGETS",
        "Overview of all active engine features, current values, and which game file or launch parameter they modify:");

    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8.0f, 2.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f, 2.0f));
    if (ImGui::BeginTable("ActiveSettingsTable", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Feature / Setting", ImGuiTableColumnFlags_WidthFixed, 200.0f);
        ImGui::TableSetupColumn("Active Value", ImGuiTableColumnFlags_WidthFixed, 220.0f);
        ImGui::TableSetupColumn("Target Location", ImGuiTableColumnFlags_WidthFixed, 190.0f);
        ImGui::TableSetupColumn("Applied Rule / Parameter", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        auto Row = [](const char* feat, const char* val, const char* target_file, bool is_file, const char* rule) {
            ImGui::TableNextRow(0, 18.0f);
            if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);

            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(feat);

            ImGui::TableSetColumnIndex(1);
            ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
            ImGui::TextUnformatted(val);
            ImGui::PopStyleColor();

            ImGui::TableSetColumnIndex(2);
            if (is_file) {
                ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
                ImGui::Text("[FILE] %s", target_file);
                ImGui::PopStyleColor();
            } else {
                ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
                ImGui::TextUnformatted(target_file);
                ImGui::PopStyleColor();
            }

            ImGui::TableSetColumnIndex(3);
            ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorGreen());
            ImGui::TextUnformatted(rule);
            ImGui::PopStyleColor();

            if (LauncherFonts::Small) ImGui::PopFont();
        };

        // 1. Frame Rate
        Row("Frame Rate Target",
            config_.graphics.force_60fps ? "60 FPS (Forced Unlocked)" : "30 FPS (PS4 Base Capped)",
            "pkg_settings.set", true,
            config_.graphics.force_60fps ? "Game.Force60FPS = true" : "Game.Force60FPS = false");

        // 2. Motion Blur
        Row("Motion Blur",
            config_.graphics.motion_blur ? "Enabled" : "Disabled",
            "pkg_settings.set", true,
            config_.graphics.motion_blur ? "MotionBlurEnable = true" : "MotionBlurEnable = false");

        // 3. PS4 Hardware Target (Neo Mode)
        bool is_neo = (config_.graphics.resolution_mode == "1440p_neo");
        Row("PS4 Hardware Target",
            is_neo ? "PS4 Pro (Neo) - 1440p Native" : "PS4 Base Model",
            "Environment Variable", false,
            is_neo ? "RC_NEO_MODE=1" : "(Base PS4: RC_NEO_MODE=0)");

        // 4. Direct Memory Budget
        std::string dmem_val = std::to_string(config_.graphics.direct_memory_gb) + " GiB (" +
                               std::to_string(config_.graphics.direct_memory_gb * 1024) + " MiB)";
        std::string dmem_rule = "RC_DMEM_MB=" + std::to_string(config_.graphics.direct_memory_gb * 1024);
        Row("Direct Memory Budget", dmem_val.c_str(), "Environment Variable", false, dmem_rule.c_str());

        // 5. Allocation Limits
        Row("Allocation Limits",
            config_.graphics.unlock_alloc_limits ? "Unlocked (High-Res / Ultrawide)" : "Standard (PS4 Base Caps)",
            "pkg_settings.set", true,
            config_.graphics.unlock_alloc_limits ? "SystemMemorySize=8192 MB, EnforceLimits=false, XMemGpu=3072 MB"
                                                 : "SystemMemorySize=4608 MB, EnforceLimits=true, XMemGpu=1165 MB");

        // 4. Internal Framebuffer
        std::string res_val = config_.graphics.resolution_mode;
        std::string res_target = "commandline.txt";
        bool res_is_file = true;
        std::string res_rule = "(PS4 Base 1080p native)";
        if (config_.graphics.resolution_mode == "1440p_neo") {
            res_val = "1440p (Native PS4 Pro)";
            res_target = "Environment Variable";
            res_is_file = false;
            res_rule = "RC_NEO_MODE=1 (PS4 Pro Mode)";
        } else if (config_.graphics.resolution_mode == "1080p") {
            res_val = "1080p (Native 1920x1080)";
            res_rule = "(PS4 Base 1080p native)";
        } else if (config_.graphics.resolution_mode == "900p") {
            res_val = "900p (Native 1600x900)";
            res_rule = "-framebuffer 900";
        } else if (config_.graphics.resolution_mode == "720p") {
            res_val = "720p (Steam Deck Native)";
            res_rule = "-framebuffer 720";
        } else if (config_.graphics.resolution_mode == "480p") {
            res_val = "480p (Performance)";
            res_rule = "-framebuffer 480";
        } else if (config_.graphics.resolution_mode == "240p") {
            res_val = "240p (Retro / Low)";
            res_rule = "-framebuffer 240";
        }
        Row("Internal Framebuffer", res_val.c_str(), res_target.c_str(), res_is_file, res_rule.c_str());

        // 4. Bloom Post-Process
        Row("Bloom Effect",
            config_.graphics.disable_bloom ? "Disabled (-no_bloom)" : "Enabled (Default)",
            "commandline.txt", true,
            config_.graphics.disable_bloom ? "-no_bloom" : "(Engine default bloom enabled)");

        // 5. Texture Streaming
        Row("Texture Streaming",
            config_.graphics.cap_texture_streaming ? "Capped (<=4GB VRAM)" : "Dynamic Streaming (Default)",
            "commandline.txt", true,
            config_.graphics.cap_texture_streaming ? "-disable_texture_streaming" : "(Engine default dynamic streaming)");

        // 5b. Skip Intro
        Row("Skip Intro",
            config_.graphics.skip_intro ? "Skipped (#-legal)" : "Enabled (-legal)",
            "commandline.txt", true,
            config_.graphics.skip_intro ? "#-legal" : "-legal");

        // 6. Binary Patches
        Row("Game Patches",
            config_.graphics.use_binary_patches ? "Enabled (TOML Engine)" : "Clean (--no-patches)",
            "Launch Parameter", false,
            config_.graphics.use_binary_patches ? "--patches patches" : "--no-patches");

        // 7. Fullscreen Display
        Row("Display Mode",
            config_.graphics.fullscreen ? "Exclusive Fullscreen" : "Windowed",
            "Environment Variable", false,
            config_.graphics.fullscreen ? "RC_FULLSCREEN=1" : "(Default windowed: 0)");

        // 8. Window Dimensions
        std::string win_val = std::to_string(config_.graphics.window_width) + "x" + std::to_string(config_.graphics.window_height);
        std::string win_rule = "RC_WINDOW_WIDTH=" + std::to_string(config_.graphics.window_width) + ", RC_WINDOW_HEIGHT=" + std::to_string(config_.graphics.window_height);
        Row("Window Dimensions", win_val.c_str(), "Environment Variable", false, win_rule.c_str());

        // 9. Internal Render Size
        std::string int_val = std::to_string(config_.graphics.internal_width) + "x" + std::to_string(config_.graphics.internal_height);
        std::string int_rule = "RC_INTERNAL_WIDTH=" + std::to_string(config_.graphics.internal_width) + ", RC_INTERNAL_HEIGHT=" + std::to_string(config_.graphics.internal_height);
        Row("Internal Render Size", int_val.c_str(), "Environment Variable", false, int_rule.c_str());

        // 10. Mouse Look Controls
        std::ostringstream sens_ss;
        sens_ss << std::fixed << std::setprecision(2) << config_.controls.mouse_sensitivity;
        std::string mouse_val = config_.controls.mouse_look
            ? (std::string(config_.controls.mouse_raw ? "Raw 1:1" : "Stick Emu") + " (Sens: " + sens_ss.str() + "x)")
            : "Disabled";
        std::string mouse_rule = config_.controls.mouse_look
            ? (std::string("RC_MOUSE_LOOK=1, RC_MOUSE_RAW=") + (config_.controls.mouse_raw ? "1" : "0") +
               ", RC_MOUSE_SENSITIVITY=" + sens_ss.str())
            : "RC_MOUSE_LOOK=0";
        Row("Mouse Look", mouse_val.c_str(), "Environment Variable", false, mouse_rule.c_str());

        // 11. Game Language
        std::string lang_name = "English (US) (1)";
        for (int i = 0; i < kLanguageCount; ++i) {
            if (config_.language == kLanguages[i].id) {
                lang_name = kLanguages[i].name;
                break;
            }
        }
        std::string lang_rule = "RC_LANGUAGE=" + std::to_string(config_.language);
        Row("Game Language", lang_name.c_str(), "Environment Variable", false, lang_rule.c_str());

        // 12. Experimental Occlusion Freeze
        Row("Occlude All Lights",
            config_.experimental.occlude_all ? "Active (Freeze ZpassDone)" : "Disabled (Default)",
            "Environment Variable", false,
            config_.experimental.occlude_all ? "RC_OCCLUDE_ALL=1" : "(Default disabled: 0)");

        // 13. Experimental Red Zone AOT
        Row("Red Zone Protection",
            config_.experimental.red_zone ? "Active (Intel 11th+ Gen)" : "Disabled (Default, Fast)",
            "Environment Variable", false,
            config_.experimental.red_zone ? "RC_RED_ZONE=1" : "(Default disabled: 0)");

        // 14. Experimental Synchronous Linear Readbacks
        Row("Synchronous Readbacks",
            config_.experimental.sync_readbacks ? "Active (RC_READBACK_LINEAR_ASYNC=0)" : "Disabled (Default Async, Fast)",
            "Environment Variable", false,
            config_.experimental.sync_readbacks ? "RC_READBACK_LINEAR_ASYNC=0" : "(Default async: 1)");

        // 15. VBLANK Pacing
        Row("VBLANK Pacing",
            config_.graphics.disable_vblank ? "Disabled (Event-driven PC frametime)" : "Enabled (60 Hz)",
            "Environment Variable", false,
            config_.graphics.disable_vblank ? "RC_VBLANK_HZ=0" : "(Default: 60)");

        // 16. FPS Limit
        std::string fps_lim_val = (config_.graphics.fps_limit > 0)
            ? (std::to_string(config_.graphics.fps_limit) + " FPS")
            : "Uncapped";
        std::string fps_lim_rule = "RC_FPS_LIMIT=" + std::to_string(config_.graphics.fps_limit > 0 ? config_.graphics.fps_limit : 0);
        Row("FPS Limit", fps_lim_val.c_str(), "Environment Variable", false, fps_lim_rule.c_str());

        // 16b. Present Mode
        const bool is_fifo = (config_.graphics.present_mode == "Fifo");
        Row("Present Mode",
            is_fifo ? "Fifo (Strict V-Sync)" : "Mailbox (Low-Latency V-Sync, Default)",
            "Environment Variable", false,
            is_fifo ? "RC_PRESENT_MODE=Fifo" : "(Default: Mailbox)");

        // 16c. FidelityFX FSR 3.1.4
        const int fsr3_sharp = std::clamp(config_.graphics.fsr3_sharpness, 0, 100);
        std::string fsr3_val = config_.graphics.fsr3
            ? ("Enabled (RCAS: " + std::to_string(fsr3_sharp) + "%)")
            : "Disabled (Default Native TAA)";
        std::string fsr3_rule = config_.graphics.fsr3
            ? ("RC_FSR3=1, RC_FSR3_SHARPNESS=" + std::to_string(fsr3_sharp))
            : "(Default disabled: 0)";
        Row("FidelityFX FSR 3.1.4", fsr3_val.c_str(), "Environment Variable", false, fsr3_rule.c_str());

        // 17. Async Vulkan Backend
        Row("Async Vulkan Backend",
            config_.graphics.vk_backend ? "Enabled (VkBackend Worker)" : "Disabled (Default Sync)",
            "Environment Variable", false,
            config_.graphics.vk_backend ? "RC_VK_BACKEND=1" : "(Default disabled: 0)");

        // 18. Async CP-Cache Pipeline
        Row("Async CP-Cache Pipeline",
            config_.graphics.cp_async ? "Enabled (CacheWorker Thread)" : "Disabled (Default Sync)",
            "Environment Variable", false,
            config_.graphics.cp_async ? "RC_CP_ASYNC=1" : "(Default disabled: 0)");

        // 19. Startup Shader Precompilation
        Row("Startup Precompilation",
            config_.graphics.precompile_shaders ? "Enabled (Default)" : "Disabled",
            "Environment Variable", false,
            config_.graphics.precompile_shaders
                ? (config_.graphics.rebuild_shader_cache_once ? "RC_PRECOMPILE=1, RC_PRECOMPILE_FORCE=1 (Next Play)" : "(Default enabled: 1)")
                : "RC_PRECOMPILE=0");

        // 20. Async Shader Compilation
        Row("Async Shader Compilation",
            config_.graphics.async_shaders ? "Enabled (Default Background)" : "Disabled (Sync Compile)",
            "Environment Variable", false,
            config_.graphics.async_shaders ? "(Default enabled: 1)" : "RC_ASYNC_SHADERS=0");

        // 21. Master Audio Volume
        std::string vol_val = std::to_string(config_.audio.volume) + "%";
        std::string vol_rule = "RC_AUDIO_VOLUME=" + std::to_string(config_.audio.volume);
        Row("Master Audio Volume", vol_val.c_str(), "Environment Variable", false, vol_rule.c_str());

        ImGui::EndTable();
    }
    ImGui::PopStyleVar(2);

    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 10.0f));

    // 2. Launch Command Line (Editable) - Auto-proportioned, compact input
    BeginSectionPanel("CmdEditPanel", "LAUNCH COMMAND LINE (EDITABLE)", nullptr);

    // Section Action Bar: Copy Command + Reset to Generated Button
    ImGui::BeginGroup();
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);

    if (config_.manual_override.enabled) {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorWarn());
        ImGui::TextUnformatted("[!] CUSTOM COMMAND LINE ACTIVE (Manual edit mode - engine settings auto-sync paused)");
        ImGui::PopStyleColor();
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorGreen());
        ImGui::TextUnformatted("[OK] COMMAND LINE SYNCHRONIZED (Generated automatically from current Settings)");
        ImGui::PopStyleColor();
    }

    ImGui::SameLine();
    float copy_w = 110.0f;
    float reset_w = 150.0f;
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - copy_w - reset_w - 30.0f);

    if (copy_feedback_timer_ > 0.0f) {
        ImGui::PushStyleColor(ImGuiCol_Button, UITheme::ColorGreen());
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(0, 0, 0, 255));
        ImGui::Button("Copied!", ImVec2(copy_w, 26.0f));
        ImGui::PopStyleColor(2);
    } else {
        if (ImGui::Button("Copy Command", ImVec2(copy_w, 26.0f))) {
            SDL_SetClipboardText(manual_command_buf_);
            copy_feedback_timer_ = 2.0f;
        }
    }

    ImGui::SameLine(0, 8);
    if (ImGui::Button("Reset to Generated", ImVec2(reset_w, 26.0f))) {
        config_.manual_override.enabled = false;
        config_.manual_override.custom_command.clear();
        UpdateManualCommandFromConfig();
        SaveConfig();
        process_manager_.AppendLog("[" + GetCurrentTimeString() + "] [Launcher] Manual override reset: restored auto-generated command line.");
    }

    if (LauncherFonts::Small) ImGui::PopFont();
    ImGui::EndGroup();

    ImGui::Dummy(ImVec2(0, 4));

    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
    ImGui::TextUnformatted("Directly customize the process execution string. You can append custom engine flags or imports:");
    ImGui::PopStyleColor();
    if (LauncherFonts::Small) ImGui::PopFont();

    ImGui::Dummy(ImVec2(0, 6));

    // Proportional multiline input (64px height - fits 2-3 lines comfortably)
    float input_h = 64.0f;

    ImGui::PushStyleColor(ImGuiCol_FrameBg, UITheme::BgConsole());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderBright());
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    if (ImGui::InputTextMultiline("##ManualCmd", manual_command_buf_, sizeof(manual_command_buf_), ImVec2(-1, input_h))) {
#if defined(_WIN32)
        bool is_win = true;
#else
        bool is_win = false;
#endif
        std::string generated = ProcessManager::GenerateCommandLine(config_, is_win, true);
        if (std::string(manual_command_buf_) != generated) {
            if (!config_.manual_override.enabled) {
                config_.manual_override.enabled = true;
                process_manager_.AppendLog("[" + GetCurrentTimeString() + "] [Launcher] Manual edit: launch command line customized by user.");
            }
            config_.manual_override.custom_command = manual_command_buf_;
        } else {
            config_.manual_override.enabled = false;
            config_.manual_override.custom_command.clear();
        }
        SaveConfig();
    }
    if (LauncherFonts::Small) ImGui::PopFont();
    ImGui::PopStyleColor(2);

    EndSectionPanel();
}

// =============================================================================
// TAB 5: GAME SETUP (Game Directory & Native Preparation)
// =============================================================================
void LauncherUI::RenderGameSetupTab() {
    // 1. Game Directory Panel
    BeginSectionPanel("GameDirPanel", "GAME DIRECTORY (CUSA01073 / CUSA01047)", nullptr);

    float browse_folder_w = 160.0f;
    float browse_file_w = 170.0f;
    float input_w = ImGui::GetContentRegionAvail().x - browse_folder_w - browse_file_w - 24.0f;

    ImGui::SetNextItemWidth(input_w > 200.0f ? input_w : 200.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f, 8.0f));
    if (ImGui::InputText("##GamePathInput", game_path_buf_, sizeof(game_path_buf_))) {
        config_.game_path = game_path_buf_;
        UpdateManualCommandFromConfig();
        SaveConfig();
    }
    ImGui::PopStyleVar();

    ImGui::SameLine(0, 12);
    ImGui::PushStyleColor(ImGuiCol_Button, UITheme::ColorCyan());
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, UITheme::ColorCyanHover());
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.0f, 0.72f, 0.90f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(0, 0, 0, 255)); // Strict bold black text

    // Browse Folder Button (Native OS Folder Selector via SDL3)
    if (ImGui::Button("Browse Folder...", ImVec2(browse_folder_w, 38.0f))) {
        std::string def_loc = config_.game_path.empty() ? (app_dir_ / "game").string() : config_.game_path;
        SDL_ShowOpenFolderDialog(OnFolderDialogCallback, this, window_, def_loc.c_str(), false);
    }
    ImGui::PopStyleColor(4);

    ImGui::SameLine(0, 12);
    ImGui::PushStyleColor(ImGuiCol_Button, UITheme::BgCardSub());
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, UITheme::BgInputHover());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());

    // Browse File Button (Select eboot.bin / gamecore.so directly)
    if (ImGui::Button("Select eboot.bin...", ImVec2(browse_file_w, 38.0f))) {
        const SDL_DialogFileFilter filters[] = {
            { "Game Executables (eboot.bin, gamecore.so)", "bin;so;elf;*" },
            { "All Files", "*" }
        };
        std::string def_loc = config_.game_path.empty() ? (app_dir_ / "game").string() : config_.game_path;
        SDL_ShowOpenFileDialog(OnFileDialogCallback, this, window_, filters, 2, def_loc.c_str(), false);
    }
    ImGui::PopStyleColor(4);

    ImGui::Dummy(ImVec2(0, 6));

    // Auto-detection of nearby game candidate installations
    auto candidates = DetectGameInstallations();
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    if (!candidates.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
        ImGui::TextUnformatted("Auto-detected in workspace: ");
        ImGui::PopStyleColor();

        for (const auto& cand : candidates) {
            ImGui::SameLine(0, 8);
            std::string btn_label = "Use: " + cand;
            if (ImGui::Button(btn_label.c_str())) {
                SetGamePath(cand);
            }
        }
        ImGui::SameLine(0, 16);
    }

    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
    ImGui::TextUnformatted("(Or drag & drop CUSA01073 / CUSA01047 / eboot.bin directly onto this window)");
    ImGui::PopStyleColor();
    if (LauncherFonts::Small) ImGui::PopFont();

    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 10.0f));

    // 2. Component Integrity & Preparation Panel
    BeginSectionPanel("PrepAndIntegrityPanel", "PREPARATION & INTEGRITY STATUS", nullptr);

    GameIntegrityInfo info = CheckGameIntegrity(config_.game_path);

    // Top Header & Action Row
    ImGui::BeginGroup();
    if (info.has_core) {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorGreen());
        ImGui::TextUnformatted("gamecore.so detected (Native ELF linked)");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextUnformatted("Native executable image is present and ready for launch.");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();
    } else if (info.has_eboot) {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorOrange());
        ImGui::TextUnformatted("Preparation required! eboot.bin is detected");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextUnformatted("Native image preparation required before launch (click PREPARE GAME NOW).");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorRed());
        ImGui::TextUnformatted("Game files not found in selected directory");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextUnformatted("Please select or drag & drop a valid game folder (CUSA01073 or CUSA01047) containing eboot.bin.");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();
    }
    ImGui::EndGroup();

    ImGui::SameLine();
    float prep_btn_w = info.has_core ? 180.0f : 230.0f;
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - prep_btn_w - 20.0f);

    if (is_preparing_) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.3f, 0.3f, 0.3f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(200, 200, 200, 255));
        ImGui::Button("PREPARING...", ImVec2(prep_btn_w, 38.0f));
        ImGui::PopStyleColor(2);
    } else {
        bool can_prepare = info.has_eboot;
        if (can_prepare) {
            if (!info.has_core) {
                // Highlighted preparation button
                ImGui::PushStyleColor(ImGuiCol_Button, UITheme::ColorOrange());
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, UITheme::ColorOrangeHover());
                ImGui::PushStyleColor(ImGuiCol_Border, UITheme::ColorOrange());
                ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(0, 0, 0, 255));
            } else {
                ImGui::PushStyleColor(ImGuiCol_Button, UITheme::BgCardSub());
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, UITheme::ColorOrange());
                ImGui::PushStyleColor(ImGuiCol_Border, UITheme::ColorOrange());
                ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorOrange());
            }

            const char* prep_label = info.has_core ? "Re-Prepare Game" : "PREPARE GAME NOW";
            if (ImGui::Button(prep_label, ImVec2(prep_btn_w, 38.0f))) {
                is_preparing_ = true;
                prep_log_ = "Starting native image preparation...\n";

                std::filesystem::path full_game_path = info.resolved_path;
                std::filesystem::path target_out_dir = app_dir_;
                std::thread([this, full_game_path, target_out_dir]() {
                    std::string err;
                    auto log_cb = [this](const std::string& msg) {
                        process_manager_.AppendLog("[rc_prepare] " + msg);
                        std::lock_guard<std::mutex> lk(pending_mutex_);
                        prep_log_ += msg + "\n";
                    };

                    bool ok = rc::PrepareGame(full_game_path, target_out_dir, &err, log_cb);
                    if (ok) {
                        process_manager_.AppendLog("[" + GetCurrentTimeString() + "] [Launcher] Native preparation finished successfully! gamecore.so ready.");
                        std::lock_guard<std::mutex> lk(pending_mutex_);
                        prep_log_ += "[SUCCESS] Preparation complete! gamecore.so created successfully.\n";
                    } else {
                        process_manager_.AppendLog("[" + GetCurrentTimeString() + "] [Launcher Prep Error] " + err);
                        std::lock_guard<std::mutex> lk(pending_mutex_);
                        prep_log_ += "[ERROR] " + err + "\n";
                    }
                    is_preparing_ = false;
                }).detach();
            }
            ImGui::PopStyleColor(4);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, UITheme::BgCardSub());
            ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextDisabled());
            ImGui::Button("eboot.bin Missing", ImVec2(prep_btn_w, 38.0f));
            ImGui::PopStyleColor(2);
        }
    }

    ImGui::Dummy(ImVec2(0, 8));

    // Component Status Table (3 clean, high-density rows)
    if (ImGui::BeginTable("IntegrityTable", 2, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("Component", ImGuiTableColumnFlags_WidthFixed, 260);
        ImGui::TableSetupColumn("Status & Details", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        auto RowStatus = [](const char* component, const char* status, ImVec4 col, const char* details = nullptr) {
            ImGui::TableNextRow(0, 28.0f);
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(component);

            ImGui::TableSetColumnIndex(1);
            ImGui::AlignTextToFramePadding();
            ImGui::PushStyleColor(ImGuiCol_Text, col);
            ImGui::TextUnformatted(status);
            ImGui::PopStyleColor();

            if (details) {
                ImGui::SameLine();
                if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
                ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
                ImGui::Text(" (%s)", details);
                ImGui::PopStyleColor();
                if (LauncherFonts::Small) ImGui::PopFont();
            }
        };

        RowStatus("Resolved Folder Path", info.folder_exists ? "Found" : "Not Found",
                  info.folder_exists ? UITheme::ColorGreen() : UITheme::ColorRed(),
                  info.resolved_path.string().c_str());

        std::string eboot_str = info.has_eboot ? ("Found (" + std::to_string(info.eboot_size / (1024 * 1024)) + " MB)") : "Missing";
        std::string core_str = info.has_core ? ("Ready (" + std::to_string(info.core_size / (1024 * 1024)) + " MB)") : "Not Prepared";
        RowStatus("Executable Binaries", (info.has_core && info.has_eboot) ? "Ready" : (info.has_eboot ? "eboot.bin Found" : "Missing"),
                  info.has_core ? UITheme::ColorGreen() : (info.has_eboot ? UITheme::ColorOrange() : UITheme::ColorRed()),
                  (eboot_str + " | " + core_str).c_str());

        std::string assets_str = info.has_asset_archive ? "asset_archive/ OK" : "asset_archive/ Missing";
        std::string cfg_str = (info.has_pkg_settings || info.has_commandline) ? "Config Overrides Active" : "Config Ready";
        RowStatus("Game Assets & Config", info.has_asset_archive ? "Valid" : "Incomplete",
                  info.has_asset_archive ? UITheme::ColorGreen() : UITheme::ColorOrange(),
                  (assets_str + " | " + cfg_str).c_str());

        std::string trophy_status = info.has_trophies ? "Ready" : (info.trophy_icons_count > 0 ? "Partial" : "Not Prepared");
        std::string trophy_detail = std::to_string(info.trophy_icons_count) + " / " + std::to_string(rc::trophy::TOTAL_TROPHIES) + " icons in trophies/icons/";
        RowStatus("Trophy Icons", trophy_status.c_str(),
                  info.has_trophies ? UITheme::ColorGreen() : (info.trophy_icons_count > 0 ? UITheme::ColorOrange() : UITheme::ColorWarn()),
                  trophy_detail.c_str());

        ImGui::EndTable();
    }

    std::string prep_log_copy;
    const bool prep_active = is_preparing_.load();
    {
        std::lock_guard<std::mutex> lk(pending_mutex_);
        prep_log_copy = prep_log_;
    }
    last_is_preparing_ = prep_active;
    last_prep_log_len_ = prep_log_copy.size();

    if (prep_active || !prep_log_copy.empty()) {
        ImGui::Dummy(ImVec2(0, 8));

        float prep_log_h = 130.0f;
        ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgConsole());
        ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
        ImGui::BeginChild("PrepLogChild", ImVec2(0.0f, prep_log_h), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding);
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::TextUnformatted(prep_log_copy.c_str());
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 32.0f) {
            ImGui::SetScrollHereY(1.0f);
        }
        if (LauncherFonts::Small) ImGui::PopFont();
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    }

    EndSectionPanel();
}

} // namespace rc
