// SPDX-License-Identifier: MIT
#include "rc_upscaler_fetch.h"
#include "fsr4_extract.h"
#include "http_fetch.h"
#include "sha256.h"
#include "xess_extract.h"

#include <fstream>

#if !defined(_WIN32)
#include <dlfcn.h>
#endif

namespace rc::fetch {

namespace {

std::string BridgeExt() {
#if defined(_WIN32)
    return ".dll";
#else
    return ".so";
#endif
}

bool HasSystemNgx() {
#if defined(_WIN32)
    return true;
#else
    static bool checked = false;
    static bool present = false;
    if (!checked) {
        checked = true;
        if (void* h = dlopen("libnvidia-ngx.so.1", RTLD_LAZY | RTLD_LOCAL)) {
            dlclose(h);
            present = true;
        }
    }
    return present;
#endif
}

uint64_t DirectoryBytes(const std::filesystem::path& dir) {
    std::error_code ec;
    uint64_t total = 0;
    if (!std::filesystem::is_directory(dir, ec)) return 0;
    for (const auto& e : std::filesystem::recursive_directory_iterator(dir, ec)) {
        if (e.is_regular_file(ec)) {
            total += e.file_size(ec);
        }
    }
    return total;
}

bool WriteFile(const std::filesystem::path& path, const std::vector<uint8_t>& data,
               std::string* out_error) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) {
        if (out_error) *out_error = "Failed to open " + path.string();
        return false;
    }
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!f) {
        if (out_error) *out_error = "Failed to write " + path.string();
        return false;
    }
    return true;
}

bool ReadFileBytes(const std::filesystem::path& path, std::vector<uint8_t>& out,
                   std::string* out_error) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) {
        if (out_error) *out_error = "Failed to open " + path.string();
        return false;
    }
    const auto sz = f.tellg();
    if (sz <= 0 || sz > 128 * 1024 * 1024) {
        if (out_error) *out_error = "Invalid file size: " + path.string();
        return false;
    }
    out.resize(static_cast<size_t>(sz));
    f.seekg(0, std::ios::beg);
    if (!f.read(reinterpret_cast<char*>(out.data()), sz)) {
        if (out_error) *out_error = "Failed to read " + path.string();
        return false;
    }
    return true;
}

bool ProcessBytes(const std::filesystem::path& app_dir, UpscalerAssetId id,
                  const std::vector<uint8_t>& bytes, const LogFn& log, std::string* out_error) {
    const auto* info = FindUpscalerInfo(id);
    if (!info) {
        if (out_error) *out_error = "Unknown upscaler id";
        return false;
    }
    if (info->sha256 && info->sha256[0] != '\0') {
        const std::string got = Sha256::DigestHex(bytes.data(), bytes.size());
        if (got != info->sha256) {
            if (out_error) {
                *out_error = std::string("SHA-256 mismatch: got ") + got +
                             ", expected " + info->sha256;
            }
            return false;
        }
    }

    const std::filesystem::path target_dir = GetUpscalerAssetRoot(app_dir, id);
    if (id == UpscalerAssetId::Dlss || id == UpscalerAssetId::DlssG) {
        return WriteFile(target_dir / info->local_filename, bytes, out_error);
    }

    // Stage into a temp sibling directory and swap atomically on success.
    std::error_code ec;
    const std::filesystem::path tmp_dir = target_dir.parent_path() / (std::string(".tmp_") + info->key);
    std::filesystem::remove_all(tmp_dir, ec);
    bool ok = false;
    try {
        if (id == UpscalerAssetId::Fsr4) {
            ok = ExtractFsr4FromSdkBytes(bytes, tmp_dir, log, out_error);
        } else if (id == UpscalerAssetId::XeSs) {
            ok = ExtractXessSrFromSdkBytes(bytes, tmp_dir, log, out_error);
        } else if (id == UpscalerAssetId::XeFg) {
            ok = ExtractXefgFromSdkBytes(bytes, tmp_dir, log, out_error);
        }
    } catch (const std::exception& e) {
        if (out_error) *out_error = std::string("Extraction failed: ") + e.what();
        ok = false;
    } catch (...) {
        if (out_error) *out_error = "Extraction failed: unknown exception";
        ok = false;
    }
    if (!ok) {
        std::filesystem::remove_all(tmp_dir, ec);
        return false;
    }
    std::filesystem::remove_all(target_dir, ec);
    std::filesystem::create_directories(target_dir.parent_path(), ec);
    std::filesystem::rename(tmp_dir, target_dir, ec);
    if (ec) {
        std::filesystem::remove_all(tmp_dir, ec);
        if (out_error) *out_error = "Failed to finalize directory: " + target_dir.string();
        return false;
    }
    return true;
}

} // namespace

