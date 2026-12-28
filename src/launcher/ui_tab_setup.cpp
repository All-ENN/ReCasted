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
                if (prep_thread_.joinable()) {
                    prep_thread_.join();
                }
                prep_thread_ = std::thread([this, full_game_path, target_out_dir]() {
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
                });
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

    ImGui::Dummy(ImVec2(0, 10.0f * scale_));

    // 3. Optional Upscalers & Frame Generation Assets Panel
    RefreshUpscalerStatuses(false);
    {
        std::string import_key, import_path;
        {
            std::lock_guard<std::mutex> lk(pending_mutex_);
            if (has_pending_import_dll_) {
                has_pending_import_dll_ = false;
                import_key = pending_import_upscaler_key_;
                import_path = pending_import_dll_path_;
            }
        }
        if (!import_key.empty() && !import_path.empty() && !is_fetching_upscaler_.load()) {
            if (const auto* info_ptr = rc::fetch::FindUpscalerInfoByKey(import_key)) {
                StartUpscalerFetch(info_ptr->id, import_path);
            }
        }
    }

    rc::ui::BeginSectionPanel("UpscalerAssetsPanel", "OPTIONAL UPSCALERS & FRAME GENERATION", nullptr);
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
    ImGui::TextWrapped(
        "Bridge plugins live in the root folder. Official vendor SDK binaries are downloaded directly from GitHub\n"
        "to your machine (SHA-256 verified) and extracted into upscalers/<name>/. Nothing proprietary is redistributed.");
    ImGui::PopStyleColor();
    if (LauncherFonts::Small) ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    const bool fetch_busy = is_fetching_upscaler_.load();
    struct ImportDlgCtx { LauncherUI* ui; std::string key; };
    auto open_import_dialog = [this](const char* key) {
        auto* ctx = new ImportDlgCtx{this, key};
        const SDL_DialogFileFilter filters[] = {
            { "Vendor SDK Library (*.dll, *.so*)", "dll;so;*" },
            { "All Files", "*" }
        };
        SDL_ShowOpenFileDialog(
            [](void* userdata, const char* const* filelist, int) {
                std::unique_ptr<ImportDlgCtx> c(static_cast<ImportDlgCtx*>(userdata));
                if (filelist && *filelist && c->ui) {
                    c->ui->QueueUpscalerImport(c->key, *filelist);
                }
            },
            ctx, window_, filters, 2, app_dir_.string().c_str(), false);
    };

    if (ImGui::BeginTable("UpscalerAssetsTable", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("Component", ImGuiTableColumnFlags_WidthFixed, 200.0f * scale_);
        ImGui::TableSetupColumn("Bridge (root)", ImGuiTableColumnFlags_WidthFixed, 95.0f * scale_);
        ImGui::TableSetupColumn("Assets (upscalers/)", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Actions", ImGuiTableColumnFlags_WidthFixed, 360.0f * scale_);
        ImGui::TableHeadersRow();

        for (const auto& item : rc::fetch::GetUpscalerCatalog()) {
            if (item.id == rc::fetch::UpscalerAssetId::DlssG) continue;
            const auto& st = upscaler_statuses_[item.key];
            ImGui::PushID(item.key);
            ImGui::TableNextRow(0, 32.0f * scale_);

            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(item.display_name);

            ImGui::TableSetColumnIndex(1);
            ImGui::AlignTextToFramePadding();
            ImGui::PushStyleColor(ImGuiCol_Text, st.bridge_present ? UITheme::ColorGreen() : UITheme::ColorRed());
            ImGui::TextUnformatted(st.bridge_present ? "Ready" : "Missing");
            ImGui::PopStyleColor();

            ImGui::TableSetColumnIndex(2);
            ImGui::AlignTextToFramePadding();
            const ImVec4 asset_col = st.ready ? UITheme::ColorGreen()
                                              : (st.assets_present ? UITheme::ColorOrange() : UITheme::TextMuted());
            ImGui::PushStyleColor(ImGuiCol_Text, asset_col);
            if (st.assets_present) {
                const double mb = static_cast<double>(st.asset_bytes) / (1024.0 * 1024.0);
                ImGui::Text("Installed (%.1f MB)", mb);
            } else {
                ImGui::TextUnformatted(st.detail.c_str());
            }
            ImGui::PopStyleColor();

            ImGui::TableSetColumnIndex(3);
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(5.0f * scale_, 0.0f));
            if (fetch_busy) ImGui::BeginDisabled();
            if (ImGui::SmallButton(st.assets_present ? "Re-Download" : "Download")) {
                StartUpscalerFetch(item.id);
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Import DLL")) {
                open_import_dialog(item.key);
            }
            ImGui::SameLine();
            if (st.assets_present) {
                if (ImGui::SmallButton("Remove")) {
                    std::string err;
                    rc::fetch::RemoveUpscalerAssets(app_dir_, item.id, &err);
                    upscaler_status_dirty_ = true;
                    RefreshUpscalerStatuses(true);
                }
                ImGui::SameLine();
            }
            if (fetch_busy) ImGui::EndDisabled();
            if (ImGui::SmallButton("License")) {
                SDL_OpenURL(item.license_url);
            }
            ImGui::PopStyleVar();

            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    std::string fetch_stage_copy;
    std::string fetch_log_copy;
    {
        std::lock_guard<std::mutex> lk(pending_mutex_);
        fetch_stage_copy = fetch_stage_;
        fetch_log_copy = fetch_log_;
    }
    if (fetch_busy) {
        ImGui::Dummy(ImVec2(0, 6.0f * scale_));
        ImGui::ProgressBar(fetch_progress_.load(), ImVec2(-110.0f * scale_, 0.0f), fetch_stage_copy.c_str());
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(100.0f * scale_, 0.0f))) {
            fetch_cancel_.store(true);
        }
    }
    if (fetch_busy || !fetch_log_copy.empty()) {
        ImGui::Dummy(ImVec2(0, 6.0f * scale_));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgConsole());
        ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
        ImGui::BeginChild("UpscalerFetchLog", ImVec2(0.0f, 100.0f * scale_),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding);
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::TextUnformatted(fetch_log_copy.c_str());
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 32.0f * scale_) {
            ImGui::SetScrollHereY(1.0f);
        }
        if (LauncherFonts::Small) ImGui::PopFont();
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    }

    rc::ui::EndSectionPanel();
}

