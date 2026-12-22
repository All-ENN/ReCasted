#include "ui.h"
#include "ui_theme.h"
#include "ui_widgets.h"
#include <SDL3/SDL.h>
#include <algorithm>

namespace rc {

namespace {

constexpr const char* kIntelModalId = "##IntelWarningModal";
constexpr const char* kExitErrorModalId = "##ExitErrorModal";
constexpr const char* kGitLabUrl = "https://gitlab.com/AndyALRLabs/ReCasted";
constexpr const char* kGitHubUrl = "https://github.com/All-ENN/ReCasted";
constexpr const char* kBothLinksClipboard =
    "GitLab: https://gitlab.com/AndyALRLabs/ReCasted\n"
    "GitHub: https://github.com/All-ENN/ReCasted";

void RenderBulletPoint(const char* lead, const char* body, float wrap_width, float scale) {
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorRed());
    ImGui::TextUnformatted("*");
    ImGui::PopStyleColor();

    ImGui::SameLine(0.0f, 8.0f * scale);
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap_width);
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextPrimary());
    ImGui::TextUnformatted(lead);
    ImGui::PopStyleColor();
    ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
    ImGui::TextWrapped("%s", body);
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    ImGui::EndGroup();
}

} // namespace

void LauncherUI::RenderIntelWarningModal() {
    static float s_links_copied_timer = 0.0f;
    if (s_links_copied_timer > 0.0f) {
        s_links_copied_timer = std::max(0.0f, s_links_copied_timer - ImGui::GetIO().DeltaTime);
    }

    if (intel_modal_pending_ && !intel_modal_opened_) {
        ImGui::OpenPopup(kIntelModalId);
        intel_modal_opened_ = true;
    }

    if (!intel_modal_pending_ && !intel_modal_opened_) {
        return;
    }

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float max_w = std::max(320.0f, vp->WorkSize.x - 40.0f);
    const float modal_w = std::min(620.0f * scale_, max_w);
    const float pad_x = 22.0f * scale_;
    const float pad_y = 18.0f * scale_;

    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(modal_w, 0.0f), ImGuiCond_Always);

    ImGui::PushStyleColor(ImGuiCol_PopupBg, UITheme::BgWindow());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::ColorRed());
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 2.0f * scale_);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad_x, pad_y));

    const ImGuiWindowFlags modal_flags =
        ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoSavedSettings;

    if (ImGui::BeginPopupModal(kIntelModalId, nullptr, modal_flags)) {
        const float body_w = ImGui::GetContentRegionAvail().x;
        const float bullet_wrap_w = std::max(180.0f, body_w - 22.0f * scale_);

        // Dark red alert banner at top
        rc::ui::SetWidgetScale(scale_);
        rc::ui::DrawCalloutBanner(
            "##IntelModalHeader",
            "IMPORTANT: INTEL CPU ON WINDOWS DETECTED",
            "Please read this notice carefully before continuing.",
            UITheme::BgRedAlert(),
            UITheme::ColorRed(),
            UITheme::ColorRed());

        ImGui::Dummy(ImVec2(0.0f, 8.0f * scale_));

        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
        ImGui::TextWrapped(
            "11th Gen and newer Intel CPUs running on Windows can clash with PS4 \"Red Zone\" stack code, "
            "causing random crashes or stretched 3D models:");
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0.0f, 4.0f * scale_));
        RenderBulletPoint(
            "Automatic protection:",
            "Clicking \"Accept & Continue\" automatically enables Red Zone Protection (Frame + Fallback) to guard against both crashes and geometry glitches.",
            bullet_wrap_w, scale_);
        ImGui::Dummy(ImVec2(0.0f, 2.0f * scale_));
        RenderBulletPoint(
            "If you still hit issues:",
            "Switch Protection Mode to \"Legacy Only\" in Settings -> Intel Red Zone Protection, and if 3D geometry stretches or explodes (some setups only crash without breaking models), also enable a \"[Legacy]\" CPU Skinning Fix in the Patches tab.",
            bullet_wrap_w, scale_);

        ImGui::Dummy(ImVec2(0.0f, 8.0f * scale_));
        rc::ui::DrawCalloutBanner(
            "##IntelDisclaimerBanner",
            "Experimental Compatibility & No Warranty",
            "Compatibility on Intel CPUs under Windows is experimental. There is no guarantee "
            "of stability or full functionality across all Intel CPU generations or drivers.",
            UITheme::BgRedAlert(),
            UITheme::ColorRed(),
            UITheme::ColorRed());

        ImGui::Dummy(ImVec2(0.0f, 8.0f * scale_));
        if (LauncherFonts::Small) ImGui::PushFont(LauncherFonts::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
        ImGui::TextWrapped(
            "If you encounter crashes or issues, please open an issue with your launcher/runtime log "
            "on GitLab (%s) or GitHub (%s).",
            kGitLabUrl, kGitHubUrl);
        ImGui::PopStyleColor();
        if (LauncherFonts::Small) ImGui::PopFont();

        ImGui::Dummy(ImVec2(0.0f, 6.0f * scale_));
        {
            const float link_gap = 8.0f * scale_;
            const float link_h = 30.0f * scale_;
            const float link_w = std::min(130.0f * scale_, (body_w - 2.0f * link_gap) / 3.0f);

            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * scale_, 5.0f * scale_));
            if (ImGui::Button("Open GitLab", ImVec2(link_w, link_h))) {
                SDL_OpenURL(kGitLabUrl);
            }
            ImGui::SameLine(0.0f, link_gap);
            if (ImGui::Button("Open GitHub", ImVec2(link_w, link_h))) {
                SDL_OpenURL(kGitHubUrl);
            }
            ImGui::SameLine(0.0f, link_gap);
            if (s_links_copied_timer > 0.0f) {
                ImGui::PushStyleColor(ImGuiCol_Button, UITheme::ColorGreen());
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, UITheme::ColorGreen());
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
                ImGui::Button("Copied!", ImVec2(link_w, link_h));
                ImGui::PopStyleColor(3);
            } else if (ImGui::Button("Copy Links", ImVec2(link_w, link_h))) {
                SDL_SetClipboardText(kBothLinksClipboard);
                s_links_copied_timer = 2.0f;
            }
            ImGui::PopStyleVar();
        }

        ImGui::Dummy(ImVec2(0.0f, 8.0f * scale_));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0.0f, 8.0f * scale_));

        // Bottom action buttons (always visible)
        {
            const float btn_gap = 12.0f * scale_;
            const float btn_h = 38.0f * scale_;
            const float btn_w = std::min(200.0f * scale_, (body_w - btn_gap) * 0.5f);
            const float offset_x = std::max(0.0f, body_w - (btn_w * 2.0f + btn_gap));
            if (offset_x > 0.0f) {
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offset_x);
            }

            // Danger outline button: Decline & Exit
            ImGui::PushStyleColor(ImGuiCol_Button, UITheme::BgRedAlert());
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.30f, 0.10f, 0.10f, 1.00f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.22f, 0.08f, 0.08f, 1.00f));
            ImGui::PushStyleColor(ImGuiCol_Border, UITheme::ColorRed());
            ImGui::PushStyleColor(ImGuiCol_Text, UITheme::ColorRed());
            if (ImGui::Button("Decline & Exit", ImVec2(btn_w, btn_h))) {
                exit_requested_ = true;
                intel_modal_pending_ = false;
                intel_modal_opened_ = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopStyleColor(5);

            ImGui::SameLine(0.0f, btn_gap);

            // Primary solid cyan button: Accept & Continue
            ImGui::PushStyleColor(ImGuiCol_Button, UITheme::ColorCyan());
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, UITheme::ColorCyanHover());
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, UITheme::ColorCyan());
            ImGui::PushStyleColor(ImGuiCol_Border, UITheme::ColorCyan());
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
            if (ImGui::Button("Accept & Continue", ImVec2(btn_w, btn_h))) {
                config_.launcher.intel_warning_accepted = true;
                if (config_.experimental.red_zone_mode == "off") {
                    config_.experimental.red_zone_mode = "frame";
                    UpdateManualCommandFromConfig();
                    process_manager_.AppendLog(
                        "[" + GetCurrentTimeString() +
                        "] [Hardware] Intel Red Zone Protection automatically set to Frame + Fallback.");
                }
                intel_modal_pending_ = false;
                intel_modal_opened_ = false;
                SaveConfig();
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopStyleColor(5);
        }

        ImGui::EndPopup();
    }

    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

