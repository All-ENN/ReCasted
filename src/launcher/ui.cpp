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

namespace rc {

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
    { 18, "18 - English (United Kingdom)",  "English (UK)",    "English (UK) (18)" },
    { 19, "19 - Turkish (T\xC3\xBCrk\xC3\xA7\x65)", "Turkish",    "Turkish (19)" },
    { 21, "21 - Arabic",                    "Arabic",          "Arabic (21)" }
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

    status_message_ = "Ready";

    // Initial diagnostic boot logs matching web prototype app.js
    std::string t = GetCurrentTimeString();
    process_manager_.AppendLog("[" + t + "] ReCasted Launcher initialized.");

    auto info = CheckGameIntegrity(config_.game_path);
    if (info.has_core) {
        process_manager_.AppendLog("[" + t + "] Checking " + config_.game_path + ": gamecore.so detected (ELF linked).");
    } else if (info.has_eboot) {
        process_manager_.AppendLog("[" + t + "] Checking " + config_.game_path + ": eboot.bin detected. Preparation required in Game Setup.");
    } else {
        process_manager_.AppendLog("[" + t + "] Warning: Game files not found in " + config_.game_path + ". Use 'Game Setup' tab to locate game.");
    }

    process_manager_.AppendLog("[" + t + "] Platform: Linux / Windows x86-64 (Vulkan GPU translation).");
    std::string preset_desc = "Original 1080p 30 FPS (PS4 Base experience)";
    if (config_.preset == "neo_60") preset_desc = "Neo 60 fps (1440p -> 4K Reconstructed, RC_NEO_MODE=1)";
    else if (config_.preset == "1080p_60") preset_desc = "1080p 60 FPS (Native 1080p, Forced 60 FPS)";
    else if (config_.preset == "deck_720") preset_desc = "Steam Deck 720p (Forced 60 FPS, Capped Streaming)";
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

GameIntegrityInfo LauncherUI::CheckGameIntegrity(const std::filesystem::path& path) {
    GameIntegrityInfo info;
    info.resolved_path = path.is_absolute() ? path : (app_dir_ / path);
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
    UpdateManualCommandFromConfig();
    SaveConfig();

    std::string t = GetCurrentTimeString();
    process_manager_.AppendLog("[" + t + "] [Launcher] Selected game folder: " + path);

    auto info = CheckGameIntegrity(path);
    if (info.has_core) {
        process_manager_.AppendLog("[" + t + "] [Launcher] Verified: gamecore.so is present (" + std::to_string(info.core_size / (1024 * 1024)) + " MB) - ready to play!");
    } else if (info.has_eboot) {
        process_manager_.AppendLog("[" + t + "] [Launcher] Detected eboot.bin (" + std::to_string(info.eboot_size / (1024 * 1024)) + " MB). Native image preparation required.");
    } else {
        process_manager_.AppendLog("[" + t + "] [Launcher Warning] Neither gamecore.so nor eboot.bin found in '" + info.resolved_path.string() + "'.");
    }
}

void LauncherUI::ProcessPendingUpdates() {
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
    }
}

// =============================================================================
// Helper: Section Panel (matching .section-panel and .section-title from style.css)
// =============================================================================
static void BeginSectionPanel(const char* id, const char* title, const char* desc = nullptr, float custom_height = 0.0f, ImGuiWindowFlags extra_flags = 0) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgCard());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f, 12.0f));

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

        ImGui::Dummy(ImVec2(0, 2));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 cur = ImGui::GetCursorScreenPos();
        float avail = ImGui::GetContentRegionAvail().x;
        dl->AddLine(cur, ImVec2(cur.x + avail, cur.y), IM_COL32(56, 56, 56, 255));
        ImGui::Dummy(ImVec2(0, 6));
    }

    if (desc) {
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextWrapped("%s", desc);
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, 8));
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
static void DrawSettingLabel(const char* label, const char* subtext) {
    ImGui::BeginGroup();
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
    ImGui::TextUnformatted(label);
    ImGui::PopStyleColor();

    if (subtext) {
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextUnformatted(subtext);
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
    DrawSettingLabel(label, subtext);

    float combo_w = 280.0f;
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - combo_w);

    ImGui::SetNextItemWidth(combo_w);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f, 8.0f));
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
    DrawSettingLabel(label, subtext);

    float box_sz = 24.0f;
    float chk_area_w = box_sz + (chk_label ? 130.0f : 0.0f);
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - chk_area_w);

    ImVec2 cp = ImGui::GetCursorScreenPos();
    cp.y += 2.0f;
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
        dl->AddText(LauncherFonts::Regular ? LauncherFonts::Regular : ImGui::GetFont(), 16.0f,
                    ImVec2(cp.x + 7.0f, cp.y + 3.0f), IM_COL32(0, 0, 0, 255), "X");
    } else {
        dl->AddRectFilled(cp, ImVec2(cp.x + box_sz, cp.y + box_sz), IM_COL32(27, 27, 27, 255));
        dl->AddRect(cp, ImVec2(cp.x + box_sz, cp.y + box_sz), hovered ? IM_COL32(0, 210, 255, 255) : IM_COL32(78, 78, 78, 255));
    }

    if (chk_label) {
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        dl->AddText(ImVec2(cp.x + box_sz + 8.0f, cp.y + 4.0f), IM_COL32(160, 160, 160, 255), chk_label);
        if (LauncherFonts::Small) ImGui::PopFont();
    }
}

