#include "file_patcher.h"
#include <fstream>
#include <sstream>
#include <regex>

namespace rc {

namespace {

std::string ReadFileToString(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::in | std::ios::binary);
    if (!f.is_open()) return "";
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool WriteStringToFile(const std::filesystem::path& path, const std::string& content) {
    std::ofstream f(path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return false;
    f.write(content.data(), content.size());
    return true;
}

std::string TrimWhitespace(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

bool IsCommentedLegalLine(const std::string& trimmed_line) {
    if (trimmed_line.empty() || trimmed_line[0] != '#') return false;
    std::string rest = TrimWhitespace(trimmed_line.substr(1));
    return rest == "-legal";
}

bool ReplaceRegexFirst(std::string& str, const std::regex& re, const std::string& new_val) {
    std::smatch m;
    if (std::regex_search(str, m, re)) {
        std::string repl = m[1].str() + new_val + m[2].str();
        str = str.substr(0, m.position(0)) + repl + str.substr(m.position(0) + m.length(0));
        return true;
    }
    return false;
}

} // namespace

void FilePatcher::ComputePkgMemoryLimits(
    int direct_memory_gb,
    bool unlock_alloc_limits,
    int& out_sysmem_mb,
    int& out_xmem_gpu_mb)
{
    if (!unlock_alloc_limits) {
        out_sysmem_mb = 4608;
        out_xmem_gpu_mb = 1165;
        return;
    }

    // XMemGpu must be a multiple of 4 MB and scale with pixel count above 4K:
    //   8 GiB (<= 4K / 3840x2160) -> 8192 MB / 3072 MB
    //  10 GiB (5K2K / 5120x2160)  -> 10240 MB / 4096 MB (1.33x of 4K)
    //  12 GiB (Dual 4K / 7680x2160) -> 12288 MB / 6144 MB (2.0x of 4K)
    //  16 GiB (intermediate)      -> 16384 MB / 8192 MB
    //  18 GiB (8K / 7680x4320)    -> 18432 MB / 12288 MB (4.0x of 4K)
    if (direct_memory_gb >= 18) {
        out_sysmem_mb = 18432;
        out_xmem_gpu_mb = 12288;
    } else if (direct_memory_gb >= 16) {
        out_sysmem_mb = 16384;
        out_xmem_gpu_mb = 8192;
    } else if (direct_memory_gb >= 12) {
        out_sysmem_mb = 12288;
        out_xmem_gpu_mb = 6144;
    } else if (direct_memory_gb >= 10) {
        out_sysmem_mb = 10240;
        out_xmem_gpu_mb = 4096;
    } else {
        out_sysmem_mb = 8192;
        out_xmem_gpu_mb = 3072;
    }
}

std::string FilePatcher::ComputePatchedPkgSettings(
    const std::string& original,
    bool force_60fps,
    bool motion_blur,
    bool unlock_alloc_limits,
    int direct_memory_gb,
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

    // 2. Motion Blur in RCPS4 Render block (match any field order/whitespace inside Render { ... WindowTitle = "RCPS4" ... })
    std::string val_str = motion_blur ? "true" : "false";
    std::regex rcps4_block_regex(R"(Render\s*\{[^}]*WindowTitle\s*=\s*"RCPS4"[^}]*\})");
    std::smatch block_match;
    if (std::regex_search(text, block_match, rcps4_block_regex)) {
        std::string block = block_match.str(0);
        std::regex mb_line_regex(R"((MotionBlurEnable\s*=\s*)(?:[A-Za-z]+)())");
        if (!ReplaceRegexFirst(block, mb_line_regex, val_str)) {
            size_t brace_pos = block.find('{');
            if (brace_pos != std::string::npos) {
                block.insert(brace_pos + 1, "\n    MotionBlurEnable = " + val_str);
            }
        }
        text = text.substr(0, block_match.position(0)) + block + text.substr(block_match.position(0) + block_match.length(0));
    } else {
        // Fallback for custom or minimal pkg_settings.set
        std::regex generic_render(R"(Render\s*\{)");
        if (std::regex_search(text, generic_render)) {
            std::regex mb_line_regex(R"((MotionBlurEnable\s*=\s*)(?:[A-Za-z]+)())");
            if (!ReplaceRegexFirst(text, mb_line_regex, val_str)) {
                text = std::regex_replace(text, generic_render, "Render {\n    MotionBlurEnable = " + val_str, std::regex_constants::format_first_only);
            }
        } else {
            if (!text.empty() && text.back() != '\n') text += "\n";
            text += "Render {\n    MotionBlurEnable = " + val_str + "\n    WindowTitle = \"RCPS4\"\n}\n";
        }
    }
    out_changes.push_back("MotionBlurEnable = " + val_str + (motion_blur ? " (Motion Blur Enabled)" : " (Motion Blur Disabled)"));

    // 3. Unlock Allocation Limits (?orbis section: SystemMemorySize, EnforceLimits, XMemGpu)
    int sysmem_mb = 4608;
    int xmem_gpu_mb = 1165;
    ComputePkgMemoryLimits(direct_memory_gb, unlock_alloc_limits, sysmem_mb, xmem_gpu_mb);
    const std::string sysmem_str = std::to_string(sysmem_mb);
    const std::string xmem_gpu_str = std::to_string(xmem_gpu_mb);

    size_t pos_orbis = text.find("?orbis");
    if (pos_orbis != std::string::npos) {
        std::string head = text.substr(0, pos_orbis);
        std::string tail = text.substr(pos_orbis);

        std::regex re_sysmem(R"((SystemMemorySize\s*=\s*)\d+(\s*MB))");
        std::regex re_enforce(R"((EnforceLimits\s*=\s*)(?:true|false)())");
        std::regex re_xmemgpu(R"((\[Name\s*=\s*"XMemGpu"\s*\]\s*\.Size\s*=\s*)\d+(\s*MB))");

        if (unlock_alloc_limits) {
            ReplaceRegexFirst(tail, re_sysmem, sysmem_str);
            ReplaceRegexFirst(tail, re_enforce, "false");
            ReplaceRegexFirst(tail, re_xmemgpu, xmem_gpu_str);
            out_changes.push_back("Unlock Allocation Limits: SystemMemorySize = " + sysmem_str +
                                  " MB, EnforceLimits = false, XMemGpu = " + xmem_gpu_str + " MB");
        } else {
            ReplaceRegexFirst(tail, re_sysmem, sysmem_str);
            ReplaceRegexFirst(tail, re_enforce, "true");
            ReplaceRegexFirst(tail, re_xmemgpu, xmem_gpu_str);
            out_changes.push_back("Standard Allocation Limits: SystemMemorySize = " + sysmem_str +
                                  " MB, EnforceLimits = true, XMemGpu = " + xmem_gpu_str + " MB");
        }
        text = head + tail;
    } else if (unlock_alloc_limits) {
        if (!text.empty() && text.back() != '\n') text += "\n";
        text += "?orbis {\n  SystemMemory {\n    SystemMemorySize = " + sysmem_str +
                " MB\n    EnforceLimits = false\n    Limits {\n      [Name=\"XMemGpu\"] .Size = " +
                xmem_gpu_str + " MB\n    }\n  }\n}\n";
        out_changes.push_back("Unlock Allocation Limits: Added ?orbis block with " +
                              sysmem_str + "MB/" + xmem_gpu_str + "MB/EnforceLimits=false");
    }

    return text;
}

std::string FilePatcher::ComputePatchedCommandLine(
    const std::string& original,
    const std::string& res_mode,
    bool framebuffer_1080,
    bool disable_bloom,
    bool cap_texture_streaming,
    bool skip_intro,
    std::vector<std::string>& out_changes)
{
    std::vector<std::string> output_lines;
    std::istringstream stream(original);
    std::string line;
    bool skip_next_framebuffer_arg = false;
    bool handled_legal = false;

    while (std::getline(stream, line)) {
        std::string trimmed = TrimWhitespace(line);
        if (trimmed.empty()) continue;

        if (IsCommentedLegalLine(trimmed)) {
            if (!handled_legal) {
                output_lines.push_back(skip_intro ? "#-legal" : "-legal");
                handled_legal = true;
            }
            continue;
        }

        if (trimmed[0] == '#') {
            // Preserve user comment lines untouched
            output_lines.push_back(trimmed);
            continue;
        }

        std::istringstream iss(trimmed);
        std::string token;
        while (iss >> token) {
            if (skip_next_framebuffer_arg) {
                skip_next_framebuffer_arg = false;
                continue;
            }
            if (token == "-framebuffer") {
                if (!(iss >> token)) {
                    skip_next_framebuffer_arg = true;
                }
                continue;
            }
            if (token == "-no_bloom") continue;
            if (token == "-disable_texture_streaming") continue;
            if (token == "-legal") {
                if (!handled_legal) {
                    output_lines.push_back(skip_intro ? "#-legal" : "-legal");
                    handled_legal = true;
                }
                continue;
            }
            output_lines.push_back(token);
        }
    }

    if (!handled_legal && skip_intro) {
        output_lines.push_back("#-legal");
    }
    if (skip_intro) {
        out_changes.push_back("#-legal (Skip Intro / Legal Screens)");
    }

    // Add resolution framebuffer if needed
    if (res_mode == "900p") {
        output_lines.push_back("-framebuffer");
        output_lines.push_back("900");
        out_changes.push_back("-framebuffer 900 (900p Render Scale)");
    } else if (res_mode == "720p") {
        output_lines.push_back("-framebuffer");
        output_lines.push_back("720");
        out_changes.push_back("-framebuffer 720 (720p Render Scale)");
    } else if (res_mode == "480p") {
        output_lines.push_back("-framebuffer");
        output_lines.push_back("480");
        out_changes.push_back("-framebuffer 480 (480p Render Scale)");
    } else if (res_mode == "240p") {
        output_lines.push_back("-framebuffer");
        output_lines.push_back("240");
        out_changes.push_back("-framebuffer 240 (240p Render Scale)");
    } else if (res_mode == "1440p_neo") {
        out_changes.push_back("PS4 Pro / Neo Mode (1440p -> 2160p)");
    } else if (res_mode == "1080p" && framebuffer_1080) {
        output_lines.push_back("-framebuffer");
        output_lines.push_back("1080");
        out_changes.push_back("-framebuffer 1080 (1080p Render Scale)");
    } else {
        out_changes.push_back("Native Framebuffer (Matches Swapchain)");
    }

    if (disable_bloom) {
        output_lines.push_back("-no_bloom");
        out_changes.push_back("-no_bloom (Bloom Lighting Disabled)");
    }

    if (cap_texture_streaming) {
        output_lines.push_back("-disable_texture_streaming");
        out_changes.push_back("-disable_texture_streaming (Capped Texture Streaming)");
    }

    std::string result;
    for (size_t i = 0; i < output_lines.size(); ++i) {
        result += output_lines[i];
        if (i + 1 < output_lines.size()) {
            result += "\n";
        }
    }
    result += "\n";
    return result;
}

bool FilePatcher::SyncFromPkgSettings(
    const std::string& content,
    LauncherConfig& config,
    std::vector<std::string>* out_notes)
{
    if (content.empty()) return false;
    bool changed = false;

    // 1. Game.Force60FPS (last non-commented occurrence wins; defaults false if absent)
    bool file_force_60 = false;
    {
        std::istringstream iss(content);
        std::string line;
        std::regex re_f60(R"(^\s*Game\.Force60FPS\s*=\s*(true|false))");
        std::smatch m;
        while (std::getline(iss, line)) {
            if (std::regex_search(line, m, re_f60)) {
                file_force_60 = (m[1].str() == "true");
            }
        }
    }
    if (config.graphics.force_60fps != file_force_60) {
        config.graphics.force_60fps = file_force_60;
        if (!file_force_60) {
            config.graphics.fps_target = 30;
        } else if (config.graphics.fps_target < 60) {
            config.graphics.fps_target = 60;
        }
        changed = true;
        if (out_notes) {
            out_notes->push_back(std::string("Game.Force60FPS=") + (file_force_60 ? "true" : "false"));
        }
    }

    // 2. MotionBlurEnable inside Render { ... WindowTitle = "RCPS4" ... }
    bool file_motion_blur = true;
    {
        std::regex rcps4_block_regex(R"(Render\s*\{[^}]*WindowTitle\s*=\s*"RCPS4"[^}]*\})");
        std::smatch block_match;
        if (std::regex_search(content, block_match, rcps4_block_regex)) {
            std::string block = block_match.str(0);
            std::regex mb_re(R"(MotionBlurEnable\s*=\s*(true|false))");
            std::smatch m;
            if (std::regex_search(block, m, mb_re)) {
                file_motion_blur = (m[1].str() == "true");
            }
        }
    }
    if (config.graphics.motion_blur != file_motion_blur) {
        config.graphics.motion_blur = file_motion_blur;
        changed = true;
        if (out_notes) {
            out_notes->push_back(std::string("MotionBlurEnable=") + (file_motion_blur ? "true" : "false"));
        }
    }

    // 3. ?orbis allocation limits
    size_t pos_orbis = content.find("?orbis");
    if (pos_orbis != std::string::npos) {
        std::string tail = content.substr(pos_orbis);
        std::regex re_sysmem(R"(SystemMemorySize\s*=\s*(\d+)\s*MB)");
        std::regex re_enforce(R"(EnforceLimits\s*=\s*(true|false))");
        std::regex re_xmemgpu(R"(\[Name\s*=\s*"XMemGpu"\s*\]\s*\.Size\s*=\s*(\d+)\s*MB)");

        bool unlocked = false;
        int file_sysmem_mb = 0;
        int file_xmem_gpu_mb = 0;
        std::smatch m;
        if (std::regex_search(tail, m, re_enforce) && m[1].str() == "false") {
            unlocked = true;
        }
        if (std::regex_search(tail, m, re_sysmem)) {
            file_sysmem_mb = std::stoi(m[1].str());
            if (file_sysmem_mb > 4608) {
                unlocked = true;
            }
        }
        if (std::regex_search(tail, m, re_xmemgpu)) {
            file_xmem_gpu_mb = std::stoi(m[1].str());
            if (file_xmem_gpu_mb > 1165) {
                unlocked = true;
            }
        }

        if (config.graphics.unlock_alloc_limits != unlocked) {
            config.graphics.unlock_alloc_limits = unlocked;
            changed = true;
            if (out_notes) {
                out_notes->push_back(unlocked ? "UnlockAllocLimits=on" : "UnlockAllocLimits=off");
            }
        }
        if (unlocked) {
            int min_gb = 8;
            if (file_sysmem_mb > 16384 || file_xmem_gpu_mb > 8192) min_gb = 18;
            else if (file_sysmem_mb > 12288 || file_xmem_gpu_mb > 6144) min_gb = 16;
            else if (file_sysmem_mb > 10240 || file_xmem_gpu_mb > 4096) min_gb = 12;
            else if (file_sysmem_mb > 8192 || file_xmem_gpu_mb > 3072) min_gb = 10;
            if (config.graphics.direct_memory_gb < min_gb) {
                config.graphics.direct_memory_gb = min_gb;
                changed = true;
                if (out_notes) {
                    out_notes->push_back("RC_DMEM_MB bumped to " + std::to_string(min_gb) + " GiB for unlocked limits");
                }
            }
        }
    }

    return changed;
}

bool FilePatcher::SyncFromCommandLine(
    const std::string& content,
    LauncherConfig& config,
    std::vector<std::string>* out_notes)
{
    if (content.empty()) return false;
    bool changed = false;

    std::string fb_value;
    bool has_no_bloom = false;
    bool has_cap_tex = false;
    bool saw_active_legal = false;
    bool saw_commented_legal = false;
    bool expect_fb_val = false;

    std::istringstream stream(content);
    std::string line;
    while (std::getline(stream, line)) {
        std::string trimmed = TrimWhitespace(line);
        if (trimmed.empty()) continue;

        if (IsCommentedLegalLine(trimmed)) {
            saw_commented_legal = true;
            continue;
        }
        if (trimmed[0] == '#') continue;

        std::istringstream iss(trimmed);
        std::string token;
        while (iss >> token) {
            if (expect_fb_val) {
                fb_value = token;
                expect_fb_val = false;
                continue;
            }
            if (token == "-framebuffer") {
                if (!(iss >> fb_value)) {
                    expect_fb_val = true;
                }
            } else if (token == "-no_bloom") {
                has_no_bloom = true;
            } else if (token == "-disable_texture_streaming") {
                has_cap_tex = true;
            } else if (token == "-legal") {
                saw_active_legal = true;
            }
        }
    }

    std::string parsed_res = config.graphics.resolution_mode;
    bool parsed_fb_1080 = false;
    if (fb_value == "900") parsed_res = "900p";
    else if (fb_value == "720") parsed_res = "720p";
    else if (fb_value == "480") parsed_res = "480p";
    else if (fb_value == "240") parsed_res = "240p";
    else if (fb_value == "1080") {
        if (parsed_res != "1440p_neo") {
            parsed_res = "1080p";
            parsed_fb_1080 = true;
        }
    } else if (fb_value.empty()) {
        if (parsed_res == "900p" || parsed_res == "720p" || parsed_res == "480p" || parsed_res == "240p") {
            parsed_res = "1080p";
        }
    }

    if (config.graphics.resolution_mode != parsed_res) {
        config.graphics.resolution_mode = parsed_res;
        changed = true;
        if (out_notes) out_notes->push_back("resolution_mode=" + parsed_res);
    }

    if (config.graphics.framebuffer_1080 != parsed_fb_1080) {
        config.graphics.framebuffer_1080 = parsed_fb_1080;
        changed = true;
        if (out_notes) out_notes->push_back(std::string("framebuffer_1080=") + (parsed_fb_1080 ? "true" : "false"));
    }

    if (config.graphics.disable_bloom != has_no_bloom) {
        config.graphics.disable_bloom = has_no_bloom;
        changed = true;
        if (out_notes) out_notes->push_back(has_no_bloom ? "-no_bloom=on" : "-no_bloom=off");
    }

    if (config.graphics.cap_texture_streaming != has_cap_tex) {
        config.graphics.cap_texture_streaming = has_cap_tex;
        changed = true;
        if (out_notes) out_notes->push_back(has_cap_tex ? "-disable_texture_streaming=on" : "-disable_texture_streaming=off");
    }

    bool file_skip_intro = config.graphics.skip_intro;
    if (saw_commented_legal && !saw_active_legal) file_skip_intro = true;
    else if (saw_active_legal) file_skip_intro = false;

    if (config.graphics.skip_intro != file_skip_intro) {
        config.graphics.skip_intro = file_skip_intro;
        changed = true;
        if (out_notes) out_notes->push_back(file_skip_intro ? "skip_intro=on (#-legal)" : "skip_intro=off (-legal)");
    }

    return changed;
}

bool FilePatcher::SyncFromGameFiles(
    const std::filesystem::path& game_dir,
    LauncherConfig& config,
    std::vector<std::string>* out_notes)
{
    bool changed = false;
    std::error_code ec;
    std::filesystem::path p_path = game_dir / "pkg_settings.set";
    if (std::filesystem::exists(p_path, ec)) {
        if (SyncFromPkgSettings(ReadFileToString(p_path), config, out_notes)) {
            changed = true;
        }
    }
    std::filesystem::path c_path = game_dir / "commandline.txt";
    if (std::filesystem::exists(c_path, ec)) {
        if (SyncFromCommandLine(ReadFileToString(c_path), config, out_notes)) {
            changed = true;
        }
    }
    return changed;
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
        p.content_preview = ComputePatchedPkgSettings(orig, config.graphics.force_60fps, config.graphics.motion_blur, config.graphics.unlock_alloc_limits, config.graphics.direct_memory_gb, p.changes_applied);
        previews.push_back(p);
    }

    // 2. commandline.txt preview
    {
        FileModificationPreview p;
        p.file_name = "commandline.txt";
        std::filesystem::path c_path = game_dir / "commandline.txt";
        std::string orig = ReadFileToString(c_path);
        if (orig.empty()) {
            orig = "-archive asset_archive/toc\n-warn review\n-legal\n-sku eu\n";
        }
        p.content_preview = ComputePatchedCommandLine(orig, config.graphics.resolution_mode, config.graphics.framebuffer_1080, config.graphics.disable_bloom, config.graphics.cap_texture_streaming, config.graphics.skip_intro, p.changes_applied);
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
