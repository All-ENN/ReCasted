#include "file_patcher.h"
#include <fstream>
#include <sstream>
#include <regex>
#include <iostream>

namespace rc {

static std::string ReadFileToString(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::in | std::ios::binary);
    if (!f.is_open()) return "";
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static bool WriteStringToFile(const std::filesystem::path& path, const std::string& content) {
    std::ofstream f(path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return false;
    f.write(content.data(), content.size());
    return true;
}

std::string FilePatcher::ComputePatchedPkgSettings(
    const std::string& original,
    bool force_60fps,
    bool motion_blur,
    std::vector<std::string>& out_changes)
{
    std::string text = original;

    // 1. Force 60 FPS
    std::regex force60_regex(R"((Game\.Force60FPS\s*=\s*)(true|false))");
    if (force_60fps) {
        if (std::regex_search(text, force60_regex)) {
            text = std::regex_replace(text, force60_regex, "$1true");
        } else {
            if (!text.empty() && text.back() != '\n') text += "\n";
            text += "Game.Force60FPS = true\n";
        }
        out_changes.push_back("Game.Force60FPS = true (Unlocked 60 FPS)");
    } else {
        if (std::regex_search(text, force60_regex)) {
            text = std::regex_replace(text, force60_regex, "$1false");
            out_changes.push_back("Game.Force60FPS = false (Capped 30 FPS)");
        }
    }

    // 2. Motion Blur in RCPS4 Render block
    // Specifically target the Render block with WindowTitle = "RCPS4"
    std::regex rcps4_mb_regex(R"(Render\s*\{\s*MotionBlurEnable\s*=\s*(?:true|false)\s*WindowTitle\s*=\s*\"RCPS4\")");
    std::regex rcps4_render_regex(R"(Render\s*\{\s*WindowTitle\s*=\s*\"RCPS4\")");

    std::string val_str = motion_blur ? "true" : "false";
    std::string replacement = "Render {\n    MotionBlurEnable = " + val_str + "\n    WindowTitle = \"RCPS4\"";

    if (std::regex_search(text, rcps4_mb_regex)) {
        text = std::regex_replace(text, rcps4_mb_regex, replacement);
    } else if (std::regex_search(text, rcps4_render_regex)) {
        text = std::regex_replace(text, rcps4_render_regex, replacement);
    } else {
        // Fallback for custom or minimal pkg_settings.set
        std::regex generic_render(R"(Render\s*\{)");
        if (std::regex_search(text, generic_render)) {
            text = std::regex_replace(text, generic_render, "Render {\n    MotionBlurEnable = " + val_str);
        } else {
            if (!text.empty() && text.back() != '\n') text += "\n";
            text += "Render {\n    MotionBlurEnable = " + val_str + "\n    WindowTitle = \"RCPS4\"\n}\n";
        }
    }
    out_changes.push_back("MotionBlurEnable = " + val_str + (motion_blur ? " (Motion Blur Enabled)" : " (Motion Blur Disabled)"));

    return text;
}

std::string FilePatcher::ComputePatchedCommandLine(
    const std::string& original,
    const std::string& res_mode,
    bool disable_bloom,
    bool cap_texture_streaming,
    std::vector<std::string>& out_changes)
{
    // Parse tokens / lines from original commandline.txt
    std::vector<std::string> tokens;
    std::istringstream iss(original);
    std::string token;
    while (iss >> token) {
        tokens.push_back(token);
    }

    // Filter out existing -framebuffer <val>, -no_bloom, -disable_texture_streaming
    std::vector<std::string> filtered;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i] == "-framebuffer") {
            if (i + 1 < tokens.size()) {
                i++; // skip value
            }
            continue;
        }
        if (tokens[i] == "-no_bloom") continue;
        if (tokens[i] == "-disable_texture_streaming") continue;
        filtered.push_back(tokens[i]);
    }

    // Add resolution framebuffer if needed
    if (res_mode == "900p") {
        filtered.push_back("-framebuffer");
        filtered.push_back("900");
        out_changes.push_back("-framebuffer 900 (900p Native Resolution)");
    } else if (res_mode == "720p") {
        filtered.push_back("-framebuffer");
        filtered.push_back("720");
        out_changes.push_back("-framebuffer 720 (720p Native Resolution / Deck)");
    } else if (res_mode == "480p") {
        filtered.push_back("-framebuffer");
        filtered.push_back("480");
        out_changes.push_back("-framebuffer 480 (480p Native Resolution)");
    } else if (res_mode == "240p") {
        filtered.push_back("-framebuffer");
        filtered.push_back("240");
        out_changes.push_back("-framebuffer 240 (240p Retro Resolution)");
    } else if (res_mode == "1440p_neo") {
        out_changes.push_back("Neo Pro Mode (1440p -> 2160p reprojection via GPU)");
    } else {
        out_changes.push_back("1080p Standard Framebuffer");
    }

    // Add bloom toggle
    if (disable_bloom) {
        filtered.push_back("-no_bloom");
        out_changes.push_back("-no_bloom (Bloom Lighting Disabled)");
    }

    // Add texture streaming toggle
    if (cap_texture_streaming) {
        filtered.push_back("-disable_texture_streaming");
        out_changes.push_back("-disable_texture_streaming (Capped Texture Streaming)");
    }

    // Build formatted output (one argument per line or spaced)
    std::string result;
    for (size_t i = 0; i < filtered.size(); ++i) {
        result += filtered[i];
        if (i + 1 < filtered.size()) {
            result += "\n";
        }
    }
    result += "\n";
    return result;
}

std::vector<FileModificationPreview> FilePatcher::GeneratePreview(
    const std::filesystem::path& game_dir,
    const LauncherConfig& config)
{
    std::vector<FileModificationPreview> previews;

    // 1. pkg_settings.set preview
    {
        FileModificationPreview p;
        p.file_name = "pkg_settings.set";
        std::filesystem::path p_path = game_dir / "pkg_settings.set";
        std::string orig = ReadFileToString(p_path);
        if (orig.empty()) {
            orig = "Render {\n    WindowTitle = \"RCPS4\"\n}\n";
        }
        p.content_preview = ComputePatchedPkgSettings(orig, config.graphics.force_60fps, config.graphics.motion_blur, p.changes_applied);
        previews.push_back(p);
    }

    // 2. commandline.txt preview
    {
        FileModificationPreview p;
        p.file_name = "commandline.txt";
        std::filesystem::path c_path = game_dir / "commandline.txt";
        std::string orig = ReadFileToString(c_path);
        if (orig.empty()) {
            orig = "-archive asset_archive/toc\n-warn review\n-sku eu\n";
        }
        p.content_preview = ComputePatchedCommandLine(orig, config.graphics.resolution_mode, config.graphics.disable_bloom, config.graphics.cap_texture_streaming, p.changes_applied);
        previews.push_back(p);
    }

    return previews;
}

bool FilePatcher::ApplyAll(
    const std::filesystem::path& game_dir,
    const LauncherConfig& config,
    std::string* error_msg)
{
    auto previews = GeneratePreview(game_dir, config);
    for (const auto& p : previews) {
        std::filesystem::path target = game_dir / p.file_name;
        if (!WriteStringToFile(target, p.content_preview)) {
            if (error_msg) *error_msg = "Failed to write " + target.string();
            return false;
        }
    }
    return true;
}

} // namespace rc
