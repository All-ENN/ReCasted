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

    static bool SyncFromPkgSettings(const std::string& content, LauncherConfig& config, std::vector<std::string>* out_notes = nullptr);
    static bool SyncFromCommandLine(const std::string& content, LauncherConfig& config, std::vector<std::string>* out_notes = nullptr);
    static bool SyncFromGameFiles(const std::filesystem::path& game_dir, LauncherConfig& config, std::vector<std::string>* out_notes = nullptr);

    static void ComputePkgMemoryLimits(int direct_memory_gb, bool unlock_alloc_limits, int& out_sysmem_mb, int& out_xmem_gpu_mb);
    static std::string ComputePatchedPkgSettings(const std::string& original, bool force_60fps, bool motion_blur, bool unlock_alloc_limits, int direct_memory_gb, std::vector<std::string>& out_changes);
    static std::string ComputePatchedCommandLine(const std::string& original, const std::string& res_mode, bool framebuffer_1080, bool disable_bloom, bool cap_texture_streaming, bool skip_intro, std::vector<std::string>& out_changes);
};

} // namespace rc
