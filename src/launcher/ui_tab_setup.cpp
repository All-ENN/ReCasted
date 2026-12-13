#include "ui.h"
#include "ui_theme.h"
#include "ui_widgets.h"
#include "../tools/rc_prepare/rc_prepare.h"
#include <SDL3/SDL.h>
#include <SDL3/SDL_dialog.h>
#include <algorithm>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

namespace rc {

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
        std::error_code ec;
        if (p.filename() == "eboot.bin" || p.filename() == "gamecore.so" ||
            p.filename() == "pkg_settings.set" || p.filename() == "commandline.txt") {
            ui->QueueNewGamePath(p.parent_path().string());
        } else if (std::filesystem::is_directory(p, ec)) {
            ui->QueueNewGamePath(p.string());
        } else {
            ui->QueueNewGamePath(p.parent_path().string());
        }
    }
}

void LauncherUI::RenderGameSetupTab() {
    // 1. Game Directory Panel
    rc::ui::BeginSectionPanel("GameDirPanel", "GAME DIRECTORY (CUSA01073 / CUSA01047)", nullptr);

    float browse_folder_w = 160.0f * scale_;
    float browse_file_w = 170.0f * scale_;
    float btn_h = 38.0f * scale_;
    float spacing = 12.0f * scale_;
    float input_w = ImGui::GetContentRegionAvail().x - browse_folder_w - browse_file_w - spacing * 2.0f;

    ImGui::SetNextItemWidth(std::max(input_w, 200.0f * scale_));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f * scale_, 8.0f * scale_));
    if (ImGui::InputText("##GamePathInput", game_path_buf_, sizeof(game_path_buf_))) {
        config_.game_path = game_path_buf_;
        UpdateManualCommandFromConfig();
        SaveConfig();
    }
    ImGui::PopStyleVar();

    ImGui::SameLine(0, spacing);
    ImGui::PushStyleColor(ImGuiCol_Button, UITheme::ColorCyan());
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, UITheme::ColorCyanHover());
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.0f, 0.72f, 0.90f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(0, 0, 0, 255));

    // Browse Folder Button (Native OS Folder Selector via SDL3)
    if (ImGui::Button("Browse Folder...", ImVec2(browse_folder_w, btn_h))) {
        std::string def_loc = config_.game_path.empty() ? (app_dir_ / "game").string() : config_.game_path;
        SDL_ShowOpenFolderDialog(OnFolderDialogCallback, this, window_, def_loc.c_str(), false);
    }
    ImGui::PopStyleColor(4);

    ImGui::SameLine(0, spacing);
    ImGui::PushStyleColor(ImGuiCol_Button, UITheme::BgCardSub());
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, UITheme::BgInputHover());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());

    // Browse File Button (Select eboot.bin / gamecore.so directly)
    if (ImGui::Button("Select eboot.bin...", ImVec2(browse_file_w, btn_h))) {
        const SDL_DialogFileFilter filters[] = {
            { "Game Executables (eboot.bin, gamecore.so)", "bin;so;elf;*" },
            { "All Files", "*" }
        };
        std::string def_loc = config_.game_path.empty() ? (app_dir_ / "game").string() : config_.game_path;
        SDL_ShowOpenFileDialog(OnFileDialogCallback, this, window_, filters, 2, def_loc.c_str(), false);
    }
    ImGui::PopStyleColor(4);

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    // Auto-detection of nearby game candidate installations
    auto candidates = DetectGameInstallations();
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    if (!candidates.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorCyan());
        ImGui::TextUnformatted("Auto-detected in workspace: ");
        ImGui::PopStyleColor();

        for (const auto& cand : candidates) {
            ImGui::SameLine(0, 8.0f * scale_);
            std::string btn_label = "Use: " + cand;
            if (ImGui::Button(btn_label.c_str())) {
                SetGamePath(cand);
            }
        }
        ImGui::SameLine(0, 16.0f * scale_);
    }

    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
    ImGui::TextUnformatted("(Or drag & drop CUSA01073 / CUSA01047 / eboot.bin directly onto this window)");
    ImGui::PopStyleColor();
    if (LauncherFonts::Small) ImGui::PopFont();

    rc::ui::EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 10.0f * scale_));

    // 2. Component Integrity & Preparation Panel
    rc::ui::BeginSectionPanel("PrepAndIntegrityPanel", "PREPARATION & INTEGRITY STATUS", nullptr);

    const bool prep_active = is_preparing_.load();
    const bool just_finished_prep = (last_is_preparing_ && !prep_active);
    GameIntegrityInfo info = CheckGameIntegrity(config_.game_path, just_finished_prep);

    // Top Header & Action Row
    ImGui::BeginGroup();
    if (info.is_ready()) {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorGreen());
        ImGui::TextUnformatted("Ready - Game files prepared");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextUnformatted("Native executable image (gamecore.so) and game assets are present and ready to launch.");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();
    } else if (info.has_eboot && info.has_asset_archive) {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorOrange());
        ImGui::TextUnformatted("Needs Preparation - eboot.bin detected");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextUnformatted("Click PREPARE GAME NOW to build the native game image before launching.");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();
    } else if (info.has_eboot && !info.has_asset_archive) {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorRed());
        ImGui::TextUnformatted("Missing Assets - asset_archive/ not found");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextUnformatted("eboot.bin is present, but asset_archive/ is missing in the selected folder.");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorRed());
        ImGui::TextUnformatted("Missing - Game files not found");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
        ImGui::TextUnformatted("Select or drag & drop a valid game folder (CUSA01073 or CUSA01047) containing eboot.bin.");
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();
    }
    ImGui::EndGroup();

    ImGui::SameLine();
    float prep_btn_w = (info.has_core ? 180.0f : 230.0f) * scale_;
    float prep_btn_h = 38.0f * scale_;
    float avail = ImGui::GetContentRegionAvail().x;
    if (avail > prep_btn_w) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - prep_btn_w));
    }

    if (prep_active) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.3f, 0.3f, 0.3f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(200, 200, 200, 255));
        ImGui::Button("PREPARING...", ImVec2(prep_btn_w, prep_btn_h));
        ImGui::PopStyleColor(2);
    } else {
        bool can_prepare = info.has_eboot;
        if (can_prepare) {
            if (!info.has_core) {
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
            if (ImGui::Button(prep_label, ImVec2(prep_btn_w, prep_btn_h))) {
                is_preparing_ = true;
                {
                    std::lock_guard<std::mutex> lk(pending_mutex_);
                    prep_log_ = "Starting native image preparation...\n";
                }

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
            ImGui::Button("eboot.bin Missing", ImVec2(prep_btn_w, prep_btn_h));
            ImGui::PopStyleColor(2);
        }
    }

    ImGui::Dummy(ImVec2(0, 8.0f * scale_));

    // Component Status Table
    if (ImGui::BeginTable("IntegrityTable", 2, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("Component", ImGuiTableColumnFlags_WidthFixed, 260.0f * scale_);
        ImGui::TableSetupColumn("Status & Details", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        auto RowStatus = [this](const char* component, const char* status, ImVec4 col, const char* details = nullptr) {
            ImGui::TableNextRow(0, 28.0f * scale_);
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

        RowStatus("Game Folder", info.folder_exists ? "Ready" : "Missing",
                  info.folder_exists ? UITheme::ColorGreen() : UITheme::ColorRed(),
                  info.path_configured ? info.resolved_path.string().c_str() : "Not set");

        std::string eboot_str = info.has_eboot
            ? ("eboot.bin " + std::to_string(info.eboot_size / (1024 * 1024)) + " MB")
            : "eboot.bin Missing";
        std::string core_str = info.has_core
            ? ("gamecore.so Ready (" + std::to_string(info.core_size / (1024 * 1024)) + " MB)")
            : "gamecore.so Not Prepared";
        const char* bin_status = (info.has_core && info.has_eboot)
            ? "Ready"
            : (info.has_eboot ? "Needs Preparation" : "Missing");
        ImVec4 bin_col = (info.has_core && info.has_eboot) ? UITheme::ColorGreen()
                                       : (info.has_eboot ? UITheme::ColorOrange() : UITheme::ColorRed());
        RowStatus("Executable Binaries", bin_status, bin_col, (eboot_str + " | " + core_str).c_str());

        std::string assets_str = info.has_asset_archive ? "asset_archive/ OK" : "asset_archive/ Missing";
        std::string cfg_str = (info.has_pkg_settings || info.has_commandline) ? "Config Overrides Active" : "Config Ready";
        RowStatus("Game Assets & Config", info.has_asset_archive ? "Ready" : "Missing",
                  info.has_asset_archive ? UITheme::ColorGreen() : UITheme::ColorOrange(),
                  (assets_str + " | " + cfg_str).c_str());

        std::string trophy_status = info.has_trophies
            ? "Ready"
            : (info.trophy_icons_count > 0 ? "Needs Preparation" : "Missing");
        std::string trophy_detail = std::to_string(info.trophy_icons_count) + " / " +
                                    std::to_string(rc::trophy::TOTAL_TROPHIES) + " icons in trophies/icons/";
        RowStatus("Trophy Icons", trophy_status.c_str(),
                  info.has_trophies ? UITheme::ColorGreen()
                                    : (info.trophy_icons_count > 0 ? UITheme::ColorOrange() : UITheme::ColorWarn()),
                  trophy_detail.c_str());

        ImGui::EndTable();
    }

    std::string prep_log_copy;
    {
        std::lock_guard<std::mutex> lk(pending_mutex_);
        prep_log_copy = prep_log_;
    }
    last_is_preparing_ = prep_active;
    last_prep_log_len_ = prep_log_copy.size();

    if (prep_active || !prep_log_copy.empty()) {
        ImGui::Dummy(ImVec2(0, 8.0f * scale_));

        float prep_log_h = 130.0f * scale_;
        ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgConsole());
        ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
        ImGui::BeginChild("PrepLogChild", ImVec2(0.0f, prep_log_h), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding);
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::TextUnformatted(prep_log_copy.c_str());
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 32.0f * scale_) {
            ImGui::SetScrollHereY(1.0f);
        }
        if (LauncherFonts::Small) ImGui::PopFont();
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    }

    rc::ui::EndSectionPanel();
}

} // namespace rc