// =============================================================================
// Helper: Setting Row with Slider (Sensitivity slider + cyan multiplier)
// =============================================================================
static void RenderSettingRowSlider(const char* label, const char* subtext, const char* sld_id,
                                   float* v, float min_v, float max_v, bool* out_changed) {
    DrawSettingLabel(label, subtext);

    float sld_box_w = 280.0f;
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - sld_box_w);

    ImGui::SetNextItemWidth(sld_box_w - 60.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 7.0f));
    if (ImGui::SliderFloat(sld_id, v, min_v, max_v, "")) {
        if (out_changed) *out_changed = true;
    }
    ImGui::PopStyleVar();

    ImGui::SameLine(0, 10);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
    if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
    ImGui::Text("%.1fx", *v);
    if (LauncherFonts::Regular) ImGui::PopFont();
    ImGui::PopStyleColor();
}

// =============================================================================
// Helper: Setting Row with Resolution Pair Inputs ([ Width ] x [ Height ])
// =============================================================================
static void RenderSettingRowResolution(const char* label, const char* subtext,
                                       const char* id_w, const char* id_h,
                                       int* w, int* h, bool* out_changed) {
    DrawSettingLabel(label, subtext);

    float box_w = 90.0f;
    float sep_w = 20.0f;
    float total_w = box_w * 2.0f + sep_w;

    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - total_w);

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, 6.0f));
    ImGui::SetNextItemWidth(box_w);
    if (ImGui::InputInt(id_w, w, 0, 0)) {
        if (*w < 0) *w = 0;
        if (out_changed) *out_changed = true;
    }

    ImGui::SameLine(0, 4);
    ImGui::TextUnformatted("x");

    ImGui::SameLine(0, 4);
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
    ImVec2 badge_size(text_size.x + 16.0f, text_size.y + 6.0f);
    ImVec2 pos = ImGui::GetCursorScreenPos();
    pos.y += 1.0f;
    ImDrawList* draw_list = ImGui::GetWindowDrawList();

    draw_list->AddRectFilled(pos, ImVec2(pos.x + badge_size.x, pos.y + badge_size.y), IM_COL32(26, 26, 26, 255));
    draw_list->AddRect(pos, ImVec2(pos.x + badge_size.x, pos.y + badge_size.y), IM_COL32(78, 78, 78, 255));
    draw_list->AddText(ImVec2(pos.x + 8.0f, pos.y + 3.0f), IM_COL32(0, 210, 255, 255), key);

    ImGui::Dummy(badge_size);
    if (LauncherFonts::Small) ImGui::PopFont();
}

