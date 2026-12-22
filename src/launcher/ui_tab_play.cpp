#include "ui.h"
#include "ui_theme.h"
#include "ui_widgets.h"
#include <imgui.h>
#include <imgui_internal.h>
#include <algorithm>
#include <string>

namespace rc {

void LauncherUI::RenderPlayTab() {
    rc::ui::SetWidgetScale(scale_);

    const std::string matched_preset = DetectSmartPreset();
    const bool is_custom_profile = matched_preset.empty();

    // 1. Modern Patch-Aware Presets Panel
    rc::ui::BeginSectionPanel("PlayPresetsPanel", nullptr, nullptr);

    {
        if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
        ImGui::TextUnformatted("PRESETS");
        ImGui::PopStyleColor();
        if (LauncherFonts::Regular) ImGui::PopFont();

        ImGui::SameLine();
        const char* badge_txt = "CUSTOM";
        if (matched_preset == "deck_800p") badge_txt = "STEAM DECK 800P";
        else if (matched_preset == "1080p_60") badge_txt = "1080P 60 FPS";
        else if (matched_preset == "1440p_60") badge_txt = "1440P 60 FPS";
        else if (matched_preset == "4k_pro_60") badge_txt = "ULTRA 4K 60 FPS";

        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        const ImVec2 txt_sz = ImGui::CalcTextSize(badge_txt);
        if (LauncherFonts::Small) ImGui::PopFont();

        const float badge_w = txt_sz.x + 20.0f * scale_;
        const float avail_right = ImGui::GetContentRegionAvail().x;
        if (avail_right > badge_w) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail_right - badge_w);
        }
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 1.0f * scale_);

        if (is_custom_profile) {
            rc::ui::DrawBadge(badge_txt, IM_COL32(56, 36, 8, 255), IM_COL32(255, 140, 0, 255), IM_COL32(255, 175, 64, 255));
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Display, graphics, or patch settings differ from the quick presets (click any preset card to apply it).");
            }
        } else {
            rc::ui::DrawBadge(badge_txt, IM_COL32(22, 42, 48, 255), IM_COL32(0, 210, 255, 180), IM_COL32(0, 210, 255, 255));
        }

        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 cur = ImGui::GetCursorScreenPos();
        cur.y -= 4.0f * scale_;
        const float avail = ImGui::GetContentRegionAvail().x;
        dl->AddLine(cur, ImVec2(cur.x + avail, cur.y), IM_COL32(56, 56, 56, 255));
        ImGui::Dummy(ImVec2(0, 4.0f * scale_));
    }

    struct PresetCardDef {
        const char* id;
        const char* title;
        const char* desc;
        const char* log_msg;
    };

    static const PresetCardDef kPresetCards[] = {
        {
            "deck_800p",
            "Steam Deck 800p",
            "1280x800 (16:10 Native) \xC2\xB7 30 FPS\nLow power, Blur & Bloom off",
            "Preset applied: Steam Deck 800p (1280x800 16:10 Native, 30 FPS, Native TAA, Blur & Bloom off)."
        },
        {
            "1080p_60",
            "Standard 1080p",
            "1920x1080 Native \xC2\xB7 60 FPS\nNative TAA \xC2\xB7 Balanced PC default",
            "Preset applied: Standard 1080p (1920x1080 Native, 60 FPS, Native TAA)."
        },
        {
            "1440p_60",
            "High 1440p",
            "2560x1440 Native \xC2\xB7 60 FPS\nNative TAA \xC2\xB7 Crisp 1440p output",
            "Preset applied: High 1440p (2560x1440 Native, 60 FPS, Native TAA)."
        },
        {
            "4k_pro_60",
            "Ultra 4K",
            "3840x2160 Native \xC2\xB7 60 FPS\nNative TAA \xC2\xB7 Full 4K output",
            "Preset applied: Ultra 4K (3840x2160 Native, 60 FPS, Native TAA)."
        }
    };

    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float gap = 12.0f * scale_;
    const bool two_by_two = (avail_w < 780.0f * scale_);
    const int cols = two_by_two ? 2 : 4;
    const float card_w = (avail_w - static_cast<float>(cols - 1) * gap) / static_cast<float>(cols);
    const float card_h = 86.0f * scale_;

    auto DrawPresetCard = [this, &matched_preset](const PresetCardDef& card, float w, float h) {
        const bool is_active = (matched_preset == card.id);
        const ImVec2 p = ImGui::GetCursorScreenPos();

        ImGui::InvisibleButton(card.id, ImVec2(w, h));
        const bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemClicked()) {
            ApplySmartPreset(card.id);
            process_manager_.AppendLog("[" + GetCurrentTimeString() + "] " + card.log_msg);
        }

        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImU32 bg_col = is_active
            ? IM_COL32(32, 39, 44, 255)
            : (hovered ? IM_COL32(38, 38, 38, 255) : IM_COL32(33, 33, 33, 255));
        const ImU32 border_col = is_active
            ? IM_COL32(0, 210, 255, 255)
            : (hovered ? IM_COL32(78, 78, 78, 255) : IM_COL32(56, 56, 56, 255));

        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), bg_col);
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), border_col);

        const ImU32 title_col = is_active ? IM_COL32(0, 210, 255, 255) : IM_COL32(255, 255, 255, 255);
        if (LauncherFonts::Regular) ImGui::PushFont(LauncherFonts::Regular);
        dl->AddText(ImVec2(p.x + 14.0f * scale_, p.y + 12.0f * scale_), title_col, card.title);
        if (LauncherFonts::Regular) ImGui::PopFont();

        if (LauncherFonts::Small) {
            dl->AddText(LauncherFonts::Small, 14.0f * scale_,
                        ImVec2(p.x + 14.0f * scale_, p.y + 36.0f * scale_),
                        IM_COL32(160, 160, 160, 255), card.desc, nullptr, w - 24.0f * scale_);
        } else {
            dl->AddText(ImVec2(p.x + 14.0f * scale_, p.y + 36.0f * scale_),
                        IM_COL32(160, 160, 160, 255), card.desc);
        }
    };

    for (int i = 0; i < 4; ++i) {
        DrawPresetCard(kPresetCards[i], card_w, card_h);
        if ((i % cols) != (cols - 1)) {
            ImGui::SameLine(0, gap);
        } else if (two_by_two && i < 3) {
            ImGui::Dummy(ImVec2(0, 4.0f * scale_));
        }
    }

    rc::ui::EndSectionPanel();

    ImGui::Dummy(ImVec2(0, 8.0f * scale_));

    // 2. Active Profile Summary Strip + Target Game Bar
    const ActiveResolutionInfo res_info = GetActiveResolutionInfo();
    const int active_fps = GetActiveFpsTarget();
    const bool is_native_render = (res_info.effective_render_w == res_info.effective_output_w && res_info.effective_render_h == res_info.effective_output_h);
    const bool fg_active = (config_.graphics.fsr3 && config_.graphics.fsr3_fg);
    const std::string aa_str = is_native_render
        ? (config_.graphics.fsr3 ? (fg_active ? "FSR 3.1.4 Native AA + FG" : "FSR 3.1.4 Native AA")
                                 : "Native TAA")
        : (config_.graphics.fsr3 ? (fg_active ? "FSR 3.1.4 Upscaling + FG" : "FSR 3.1.4 Upscaling")
                                 : "Engine IGTI Upscaling");
    std::string fps_str = std::to_string(active_fps) + " FPS";
    if (config_.graphics.fps_limit > 0 && config_.graphics.fps_limit != active_fps) {
        fps_str += " (Cap: " + std::to_string(config_.graphics.fps_limit) + ")";
    } else if (config_.graphics.fps_limit == 0 && active_fps >= 60) {
        fps_str += " (Uncapped)";
    }
    std::string summary_str =
        "Render: " + std::to_string(res_info.effective_render_w) + "x" + std::to_string(res_info.effective_render_h) +
        " -> Output: " + std::to_string(res_info.effective_output_w) + "x" + std::to_string(res_info.effective_output_h) +
        "  |  " + aa_str +
        "  |  " + fps_str +
        "  |  Memory: " + std::to_string(config_.graphics.direct_memory_gb) + " GiB (Auto)";
    if (res_info.patch_fallback) {
        summary_str += "  [Fallback]";
    }

    ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgCardSub());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f * scale_);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * scale_, 8.0f * scale_));
    ImGui::BeginChild("ActiveProfileSummaryStrip", ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY,
                      ImGuiWindowFlags_NoScrollbar);
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
    ImGui::TextUnformatted(summary_str.c_str());
    ImGui::PopStyleColor();
    if (LauncherFonts::Small) ImGui::PopFont();
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);

    ImGui::Dummy(ImVec2(0, 6.0f * scale_));

    std::string fps_fallback_reason;
    const bool fps_fallback = HasFpsPatchFallback(&fps_fallback_reason);
    if (res_info.patch_fallback || fps_fallback) {
        std::string warn_body;
        if (res_info.patch_fallback) {
            warn_body += "Display: " + res_info.fallback_reason + " (running at 1920x1080).";
        }
        if (fps_fallback) {
            if (!warn_body.empty()) warn_body += "\n";
            warn_body += "Framerate: " + fps_fallback_reason;
        }
        rc::ui::DrawCalloutBanner(
            "PlayPatchWarningCallout",
            "Active settings require missing, outdated, or disabled patches",
            warn_body.c_str(),
            UITheme::BgRedAlert(),
            UITheme::ColorRed(),
            UITheme::ColorRed());
        ImGui::Dummy(ImVec2(0, 6.0f * scale_));
    }

    // Target Game Quick Status Bar
    const GameIntegrityInfo game_info = CheckGameIntegrity(config_.game_path);
    ImGui::BeginGroup();
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
    ImGui::TextUnformatted("Target Game: ");
    ImGui::PopStyleColor();

    ImGui::SameLine(0, 0);
    if (game_info.path_configured) {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
        ImGui::TextUnformatted(config_.game_path.c_str());
        ImGui::PopStyleColor();
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorRed());
        ImGui::TextUnformatted("Not set");
        ImGui::PopStyleColor();
    }

    ImGui::SameLine(0, 8.0f * scale_);
    if (game_info.is_ready()) {
        rc::ui::DrawBadge("Ready", IM_COL32(20, 46, 26, 255), IM_COL32(63, 185, 80, 200), IM_COL32(63, 185, 80, 255));
    } else if (game_info.has_eboot && game_info.has_asset_archive) {
        rc::ui::DrawBadge("Needs Setup", IM_COL32(56, 36, 8, 255), IM_COL32(255, 140, 0, 220), IM_COL32(255, 160, 36, 255));
    } else if (game_info.has_eboot && !game_info.has_asset_archive) {
        rc::ui::DrawBadge("Missing Assets", IM_COL32(52, 20, 20, 255), IM_COL32(248, 81, 73, 220), IM_COL32(248, 81, 73, 255));
    } else {
        rc::ui::DrawBadge("Missing", IM_COL32(52, 20, 20, 255), IM_COL32(248, 81, 73, 220), IM_COL32(248, 81, 73, 255));
    }

    ImGui::SameLine();
    const float setup_btn_w = 120.0f * scale_;
    const float avail_btn_offset = ImGui::GetContentRegionAvail().x - setup_btn_w;
    if (avail_btn_offset > 0.0f) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail_btn_offset);
    }
    if (ImGui::Button("Game Setup...", ImVec2(setup_btn_w, 24.0f * scale_))) {
        SetTab(LauncherTab::GameSetup);
    }
    if (LauncherFonts::Small) ImGui::PopFont();
    ImGui::EndGroup();

    ImGui::Dummy(ImVec2(0, 8.0f * scale_));

    // 3. Primary Action Button: LAUNCH GAME / STOP GAME
    const bool running = process_manager_.IsRunning();
    const float action_w = ImGui::GetContentRegionAvail().x;
    const ImVec2 action_sz(action_w, 54.0f * scale_);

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
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(0, 0, 0, 255));

        if (LauncherFonts::Button) ImGui::PushFont(LauncherFonts::Button);
        if (ImGui::Button("LAUNCH GAME", action_sz)) {
            LaunchGame();
        }
        if (LauncherFonts::Button) ImGui::PopFont();
        ImGui::PopStyleColor(5);
    }

    ImGui::Dummy(ImVec2(0, 10.0f * scale_));

    // 4. Console Log Panel (Fills remaining height)
    const float log_h = ImGui::GetContentRegionAvail().y;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgCard());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::BorderDim());
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f * scale_);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));

    ImGui::BeginChild("LogPanel", ImVec2(0.0f, log_h), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);

    // Header bar (height 34px, bg #212121)
    ImGui::PushStyleColor(ImGuiCol_ChildBg, UITheme::BgCardSub());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * scale_, 0.0f));
    ImGui::BeginChild("LogHeader", ImVec2(0.0f, 34.0f * scale_), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);

    const float hdr_y = (34.0f * scale_ - 20.0f * scale_) * 0.5f;
    ImGui::SetCursorPos(ImVec2(14.0f * scale_, hdr_y));
    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextMuted());
    ImGui::TextUnformatted("CONSOLE LOG");
    ImGui::PopStyleColor();

    // Copy and Clear buttons on right
    const float btn_w = 60.0f * scale_;
    const float btn_gap = 8.0f * scale_;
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

    ImGui::PushStyleColor(ImGuiCol_FrameBg, UITheme::BgConsole());
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
    ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, IM_COL32(0, 120, 215, 200));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14.0f * scale_, 8.0f * scale_));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);

    if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);

    const ImGuiInputTextFlags input_flags = ImGuiInputTextFlags_ReadOnly;
    const ImVec2 log_body_size = ImGui::GetContentRegionAvail();
    ImGui::InputTextMultiline("##ConsoleLogBuffer", const_cast<char*>(flat_log_text_.c_str()), flat_log_text_.size() + 1,
                              log_body_size, input_flags);

    const ImGuiID child_id = ImGui::GetID("##ConsoleLogBuffer");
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

} // namespace rc
