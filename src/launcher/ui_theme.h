#pragma once

#include "../../libs/imgui/imgui.h"

namespace rc {

struct LauncherFonts {
    static ImFont* Regular;
    static ImFont* Title;
    static ImFont* Button;
    static ImFont* Small;
};

class UITheme {
public:
    static void ApplyStyle(float scale = 1.0f);
    static void LoadFonts(ImGuiIO& io, float scale = 1.0f);

    static float HeaderHeight(float scale = 1.0f) { return 56.0f * scale; }
    static float SidebarWidth(float scale = 1.0f) { return 216.0f * scale; }

    // Exact palette matching external/launcher/style.css
    static ImVec4 BgWindow()         { return ImVec4(0.094f, 0.094f, 0.094f, 1.00f); } // #181818
    static ImVec4 BgSidebar()        { return ImVec4(0.125f, 0.125f, 0.125f, 1.00f); } // #202020
    static ImVec4 BgContent()        { return ImVec4(0.141f, 0.141f, 0.141f, 1.00f); } // #242424
    static ImVec4 BgCard()           { return ImVec4(0.169f, 0.169f, 0.169f, 1.00f); } // #2b2b2b
    static ImVec4 BgCardSub()        { return ImVec4(0.129f, 0.129f, 0.129f, 1.00f); } // #212121
    static ImVec4 BgInput()          { return ImVec4(0.106f, 0.106f, 0.106f, 1.00f); } // #1b1b1b
    static ImVec4 BgInputHover()     { return ImVec4(0.200f, 0.200f, 0.200f, 1.00f); } // #333333
    static ImVec4 BgConsole()        { return ImVec4(0.071f, 0.071f, 0.071f, 1.00f); } // #121212
    static ImVec4 BgRedAlert()       { return ImVec4(0.145f, 0.067f, 0.067f, 1.00f); } // #251111
    static ImVec4 BgCyanTint()       { return ImVec4(0.078f, 0.157f, 0.184f, 1.00f); } // #14282f

    static ImVec4 BorderDim()        { return ImVec4(0.220f, 0.220f, 0.220f, 1.00f); } // #383838
    static ImVec4 BorderBright()     { return ImVec4(0.306f, 0.306f, 0.306f, 1.00f); } // #4e4e4e
    static ImVec4 BorderActive()     { return ImVec4(0.000f, 0.824f, 1.000f, 1.00f); } // #00d2ff

    static ImVec4 ColorCyan()        { return ImVec4(0.000f, 0.824f, 1.000f, 1.00f); } // #00d2ff
    static ImVec4 ColorCyanHover()   { return ImVec4(0.220f, 0.863f, 1.000f, 1.00f); } // #38dcff
    static ImVec4 ColorOrange()      { return ImVec4(1.000f, 0.549f, 0.000f, 1.00f); } // #ff8c00
    static ImVec4 ColorOrangeHover() { return ImVec4(1.000f, 0.627f, 0.141f, 1.00f); } // #ffa024
    static ImVec4 ColorGreen()       { return ImVec4(0.247f, 0.725f, 0.314f, 1.00f); } // #3fb950
    static ImVec4 ColorWarn()        { return ImVec4(0.890f, 0.702f, 0.255f, 1.00f); } // #e3b341
    static ImVec4 ColorRed()         { return ImVec4(0.973f, 0.318f, 0.286f, 1.00f); } // #f85149

    static ImVec4 TextPrimary()      { return ImVec4(1.000f, 1.000f, 1.000f, 1.00f); } // #ffffff
    static ImVec4 TextSecondary()    { return ImVec4(0.816f, 0.816f, 0.816f, 1.00f); } // #d0d0d0
    static ImVec4 TextMuted()        { return ImVec4(0.549f, 0.549f, 0.549f, 1.00f); } // #8c8c8c
    static ImVec4 TextDisabled()     { return ImVec4(0.333f, 0.333f, 0.333f, 1.00f); } // #555555
};

} // namespace rc