// =============================================================================
// Main Render Pass: 3-Tier Layout (Header 56px, Body, Footer 56px)
// =============================================================================
void LauncherUI::Render() {
    ProcessPendingUpdates();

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
                                    ImGuiWindowFlags_NoBringToFrontOnFocus;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::Begin("LauncherRootWindow", nullptr, window_flags);

    float header_height = 56.0f;
    float footer_height = 56.0f;
    float body_height = vp->WorkSize.y - header_height - footer_height;
    float sidebar_width = 220.0f;
    float content_width = vp->WorkSize.x - sidebar_width;

    // 1. Top Header (Full width, 56px)
    ImGui::SetCursorPos(ImVec2(0.0f, 0.0f));
    RenderHeader(vp->WorkSize.x, header_height);

    // 2. Middle Body: Sidebar (220px) + Content Area (Remaining width)
    ImGui::SetCursorPos(ImVec2(0.0f, header_height));
    RenderSidebar(sidebar_width, body_height);

    ImGui::SetCursorPos(ImVec2(sidebar_width, header_height));
    RenderContentArea(content_width, body_height);

    // 3. Bottom Footer (Full width, 56px)
    ImGui::SetCursorPos(ImVec2(0.0f, vp->WorkSize.y - footer_height));
    RenderFooter(vp->WorkSize.x, footer_height);

    ImGui::PopStyleVar();
    ImGui::End();
}

// =============================================================================
// Header (Pure minimalist brand block: "ReCasted" in white, no subtitles)
// =============================================================================
void LauncherUI::RenderHeader(float width, float height) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgSidebar());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);

    ImGui::BeginChild("LauncherHeader", ImVec2(width, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);

    // Draw bottom border line
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 win_pos = ImGui::GetWindowPos();
    dl->AddLine(ImVec2(win_pos.x, win_pos.y + height - 1.0f), ImVec2(win_pos.x + width, win_pos.y + height - 1.0f), IM_COL32(56, 56, 56, 255));

    // Brand: "ReCasted" (28px title font, pure white, vertically centered)
    float title_y = (height - 28.0f) * 0.5f;
    ImGui::SetCursorPos(ImVec2(24.0f, title_y));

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
    ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgSidebar());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 12.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);

    ImGui::BeginChild("LauncherSidebar", ImVec2(width, height), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);

    // Draw right border line first so active tab connects seamlessly to content area
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 win_pos = ImGui::GetWindowPos();
    dl->AddLine(ImVec2(win_pos.x + width - 1.0f, win_pos.y), ImVec2(win_pos.x + width - 1.0f, win_pos.y + height), IM_COL32(56, 56, 56, 255));

    auto DrawNavTab = [this, width](const char* label, LauncherTab tab) {
        bool is_active = (current_tab_ == tab);
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImVec2 size(width, 50.0f);

        ImGui::InvisibleButton(label, size);
        bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemClicked()) {
            current_tab_ = tab;
        }

        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        if (is_active) {
            // Background matches content area #242424 and spans full width across right divider line
            draw_list->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), IM_COL32(36, 36, 36, 255));
            // 4px left cyan accent bar
            draw_list->AddRectFilled(p, ImVec2(p.x + 4.0f, p.y + size.y), IM_COL32(0, 210, 255, 255));
        } else if (hovered) {
            // Hover background #2b2b2b
            draw_list->AddRectFilled(p, ImVec2(p.x + size.x - 1.0f, p.y + size.y), IM_COL32(43, 43, 43, 255));
        }

        ImU32 text_col = (is_active || hovered) ? IM_COL32(255, 255, 255, 255) : IM_COL32(208, 208, 208, 255);
        if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
        ImVec2 text_sz = ImGui::CalcTextSize(label);
        ImVec2 text_pos(p.x + 22.0f, p.y + (size.y - text_sz.y) * 0.5f);
        draw_list->AddText(text_pos, text_col, label);
        if (LauncherFonts::Regular) ImGui::PopFont();
    };

    DrawNavTab("Play", LauncherTab::Play);
    DrawNavTab("Settings", LauncherTab::Settings);
    DrawNavTab("Controls", LauncherTab::Controls);
    DrawNavTab("Manual Edit", LauncherTab::ManualEdit);
    DrawNavTab("Game Setup", LauncherTab::GameSetup);

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

