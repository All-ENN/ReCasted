#pragma once

#include <string>
#include <vector>
#include <filesystem>
#include "config.h"

namespace rc {

struct FileModificationPreview {
    std::string file_name;
    std::vector<std::string> changes_applied;
    std::string content_preview;
};

class FilePatcher {
public:
    static bool ApplyAll(const std::filesystem::path& game_dir, const LauncherConfig& config, std::string* error_msg = nullptr);
    static std::vector<FileModificationPreview> GeneratePreview(const std::filesystem::path& game_dir, const LauncherConfig& config);

    static std::string ComputePatchedPkgSettings(const std::string& original, bool force_60fps, bool motion_blur, bool unlock_alloc_limits, std::vector<std::string>& out_changes);
    static std::string ComputePatchedCommandLine(const std::string& original, const std::string& res_mode, bool disable_bloom, bool cap_texture_streaming, std::vector<std::string>& out_changes);
};

} // namespace rc
