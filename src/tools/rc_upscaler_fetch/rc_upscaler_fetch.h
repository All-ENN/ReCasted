// SPDX-License-Identifier: MIT
// Library + optional CLI for fetching official vendor SDK DLLs (SHA-256 verified)
// and extracting upscaler assets locally into <app_dir>/upscalers/<name>/.
// Zero proprietary binaries or weights are bundled or mirrored.
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace rc::fetch {

enum class UpscalerAssetId {
    Dlss,
    DlssG,
    Fsr4,
    XeSs,
    XeFg,
};

struct UpscalerAssetInfo {
    UpscalerAssetId id;
    const char* key;           // "dlss", "dlssg", "fsr4", "xess", "xefg"
    const char* display_name;  // Human-readable name
    const char* vendor;        // "NVIDIA", "AMD", "Intel"
    const char* sdk_label;     // e.g. "NVIDIA DLSS v310.9.16"
    const char* url;           // Official vendor GitHub raw URL
    uint64_t expected_size;    // Exact byte count
    const char* sha256;        // Expected SHA-256 (lowercase hex)
    const char* license_url;   // Official vendor license URL
    const char* bridge_base;   // e.g. "librc_upscaler_dlss"
    const char* asset_subdir;  // Relative to <app_dir>/upscalers/, e.g. "fsr4/fsr4_shaders"
    const char* local_filename;// Expected DLL/SO filename when importing locally
};

struct UpscalerAssetStatus {
    bool bridge_present{false};
    bool assets_present{false};
    bool system_ngx_present{false}; // Linux libnvidia-ngx.so.1 status for DLSS/DLSS-G
    bool ready{false};
    uint64_t asset_bytes{0};
    std::string detail;
};

using LogFn = std::function<void(const std::string& line)>;
using ProgressFn = std::function<void(float fraction, const std::string& stage)>;

const std::vector<UpscalerAssetInfo>& GetUpscalerCatalog();
const UpscalerAssetInfo* FindUpscalerInfo(UpscalerAssetId id);
const UpscalerAssetInfo* FindUpscalerInfoByKey(const std::string& key);

std::filesystem::path GetBridgePluginPath(const std::filesystem::path& app_dir,
                                          UpscalerAssetId id);
std::filesystem::path GetUpscalerAssetRoot(const std::filesystem::path& app_dir,
                                           UpscalerAssetId id);

UpscalerAssetStatus InspectUpscalerStatus(const std::filesystem::path& app_dir,
                                          UpscalerAssetId id);

bool DownloadAndExtractAsset(const std::filesystem::path& app_dir,
                             UpscalerAssetId id,
                             const ProgressFn& progress,
                             const LogFn& log,
                             const std::atomic<bool>* cancel_flag,
                             std::string* out_error);

bool ExtractFromLocalFile(const std::filesystem::path& app_dir,
                          UpscalerAssetId id,
                          const std::filesystem::path& local_file,
                          const LogFn& log,
                          std::string* out_error);

bool RemoveUpscalerAssets(const std::filesystem::path& app_dir,
                          UpscalerAssetId id,
                          std::string* out_error);

} // namespace rc::fetch