// =============================================================================
// Footer (matching .launcher-footer from style.css: summary details + save button)
// =============================================================================
void LauncherUI::RenderFooter(float width, float height) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgSidebar());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);

    ImGui::BeginChild("LauncherFooter", ImVec2(width, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);

    // Draw top border line
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 win_pos = ImGui::GetWindowPos();
    dl->AddLine(ImVec2(win_pos.x, win_pos.y), ImVec2(win_pos.x + width, win_pos.y), IM_COL32(56, 56, 56, 255));

    // Summary Details (left side)
    float content_y = (height - 20.0f) * 0.5f;
    ImGui::SetCursorPos(ImVec2(24.0f, content_y));

    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);

    // Mode resolution description
    std::string mode_str = config_.graphics.resolution_mode;
    if (config_.graphics.resolution_mode == "1440p_neo") mode_str = "PS4 Pro (Neo) - 1440p Native";
    else if (config_.graphics.resolution_mode == "1080p") mode_str = "1080p Direct";
    else if (config_.graphics.resolution_mode == "900p") mode_str = "900p (-framebuffer 900)";
    else if (config_.graphics.resolution_mode == "720p") mode_str = "720p (-framebuffer 720)";
    else if (config_.graphics.resolution_mode == "480p") mode_str = "480p (-framebuffer 480)";
    else if (config_.graphics.resolution_mode == "240p") mode_str = "240p (-framebuffer 240)";

    std::string fps_str = config_.graphics.force_60fps ? "60 FPS (pkg_settings)" : "30 FPS (PS4 Base)";
    std::string patch_str = config_.graphics.use_binary_patches ? "Active (patches.bin)" : "None (--no-patches)";

    std::string lang_str = "English (US)";
    for (int i = 0; i < kLanguageCount; ++i) {
        if (config_.language == kLanguages[i].id) {
            lang_str = kLanguages[i].short_name;
            break;
        }
    }

    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
    ImGui::TextUnformatted("Mode: ");
    ImGui::SameLine(0, 0);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
    ImGui::TextUnformatted(mode_str.c_str());
    ImGui::PopStyleColor();

    ImGui::SameLine(0, 0);
    ImGui::TextUnformatted(" | FPS: ");
    ImGui::SameLine(0, 0);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
    ImGui::TextUnformatted(fps_str.c_str());
    ImGui::PopStyleColor();

    ImGui::SameLine(0, 0);
    ImGui::TextUnformatted(" | Patches: ");
    ImGui::SameLine(0, 0);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
    ImGui::TextUnformatted(patch_str.c_str());
    ImGui::PopStyleColor();

    ImGui::SameLine(0, 0);
    ImGui::TextUnformatted(" | Lang: ");
    ImGui::SameLine(0, 0);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
    ImGui::TextUnformatted(lang_str.c_str());
    ImGui::PopStyleColor();
    ImGui::PopStyleColor();

    // Manual override warning badge
    if (config_.manual_override.enabled) {
        ImGui::SameLine(0, 14);
        ImVec2 badge_p = ImGui::GetCursorScreenPos();
        badge_p.y = win_pos.y + (height - 24.0f) * 0.5f;
        const char* warn_txt = "[!] CUSTOM COMMAND LINE ACTIVE";
        ImVec2 warn_sz = ImGui::CalcTextSize(warn_txt);
        ImVec2 box_sz(warn_sz.x + 16.0f, 24.0f);

        dl->AddRectFilled(badge_p, ImVec2(badge_p.x + box_sz.x, badge_p.y + box_sz.y), IM_COL32(56, 40, 0, 255));
        dl->AddRect(badge_p, ImVec2(badge_p.x + box_sz.x, badge_p.y + box_sz.y), IM_COL32(227, 179, 65, 255));
        dl->AddText(ImVec2(badge_p.x + 8.0f, badge_p.y + 4.0f), IM_COL32(227, 179, 65, 255), warn_txt);

        ImGui::Dummy(box_sz);
    }

    if (LauncherFonts::Small) ImGui::PopFont();

    // Save Button on Right (width 90px, height 36px, cyan #00d2ff, bold black text)
    float save_btn_w = 90.0f;
    float save_btn_h = 36.0f;
    ImGui::SetCursorPos(ImVec2(width - save_btn_w - 24.0f, (height - save_btn_h) * 0.5f));

    ImGui::PushStyleColor(ImGuiCol_Button, UITheme::ColorCyan());
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, UITheme::ColorCyanHover());
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.0f, 0.72f, 0.90f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(0, 0, 0, 255));

    if (ImGui::Button("Save", ImVec2(save_btn_w, save_btn_h))) {
        SaveConfig();
        status_message_ = "Configuration saved successfully.";
        process_manager_.AppendLog("[" + GetCurrentTimeString() + "] [Launcher] Configuration saved to recasted_config.json.");
    }

    ImGui::PopStyleColor(4);

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