void LauncherUI::RefreshUpscalerStatuses(bool force) {
    if (!force && !upscaler_status_dirty_ && !upscaler_statuses_.empty()) {
        return;
    }
    upscaler_status_dirty_ = false;
    for (const auto& item : rc::fetch::GetUpscalerCatalog()) {
        upscaler_statuses_[item.key] = rc::fetch::InspectUpscalerStatus(app_dir_, item.id);
    }
}

void LauncherUI::QueueUpscalerImport(const std::string& key, const std::string& path) {
    std::lock_guard<std::mutex> lk(pending_mutex_);
    pending_import_upscaler_key_ = key;
    pending_import_dll_path_ = path;
    has_pending_import_dll_ = true;
}

void LauncherUI::StartUpscalerFetch(rc::fetch::UpscalerAssetId id, const std::filesystem::path& local_file) {
    if (is_fetching_upscaler_.exchange(true)) return;
    const auto* info = rc::fetch::FindUpscalerInfo(id);
    if (!info) {
        is_fetching_upscaler_.store(false);
        return;
    }
    fetch_cancel_.store(false);
    fetch_progress_.store(0.0f);
    fetch_active_key_ = info->key;
    {
        std::lock_guard<std::mutex> lk(pending_mutex_);
        fetch_stage_ = local_file.empty() ? "Starting download..." : "Extracting local file...";
        fetch_log_ = std::string("[") + info->display_name + "] Starting...\n";
    }
    const std::filesystem::path app_dir = app_dir_;
    if (fetch_thread_.joinable()) {
        fetch_thread_.join();
    }
    fetch_thread_ = std::thread([this, id, app_dir, local_file]() {
        auto log_cb = [this](const std::string& line) {
            process_manager_.AppendLog("[upscaler_fetch] " + line);
            std::lock_guard<std::mutex> lk(pending_mutex_);
            fetch_log_ += line + "\n";
        };
        auto prog_cb = [this](float frac, const std::string& stage) {
            fetch_progress_.store(frac);
            std::lock_guard<std::mutex> lk(pending_mutex_);
            fetch_stage_ = stage;
        };
        std::string err;
        const bool ok = local_file.empty()
                            ? rc::fetch::DownloadAndExtractAsset(app_dir, id, prog_cb, log_cb, &fetch_cancel_, &err)
                            : rc::fetch::ExtractFromLocalFile(app_dir, id, local_file, log_cb, &err);
        {
            std::lock_guard<std::mutex> lk(pending_mutex_);
            if (ok) {
                fetch_log_ += "[SUCCESS] Ready in upscalers/.\n";
                fetch_stage_ = "Ready";
            } else {
                fetch_log_ += "[ERROR] " + err + "\n";
                fetch_stage_ = "Failed";
            }
        }
        upscaler_status_dirty_ = true;
        is_fetching_upscaler_.store(false);
    });
}

} // namespace rc