void LauncherUI::RenderExitErrorModal() {
    static float s_log_copied_timer = 0.0f;
    if (s_log_copied_timer > 0.0f) {
        s_log_copied_timer = std::max(0.0f, s_log_copied_timer - ImGui::GetIO().DeltaTime);
    }

    if (exit_error_modal_pending_ && !exit_error_modal_opened_) {
        ImGui::OpenPopup(kExitErrorModalId);
        exit_error_modal_opened_ = true;
    }

    if (!exit_error_modal_pending_ && !exit_error_modal_opened_) {
        return;
    }

    const bool is_cpu = (exit_error_kind_ == ExitErrorKind::UnsupportedCpu);
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float max_w = std::max(320.0f, vp->WorkSize.x - 40.0f);
    const float modal_w = std::min(620.0f * scale_, max_w);
    const float pad_x = 22.0f * scale_;
    const float pad_y = 18.0f * scale_;

    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(modal_w, 0.0f), ImGuiCond_Always);

    ImGui::PushStyleColor(ImGuiCol_PopupBg, UITheme::BgWindow());
    ImGui::PushStyleColor(ImGuiCol_Border, UITheme::ColorRed());
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 2.0f * scale_);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad_x, pad_y));

    const ImGuiWindowFlags modal_flags =
        ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoSavedSettings;

    if (ImGui::BeginPopupModal(kExitErrorModalId, nullptr, modal_flags)) {
        const float body_w = ImGui::GetContentRegionAvail().x;
        const float bullet_wrap_w = std::max(180.0f, body_w - 22.0f * scale_);

        rc::ui::SetWidgetScale(scale_);
        if (is_cpu) {
            rc::ui::DrawCalloutBanner(
                "##ExitErrorHeader",
                "UNSUPPORTED CPU DETECTED",
                "Exit code 24 — x86-64-v3 instruction set required.",
                UITheme::BgRedAlert(),
                UITheme::ColorRed(),
                UITheme::ColorRed());
        } else {
            rc::ui::DrawCalloutBanner(
                "##ExitErrorHeader",
                "UNSUPPORTED GAME BUILD DETECTED",
                "Exit code 20 — Unresolved PS4 import.",
                UITheme::BgRedAlert(),
                UITheme::ColorRed(),
                UITheme::ColorRed());
        }

        ImGui::Dummy(ImVec2(0.0f, 8.0f * scale_));

        ImGui::PushStyleColor(ImGuiCol_Text, UITheme::TextSecondary());
        if (is_cpu) {
            ImGui::TextWrapped(
                "Ratchet & Clank's native PS4 code and ReCasted host builds require an x86-64-v3 CPU "
                "(Intel Haswell / 4th gen Core or newer, or AMD Ryzen / Excavator+):");
        } else {
            ImGui::TextWrapped(
                "ReCasted encountered an unsupported PS4 import while launching the game. "
                "Only clean, unmodified v1.09 dumps are supported (CUSA01073, CUSA01047, CUSA01928, CUSA02020):");
        }
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0.0f, 4.0f * scale_));
        if (is_cpu) {
            RenderBulletPoint(
                "Required instructions:",
                "AVX, AVX2, BMI1, BMI2, FMA, F16C, MOVBE, LZCNT, POPCNT, and SSE4.2.",
                bullet_wrap_w, scale_);
            ImGui::Dummy(ImVec2(0.0f, 2.0f * scale_));
            RenderBulletPoint(
                "Note:",
                "If you run on an older CPU, RC_SKIP_CPU_CHECK=1 only bypasses this startup check — unsupported instructions will still crash the process.",
                bullet_wrap_w, scale_);
        } else {
            RenderBulletPoint(
                "Base version 1.00:",
                "Make sure PS4 update v1.09 is properly merged into your game dump before preparing.",
                bullet_wrap_w, scale_);
            ImGui::Dummy(ImVec2(0.0f, 2.0f * scale_));
            RenderBulletPoint(
                "Modified or corrupted files:",
                "Ensure eboot.bin, PRX modules, and imports are clean and unmodified, then re-run preparation in Game Setup.",
                bullet_wrap_w, scale_);
        }

        if (!exit_error_detail_.empty()) {
            ImGui::Dummy(ImVec2(0.0f, 8.0f * scale_));
            rc::ui::DrawCalloutBanner(
                "##ExitErrorDetail",
                "Details from log",
                exit_error_detail_.c_str(),
                UITheme::BgConsole(),
                UITheme::BorderDim(),
                UITheme::TextPrimary());
        }

        ImGui::Dummy(ImVec2(0.0f, 8.0f * scale_));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0.0f, 8.0f * scale_));

        {
            const float btn_gap = 12.0f * scale_;
            const float btn_h = 38.0f * scale_;
            const float btn_w = std::min(180.0f * scale_, (body_w - btn_gap) * 0.5f);
            const float offset_x = std::max(0.0f, body_w - (btn_w * 2.0f + btn_gap));
            if (offset_x > 0.0f) {
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offset_x);
            }

            if (s_log_copied_timer > 0.0f) {
                ImGui::PushStyleColor(ImGuiCol_Button, UITheme::ColorGreen());
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, UITheme::ColorGreen());
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
                ImGui::Button("Copied!", ImVec2(btn_w, btn_h));
                ImGui::PopStyleColor(3);
            } else if (ImGui::Button("Copy Full Log", ImVec2(btn_w, btn_h))) {
                std::string full_log;
                process_manager_.LockLogs([&](const std::vector<std::string>& logs) {
                    for (const auto& l : logs) {
                        full_log += l;
                        full_log += '\n';
                    }
                });
                SDL_SetClipboardText(full_log.c_str());
                s_log_copied_timer = 2.0f;
            }

            ImGui::SameLine(0.0f, btn_gap);

            ImGui::PushStyleColor(ImGuiCol_Button, UITheme::ColorCyan());
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, UITheme::ColorCyanHover());
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, UITheme::ColorCyan());
            ImGui::PushStyleColor(ImGuiCol_Border, UITheme::ColorCyan());
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
            if (ImGui::Button("Close", ImVec2(btn_w, btn_h))) {
                exit_error_modal_pending_ = false;
                exit_error_modal_opened_ = false;
                exit_error_kind_ = ExitErrorKind::None;
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopStyleColor(5);
        }

        ImGui::EndPopup();
    }

    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

} // namespace rc