// =============================================================================
// Content Area Container
// =============================================================================
void LauncherUI::RenderContentArea(float width, float height) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgContent());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f, 16.0f));

    ImGui::BeginChild("LauncherContentArea", ImVec2(width, height), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_None);

    switch (current_tab_) {
        case LauncherTab::Play:       RenderPlayTab(); break;
        case LauncherTab::Settings:   RenderSettingsTab(); break;
        case LauncherTab::Controls:   RenderControlsTab(); break;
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

    auto game_info = CheckGameIntegrity(config_.game_path);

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

    // Apply engine file modifications
    std::filesystem::path game_dir = app_dir_ / config_.game_path;
    std::string err;
    if (!FilePatcher::ApplyAll(game_dir, config_, &err)) {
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
        if (config_.graphics.resolution_mode != "1080p" && config_.graphics.resolution_mode != "1440p_neo") {
            process_manager_.AppendLog("[" + t + "] [commandline.txt] Adding flag: -framebuffer " + config_.graphics.resolution_mode);
        }
        if (config_.graphics.disable_bloom) {
            process_manager_.AppendLog("[" + t + "] [commandline.txt] Adding flag: -no_bloom");
        }
        if (config_.graphics.cap_texture_streaming) {
            process_manager_.AppendLog("[" + t + "] [commandline.txt] Adding flag: -disable_texture_streaming");
        }
    }

    if (config_.graphics.resolution_mode == "1440p_neo") {
        process_manager_.AppendLog("[" + t + "] [Environment] RC_NEO_MODE=1 (PS4 Pro / Neo, 6GB Direct Memory)");
    }
    if (config_.experimental.occlude_all) {
        process_manager_.AppendLog("[" + t + "] [Environment] RC_OCCLUDE_ALL=1 (Freeze occlusion counter / no flare wall-bleed)");
    }

    // Execute game binary
    if (!process_manager_.Launch(config_, app_dir_, &err)) {
        process_manager_.AppendLog("[" + t + "] [Launcher Launch Error] " + err);
        return false;
    } else {
        process_manager_.AppendLog("[" + t + "] Process spawned successfully.");
        process_manager_.AppendLog("[" + t + "] Game core running in background.");
        return true;
    }
}