const std::vector<UpscalerAssetInfo>& GetUpscalerCatalog() {
    static const std::vector<UpscalerAssetInfo> catalog = {
        {
            UpscalerAssetId::Dlss, "dlss", "NVIDIA DLSS (SR)", "NVIDIA", "DLSS v310.9.16",
#if defined(_WIN32)
            "https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16/lib/Windows_x86_64/rel/nvngx_dlss.dll",
            58956912ull,
            "d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e",
            "https://github.com/NVIDIA/DLSS/blob/v310.9.16/LICENSE.txt",
            "librc_upscaler_dlss", "dlss", "nvngx_dlss.dll",
#else
            "https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16/lib/Linux_x86_64/rel/libnvidia-ngx-dlss.so.310.9.16",
            59481944ull,
            "",
            "https://github.com/NVIDIA/DLSS/blob/v310.9.16/LICENSE.txt",
            "librc_upscaler_dlss", "dlss", "libnvidia-ngx-dlss.so.310.9.16",
#endif
        },
        {
            UpscalerAssetId::DlssG, "dlssg", "NVIDIA DLSS-G (FG)", "NVIDIA", "DLSS v310.9.16",
#if defined(_WIN32)
            "https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16/lib/Windows_x86_64/rel/nvngx_dlssg.dll",
            7506544ull,
            "8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7",
            "https://github.com/NVIDIA/DLSS/blob/v310.9.16/LICENSE.txt",
            "librc_upscaler_dlss", "dlss", "nvngx_dlssg.dll",
#else
            "https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16/lib/Linux_x86_64/rel/libnvidia-ngx-dlssg.so.310.9.16",
            7391232ull,
            "",
            "https://github.com/NVIDIA/DLSS/blob/v310.9.16/LICENSE.txt",
            "librc_upscaler_dlss", "dlss", "libnvidia-ngx-dlssg.so.310.9.16",
#endif
        },
        {
            UpscalerAssetId::Fsr4, "fsr4", "AMD FSR 4.1.2 (INT8)", "AMD", "FidelityFX SDK v2.4.0",
            "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/v2.4.0/Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll",
            36135696ull,
            "4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7",
            "https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/v2.4.0/docs/license.md",
            "librc_upscaler_fsr4", "fsr4/fsr4_shaders", "amd_fidelityfx_upscaler_vk.dll",
        },
        {
            UpscalerAssetId::XeSs, "xess", "Intel XeSS 2.0.2 (DP4a)", "Intel", "XeSS SDK v3.0.2",
            "https://raw.githubusercontent.com/intel/xess/v3.0.2/bin/libxess.dll",
            77795704ull,
            "251659dd84a3e84de67c886a4186e01f3eca49b00641906fe38bb6b807e5d5b7",
            "https://github.com/intel/xess/blob/v3.0.2/LICENSE.txt",
            "librc_upscaler_xess", "xess", "libxess.dll",
        },
        {
            UpscalerAssetId::XeFg, "xefg", "Intel XeFG 1.3 (FG)", "Intel", "XeSS SDK v3.0.2",
            "https://raw.githubusercontent.com/intel/xess/v3.0.2/bin/libxess_fg.dll",
            22957432ull,
            "ec5e0c65e075570c6ede72618bb666d0be0c2e10b2ea9762c0fe8cb8e375ab27",
            "https://github.com/intel/xess/blob/v3.0.2/LICENSE.txt",
            "librc_upscaler_xefg", "xefg/xefg_models", "libxess_fg.dll",
        },
    };
    return catalog;
}

