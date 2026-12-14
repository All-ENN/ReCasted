#include "ui_theme.h"
#include "embedded_font.h"
#include "common/imgui_font_fallback.h"

namespace rc {

ImFont* LauncherFonts::Regular = nullptr;
ImFont* LauncherFonts::Title = nullptr;
ImFont* LauncherFonts::Button = nullptr;
ImFont* LauncherFonts::Small = nullptr;

void UITheme::LoadFonts(ImGuiIO& io, float scale) {
    if (scale <= 0.0f) scale = 1.0f;
    io.Fonts->Clear();

    ImFontConfig config;
    config.OversampleH = 2;
    config.OversampleV = 2;
    config.PixelSnapH = true;

    // Regular font (crisp, readable on Steam Deck, Desktop and high-DPI 4K displays)
    LauncherFonts::Regular = io.Fonts->AddFontFromMemoryCompressedTTF(
        roboto_medium_compressed_data,
        roboto_medium_compressed_size,
        18.0f * scale,
        &config,
        nullptr
    );
    rc::ui::MergeSystemFallbackFonts(io, 18.0f * scale, true);

    // Title (distinct brand "ReCasted")
    LauncherFonts::Title = io.Fonts->AddFontFromMemoryCompressedTTF(
        roboto_medium_compressed_data,
        roboto_medium_compressed_size,
        28.0f * scale,
        &config,
        nullptr
    );
    rc::ui::MergeSystemFallbackFonts(io, 28.0f * scale, true);

    // Button (for LAUNCH GAME and primary action buttons)
    LauncherFonts::Button = io.Fonts->AddFontFromMemoryCompressedTTF(
        roboto_medium_compressed_data,
        roboto_medium_compressed_size,
        20.0f * scale,
        &config,
        nullptr
    );
    rc::ui::MergeSystemFallbackFonts(io, 20.0f * scale, true);

    // Small / Subtext / Log / Tables (clear, legible subtext)
    LauncherFonts::Small = io.Fonts->AddFontFromMemoryCompressedTTF(
        roboto_medium_compressed_data,
        roboto_medium_compressed_size,
        14.5f * scale,
        &config,
        nullptr
    );
    rc::ui::MergeSystemFallbackFonts(io, 14.5f * scale, true);

    // Default font for all standard ImGui widgets
    io.FontDefault = LauncherFonts::Regular;
}

void UITheme::ApplyStyle(float scale) {
    if (scale <= 0.0f) scale = 1.0f;
    ImGuiStyle& style = ImGui::GetStyle();

    // Reset base style so repeated scaling does not compound
    style = ImGuiStyle();

    // Zero Rounding across all elements (matches * { border-radius: 0 !important; })
    style.WindowRounding    = 0.0f;
    style.ChildRounding     = 0.0f;
    style.FrameRounding     = 0.0f;
    style.PopupRounding     = 0.0f;
    style.ScrollbarRounding = 0.0f;
    style.GrabRounding      = 0.0f;
    style.TabRounding       = 0.0f;

    // Borders & Margins
    style.WindowBorderSize  = 1.0f * scale;
    style.FrameBorderSize   = 1.0f * scale;
    style.PopupBorderSize   = 1.0f * scale;
    style.ChildBorderSize   = 1.0f * scale;
    style.TabBorderSize     = 1.0f * scale;

    style.WindowPadding     = ImVec2(0.0f, 0.0f);
    style.FramePadding      = ImVec2(12.0f * scale, 8.0f * scale);
    style.ItemSpacing       = ImVec2(12.0f * scale, 12.0f * scale);
    style.ItemInnerSpacing  = ImVec2(10.0f * scale, 8.0f * scale);
    style.ScrollbarSize     = 12.0f * scale;

    // Exact palette matching external/launcher/style.css
    ImVec4* colors = style.Colors;

    colors[ImGuiCol_Text]                  = UITheme::TextPrimary();
    colors[ImGuiCol_TextDisabled]          = UITheme::TextDisabled();
    colors[ImGuiCol_WindowBg]              = UITheme::BgWindow();
    colors[ImGuiCol_ChildBg]               = UITheme::BgContent();
    colors[ImGuiCol_PopupBg]               = UITheme::BgCard();
    colors[ImGuiCol_Border]                = UITheme::BorderDim();
    colors[ImGuiCol_BorderShadow]          = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);

    colors[ImGuiCol_FrameBg]               = UITheme::BgInput();
    colors[ImGuiCol_FrameBgHovered]        = UITheme::BgInputHover();
    colors[ImGuiCol_FrameBgActive]         = UITheme::BgInputHover();

    colors[ImGuiCol_TitleBg]               = UITheme::BgSidebar();
    colors[ImGuiCol_TitleBgActive]         = UITheme::BgSidebar();
    colors[ImGuiCol_TitleBgCollapsed]      = UITheme::BgSidebar();

    colors[ImGuiCol_MenuBarBg]             = UITheme::BgSidebar();
    colors[ImGuiCol_ScrollbarBg]           = UITheme::BgConsole();
    colors[ImGuiCol_ScrollbarGrab]         = UITheme::BorderDim();
    colors[ImGuiCol_ScrollbarGrabHovered]  = UITheme::BorderBright();
    colors[ImGuiCol_ScrollbarGrabActive]   = UITheme::ColorCyan();

    colors[ImGuiCol_CheckMark]             = UITheme::ColorCyan();
    colors[ImGuiCol_SliderGrab]            = UITheme::ColorCyan();
    colors[ImGuiCol_SliderGrabActive]      = UITheme::ColorCyanHover();

    colors[ImGuiCol_Button]                = UITheme::BgCard();
    colors[ImGuiCol_ButtonHovered]         = UITheme::BgInputHover();
    colors[ImGuiCol_ButtonActive]          = UITheme::BgCardSub();

    colors[ImGuiCol_Header]                = UITheme::BgCardSub();
    colors[ImGuiCol_HeaderHovered]         = UITheme::BgInputHover();
    colors[ImGuiCol_HeaderActive]          = UITheme::BgContent();

    colors[ImGuiCol_Separator]             = UITheme::BorderDim();
    colors[ImGuiCol_SeparatorHovered]      = UITheme::BorderBright();
    colors[ImGuiCol_SeparatorActive]       = UITheme::ColorCyan();

    colors[ImGuiCol_ResizeGrip]            = UITheme::BorderDim();
    colors[ImGuiCol_ResizeGripHovered]     = UITheme::BorderBright();
    colors[ImGuiCol_ResizeGripActive]      = UITheme::ColorCyan();

    colors[ImGuiCol_Tab]                   = UITheme::BgCardSub();
    colors[ImGuiCol_TabHovered]            = UITheme::BgInputHover();
    colors[ImGuiCol_TabSelected]           = UITheme::BgContent();
    colors[ImGuiCol_TabDimmed]             = UITheme::BgCardSub();
    colors[ImGuiCol_TabDimmedSelected]     = UITheme::BgCard();

    colors[ImGuiCol_TableHeaderBg]         = UITheme::BgCardSub();
    colors[ImGuiCol_TableBorderStrong]     = UITheme::BorderDim();
    colors[ImGuiCol_TableBorderLight]      = UITheme::BorderDim();
    colors[ImGuiCol_TableRowBg]            = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    colors[ImGuiCol_TableRowBgAlt]         = ImVec4(1.00f, 1.00f, 1.00f, 0.02f);

    colors[ImGuiCol_NavHighlight]          = UITheme::ColorCyan();
}

} // namespace rc