// =============================================================================
// TAB 1: PLAY (Presets Cards, Launch Button, Console Output)
// =============================================================================
void LauncherUI::RenderPlayTab() {
    // 1. Presets Section Panel (Auto-sizes height)
    BeginSectionPanel("PlayPresetsPanel", "PRESETS", nullptr);

    float avail_w = ImGui::GetContentRegionAvail().x;
    float gap = 12.0f;
    float card_w = (avail_w - 3.0f * gap) / 4.0f;
    float card_h = 86.0f;

    auto DrawPresetCard = [this](const char* id, const char* title, const char* desc, float w, float h) {
        bool is_active = (config_.preset == id) ||
                         (std::string(id) == "1080p_60" && config_.preset == "p1080_60") ||
                         (std::string(id) == "1080p_30" && config_.preset == "vanilla") ||
                         (std::string(id) == "deck_720" && config_.preset == "deck_30");
        ImVec2 p = ImGui::GetCursorScreenPos();

        ImGui::InvisibleButton(id, ImVec2(w, h));
        bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemClicked()) {
            config_.ApplyPreset(id);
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
        dl->AddText(ImVec2(p.x + 14.0f, p.y + 12.0f), title_col, title);
        if (LauncherFonts::Regular) ImGui::PopFont();

        // Desc
        if (LauncherFonts::Small) {
            dl->AddText(LauncherFonts::Small, 14.0f, ImVec2(p.x + 14.0f, p.y + 36.0f), IM_COL32(160, 160, 160, 255), desc, nullptr, w - 24.0f);
        } else {
            dl->AddText(ImVec2(p.x + 14.0f, p.y + 36.0f), IM_COL32(160, 160, 160, 255), desc);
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

    ImGui::Dummy(ImVec2(0, 8.0f));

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

    ImGui::SameLine(0, 8);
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
    float change_w = 120.0f;
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - change_w - 20.0f);
    if (ImGui::Button("Change Game...", ImVec2(change_w, 24.0f))) {
        current_tab_ = LauncherTab::GameSetup;
    }
    if (LauncherFonts::Small) ImGui::PopFont();
    ImGui::EndGroup();

    ImGui::Dummy(ImVec2(0, 8.0f));

    // 2. Big Action Button: LAUNCH GAME (Orange #ff8c00 with bold black text, height 54px)
    bool running = process_manager_.IsRunning();
    float action_w = ImGui::GetContentRegionAvail().x;
    ImVec2 action_sz(action_w, 54.0f);

    if (running) {
        ImGui::PushStyleColor(ImGuiCol_Button, UITheme::ColorRed());
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.42f, 0.38f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.85f, 0.20f, 0.20f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, UITheme::ColorRed());
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 255, 255, 255));

        if (LauncherFonts::Button) ImGui::PushFont(LauncherFonts::Button);
        if (ImGui::Button("STOP GAME", action_sz)) {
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

    ImGui::Dummy(ImVec2(0, 10.0f));

    // 3. Console Log Panel (Fills remaining height)
    float log_h = ImGui::GetContentRegionAvail().y;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgCard());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));

    ImGui::BeginChild("LogPanel", ImVec2(0.0f, log_h), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);

    // Header bar (height 34px, bg #212121)
    ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgCardSub());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 0.0f));
    ImGui::BeginChild("LogHeader", ImVec2(0.0f, 34.0f), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);

    float hdr_y = (34.0f - 20.0f) * 0.5f;
    ImGui::SetCursorPos(ImVec2(14.0f, hdr_y));
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
    ImGui::TextUnformatted("CONSOLE LOG");
    ImGui::PopStyleColor();

    // Copy and Clear buttons on right
    float btn_w = 60.0f;
    float btn_gap = 8.0f;
    ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - 2.0f * btn_w - btn_gap - 14.0f, (34.0f - 24.0f) * 0.5f));
    if (ImGui::Button("Copy", ImVec2(btn_w, 24.0f))) {
        if (!flat_log_text_.empty()) {
            ImGui::SetClipboardText(flat_log_text_.c_str());
        }
    }
    ImGui::SameLine(0, btn_gap);
    if (ImGui::Button("Clear", ImVec2(btn_w, 24.0f))) {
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
// TAB 2: SETTINGS (Display, Graphics & Experimental)
// =============================================================================
void LauncherUI::RenderSettingsTab() {
    bool changed = false;

    // 1. DISPLAY & WINDOW Panel
    BeginSectionPanel("DisplayPanel", "DISPLAY & WINDOW", nullptr);
    if (ImGui::BeginTable("DisplayGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        // --- ROW 1 ---
        ImGui::TableNextRow(0, 46.0f);

        // Column 1: Fullscreen Mode
        ImGui::TableSetColumnIndex(0);
        RenderSettingRowCheckbox("Fullscreen Mode", "Sets RC_FULLSCREEN=1 environment variable",
                                 "##Fullscreen", &config_.graphics.fullscreen, nullptr, &changed);

        // --- ROW 2 ---
        ImGui::TableNextRow(0, 46.0f);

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

        ImGui::EndTable();
    }

    ImGui::Dummy(ImVec2(0, 4.0f));

    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
    ImGui::TextUnformatted("NOTE: Engine Rendering & IGTI Scaling");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 2.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
    ImGui::TextWrapped(
        "- When Internal Render Resolution matches Resolution Mode, the engine uses native TAA.\n"
        "- If Internal Resolution is higher than Resolution Mode, Luna Engine engages IGTI (temporal injection) as an upscaler.\n"
        "- At any Internal Resolution above 1080p with Neo Mode active, the engine automatically targets 4K and uses IGTI for reprojection."
    );
    ImGui::PopStyleColor();
    if (LauncherFonts::Small) ImGui::PopFont();

    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 6.0f));

    // 2. GRAPHICS & PERFORMANCE Panel
    BeginSectionPanel("SettingsPanel", "GRAPHICS & PERFORMANCE", nullptr);
    if (ImGui::BeginTable("SettingsGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        // --- ROW 1 ---
        ImGui::TableNextRow(0, 46.0f);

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
        RenderSettingRowDropdown("Resolution Mode", "Render resolution / performance scaling",
                                 "##ResMode", &res_idx, res_modes, 6, &changed);
        if (changed) {
            config_.graphics.resolution_mode = res_values[res_idx];
            config_.graphics.direct_memory_gb = (config_.graphics.resolution_mode == "1440p_neo") ? 6 : 5;
        }

        // Column 2: Direct Memory Budget
        ImGui::TableSetColumnIndex(1);
        const char* mem_modes[] = { "6 GiB (Recommended for Neo)", "5 GiB (PS4 Base)" };
        int mem_idx = (config_.graphics.direct_memory_gb == 6) ? 0 : 1;
        bool mem_changed = false;
        RenderSettingRowDropdown("Direct Memory Budget", "Unified guest RAM allocation",
                                 "##MemBudget", &mem_idx, mem_modes, 2, &mem_changed);
        if (mem_changed) {
            config_.graphics.direct_memory_gb = (mem_idx == 0) ? 6 : 5;
            changed = true;
        }

        // --- ROW 2 ---
        ImGui::TableNextRow(0, 46.0f);

        // Column 1: Force 60 FPS
        ImGui::TableSetColumnIndex(0);
        RenderSettingRowCheckbox("Force 60 FPS", "Writes Game.Force60FPS = true to pkg_settings.set",
                                 "##Force60FPS", &config_.graphics.force_60fps, nullptr, &changed);

        // Column 2: Disable Motion Blur
        ImGui::TableSetColumnIndex(1);
        bool disable_motion_blur = !config_.graphics.motion_blur;
        bool mb_changed = false;
        RenderSettingRowCheckbox("Disable Motion Blur", "Writes MotionBlurEnable = false to pkg_settings.set",
                                 "##DisableMotionBlur", &disable_motion_blur, nullptr, &mb_changed);
        if (mb_changed) {
            config_.graphics.motion_blur = !disable_motion_blur;
            changed = true;
        }

        // --- ROW 3 ---
        ImGui::TableNextRow(0, 46.0f);

        // Column 1: Disable Bloom
        ImGui::TableSetColumnIndex(0);
        RenderSettingRowCheckbox("Disable Bloom", "Adds -no_bloom to commandline.txt",
                                 "##DisableBloom", &config_.graphics.disable_bloom, nullptr, &changed);

        // Column 2: Cap Texture Streaming
        ImGui::TableSetColumnIndex(1);
        RenderSettingRowCheckbox("Cap Texture Streaming", "Adds -disable_texture_streaming (for <= 4GB VRAM)",
                                 "##CapTexStreaming", &config_.graphics.cap_texture_streaming, nullptr, &changed);

        // --- ROW 4 ---
        ImGui::TableNextRow(0, 46.0f);

        // Column 1: Binary Patches
        ImGui::TableSetColumnIndex(0);
        RenderSettingRowCheckbox("Binary Patches", "Default is clean (--no-patches)",
                                 "##BinaryPatches", &config_.graphics.use_binary_patches, "Use patches.bin", &changed);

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
    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 6.0f));

    // 3. EXPERIMENTAL Panel
    BeginSectionPanel("ExperimentalPanel", "EXPERIMENTAL", nullptr);
    if (ImGui::BeginTable("ExperimentalGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextRow(0, 46.0f);
        ImGui::TableSetColumnIndex(0);
        RenderSettingRowCheckbox("Occlude All Lights", "Sets RC_OCCLUDE_ALL=1 (freezes ZpassDone counter to stop wall-bleed glow)",
                                 "##OccludeAll", &config_.experimental.occlude_all, nullptr, &changed);
        ImGui::EndTable();
    }
    EndSectionPanel();

    if (changed) {
        UpdateManualCommandFromConfig();
        SaveConfig();
    }
}

// =============================================================================
// TAB 3: CONTROLS (Mouse Settings & Current Keybindings Table)
// =============================================================================
void LauncherUI::RenderControlsTab() {
    // 1. Mouse Settings Panel (Auto-sizes height)
    BeginSectionPanel("MouseSettingsPanel", "MOUSE SETTINGS", nullptr);

    bool changed = false;

    if (ImGui::BeginTable("MouseGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextRow(0, 44.0f);

        // Column 1: Enable Mouse Look
        ImGui::TableSetColumnIndex(0);
        RenderSettingRowCheckbox("Enable Mouse Look", "Emulates right stick via mouse deltas",
                                 "##EnableMouseLook", &config_.controls.mouse_look, nullptr, &changed);

        // Column 2: Invert Y Axis
        ImGui::TableSetColumnIndex(1);
        RenderSettingRowCheckbox("Invert Y Axis", "Vertical camera inversion",
                                 "##InvertY", &config_.controls.mouse_invert_y, nullptr, &changed);

        ImGui::TableNextRow(0, 44.0f);

        // Column 1: Mouse Sensitivity
        ImGui::TableSetColumnIndex(0);
        RenderSettingRowSlider("Mouse Sensitivity", "RC_MOUSE_SENSITIVITY multiplier",
                               "##MouseSens", &config_.controls.mouse_sensitivity, 0.2f, 3.0f, &changed);

        ImGui::EndTable();
    }

    if (changed) {
        UpdateManualCommandFromConfig();
        SaveConfig();
    }

    EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 8.0f));

    // 2. Current Keybindings Table Panel (Fits all 9 rows cleanly)
    BeginSectionPanel("KeybindingsPanel", "CURRENT KEYBINDINGS", nullptr);

    if (ImGui::BeginTable("KeymapTable", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 240);
        ImGui::TableSetupColumn("PS4 Input", ImGuiTableColumnFlags_WidthFixed, 200);
        ImGui::TableSetupColumn("Keyboard", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Mouse", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        auto Row = [](const char* action, const char* ps4, const char* kbd, const char* mouse) {
            ImGui::TableNextRow(0, 32.0f);
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(action);
            ImGui::TableSetColumnIndex(1);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(ps4);
            ImGui::TableSetColumnIndex(2);
            DrawKeyBadge(kbd);
            ImGui::TableSetColumnIndex(3);
            DrawKeyBadge(mouse);
        };

        Row("Fire Weapon", "Circle", "LCtrl", "LMB (Left Click)");
        Row("Heli-Pack / Long Jump", "R1", "LShift", "-");
        Row("Wrench Melee / Interact", "Square", "F", "-");
        Row("Fire Weapon (Alt / Trigger)", "R2", "E", "Mouse X1");
        Row("Aim / Lock-Strafe", "L2", "R", "RMB (Right Click)");
        Row("Strafe", "L1", "X", "Mouse X2");
        Row("Quick Weapon Select", "D-Pad Up / Right / Down / Left", "1, 2, 3, 4", "Wheel Up / Down");
        Row("Weapon Wheel", "Triangle", "Q", "-");
        Row("Jump / Glide", "Cross", "Space", "-");

        ImGui::EndTable();
    }

    EndSectionPanel();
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
            is_neo ? "PS4 Pro (Neo) - 1440p Native (6GB RAM)" : "PS4 Base Model (Standard 5GB RAM)",
            "Environment Variable", false,
            is_neo ? "RC_NEO_MODE=1" : "(Base PS4: RC_NEO_MODE=0)");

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

        // 6. Binary Patches
        Row("Binary Patches",
            config_.graphics.use_binary_patches ? "Enabled (patches.bin)" : "Clean (--no-patches)",
            "Launch Parameter", false,
            config_.graphics.use_binary_patches ? "--patches patches/patches_cusa01073.bin" : "--no-patches");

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
        std::string mouse_val = config_.controls.mouse_look ?
            ("Active (Sens: " + sens_ss.str() + "x)") : "Disabled";
        std::string mouse_rule = config_.controls.mouse_look ?
            ("RC_MOUSE_LOOK=1, RC_MOUSE_SENSITIVITY=" + sens_ss.str()) : "RC_MOUSE_LOOK=0";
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
        std::string generated = ProcessManager::GenerateCommandLine(config_, is_win);
        if (std::string(manual_command_buf_) != generated) {
            if (!config_.manual_override.enabled) {
                config_.manual_override.enabled = true;
                process_manager_.AppendLog("[" + GetCurrentTimeString() + "] [Launcher] Manual edit: launch command line customized by user.");
            }
            config_.manual_override.custom_command = manual_command_buf_;
        } else {
            config_.manual_override.enabled = false;
        }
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

        ImGui::EndTable();
    }

    if (is_preparing_ || !prep_log_.empty()) {
        ImGui::Dummy(ImVec2(0, 8));

        float prep_log_h = 130.0f;
        ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgConsole());
        ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
        ImGui::BeginChild("PrepLogChild", ImVec2(0.0f, prep_log_h), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding);
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::TextUnformatted(prep_log_.c_str());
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