const UpscalerAssetInfo* FindUpscalerInfo(UpscalerAssetId id) {
    for (const auto& item : GetUpscalerCatalog()) {
        if (item.id == id) return &item;
    }
    return nullptr;
}

const UpscalerAssetInfo* FindUpscalerInfoByKey(const std::string& key) {
    for (const auto& item : GetUpscalerCatalog()) {
        if (key == item.key) return &item;
    }
    return nullptr;
}

std::filesystem::path GetBridgePluginPath(const std::filesystem::path& app_dir,
                                          UpscalerAssetId id) {
    const auto* info = FindUpscalerInfo(id);
    if (!info) return {};
    return app_dir / (std::string(info->bridge_base) + BridgeExt());
}

std::filesystem::path GetUpscalerAssetRoot(const std::filesystem::path& app_dir,
                                           UpscalerAssetId id) {
    const auto* info = FindUpscalerInfo(id);
    if (!info) return {};
    return app_dir / "upscalers" / info->asset_subdir;
}

UpscalerAssetStatus InspectUpscalerStatus(const std::filesystem::path& app_dir,
                                          UpscalerAssetId id) {
    UpscalerAssetStatus st;
    const auto* info = FindUpscalerInfo(id);
    if (!info) return st;
    std::error_code ec;
    const auto bridge = GetBridgePluginPath(app_dir, id);
    st.bridge_present = std::filesystem::is_regular_file(bridge, ec);

    const auto root = GetUpscalerAssetRoot(app_dir, id);
    if (id == UpscalerAssetId::Dlss || id == UpscalerAssetId::DlssG) {
        st.system_ngx_present = HasSystemNgx();
        const auto file = root / info->local_filename;
        if (std::filesystem::is_regular_file(file, ec)) {
            st.assets_present = true;
            st.asset_bytes = std::filesystem::file_size(file, ec);
        } else if (std::filesystem::is_directory(root, ec)) {
            for (const auto& e : std::filesystem::directory_iterator(root, ec)) {
                if (!e.is_regular_file(ec)) continue;
                const std::string fn = e.path().filename().string();
#if defined(_WIN32)
                if ((id == UpscalerAssetId::Dlss && fn == "nvngx_dlss.dll") ||
                    (id == UpscalerAssetId::DlssG && fn == "nvngx_dlssg.dll")) {
                    st.assets_present = true;
                    st.asset_bytes = e.file_size(ec);
                }
#else
                if ((id == UpscalerAssetId::Dlss && fn.find("libnvidia-ngx-dlss.so") != std::string::npos) ||
                    (id == UpscalerAssetId::DlssG && fn.find("libnvidia-ngx-dlssg.so") != std::string::npos)) {
                    st.assets_present = true;
                    st.asset_bytes = e.file_size(ec);
                }
#endif
            }
        }
        st.ready = st.bridge_present && st.assets_present && st.system_ngx_present;
        if (!st.system_ngx_present) st.detail = "Missing libnvidia-ngx.so.1 driver";
        else if (!st.bridge_present) st.detail = "Bridge plugin missing in root";
        else if (!st.assets_present) st.detail = "Model library missing";
        else st.detail = "Ready";
        return st;
    }

    if (id == UpscalerAssetId::Fsr4) {
        const auto rcas = root / "rcas_412.spv";
        const auto init = root / "fsr4_model_412_i8_native_initializers.bin";
        st.assets_present = std::filesystem::is_regular_file(rcas, ec) &&
                            std::filesystem::is_regular_file(init, ec);
        st.asset_bytes = st.assets_present ? DirectoryBytes(root) : 0;
    } else if (id == UpscalerAssetId::XeSs) {
        const auto model = root / "xess-quality-1.xessvk";
        st.assets_present = std::filesystem::is_regular_file(model, ec);
        st.asset_bytes = st.assets_present ? std::filesystem::file_size(model, ec) : 0;
    } else if (id == UpscalerAssetId::XeFg) {
        const auto weights = root / "weights.bin";
        const auto out_spv = root / "output.spv";
        st.assets_present = std::filesystem::is_regular_file(weights, ec) &&
                            std::filesystem::is_regular_file(out_spv, ec);
        st.asset_bytes = st.assets_present ? DirectoryBytes(root) : 0;
    }
    st.ready = st.bridge_present && st.assets_present;
    if (!st.bridge_present) st.detail = "Bridge plugin missing in root";
    else if (!st.assets_present) st.detail = "Not downloaded yet";
    else st.detail = "Ready";
    return st;
}

bool DownloadAndExtractAsset(const std::filesystem::path& app_dir,
                             UpscalerAssetId id,
                             const ProgressFn& progress,
                             const LogFn& log,
                             const std::atomic<bool>* cancel_flag,
                             std::string* out_error) {
    const auto* info = FindUpscalerInfo(id);
    if (!info) {
        if (out_error) *out_error = "Unknown upscaler id";
        return false;
    }
    if (log) {
        log(std::string("Downloading ") + info->sdk_label + " from official vendor repository...");
    }
    if (progress) progress(0.0f, "Downloading...");

    std::vector<uint8_t> bytes;
    const bool dl_ok = DownloadToMemory(
        info->url, info->expected_size, bytes,
        [&](uint64_t done, uint64_t total) {
            if (progress && total > 0) {
                progress(0.75f * static_cast<float>(done) / static_cast<float>(total),
                         "Downloading " + std::to_string(done / (1024 * 1024)) + " / " +
                             std::to_string(total / (1024 * 1024)) + " MB");
            }
        },
        cancel_flag, out_error);
    if (!dl_ok) return false;

    if (progress) progress(0.80f, "Verifying & extracting...");
    if (log) log("Download complete (" + std::to_string(bytes.size()) + " bytes). Verifying & extracting...");
    const bool ok = ProcessBytes(app_dir, id, bytes, log, out_error);
    if (ok && progress) progress(1.0f, "Ready");
    return ok;
}

bool ExtractFromLocalFile(const std::filesystem::path& app_dir,
                          UpscalerAssetId id,
                          const std::filesystem::path& local_file,
                          const LogFn& log,
                          std::string* out_error) {
    if (log) log("Reading local file: " + local_file.string());
    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(local_file, bytes, out_error)) return false;
    return ProcessBytes(app_dir, id, bytes, log, out_error);
}

bool RemoveUpscalerAssets(const std::filesystem::path& app_dir,
                          UpscalerAssetId id,
                          std::string* out_error) {
    const auto* info = FindUpscalerInfo(id);
    if (!info) {
        if (out_error) *out_error = "Unknown upscaler id";
        return false;
    }
    std::error_code ec;
    const auto root = GetUpscalerAssetRoot(app_dir, id);
    if (id == UpscalerAssetId::Dlss || id == UpscalerAssetId::DlssG) {
        std::filesystem::remove(root / info->local_filename, ec);
        if (std::filesystem::is_directory(root, ec) && std::filesystem::is_empty(root, ec)) {
            std::filesystem::remove(root, ec);
        }
    } else {
        std::filesystem::remove_all(root, ec);
        const auto parent = root.parent_path();
        if (std::filesystem::is_directory(parent, ec) && std::filesystem::is_empty(parent, ec)) {
            std::filesystem::remove(parent, ec);
        }
    }
    if (ec) {
        if (out_error) *out_error = "Failed to remove assets: " + ec.message();
        return false;
    }
    return true;
}

} // namespace rc::fetch
