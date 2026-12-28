// SPDX-License-Identifier: MIT
// Standalone CLI wrapper around rc_upscaler_fetch (for dev/testing; excluded from releases).
#include "rc_upscaler_fetch.h"
#include <iostream>
#include <string>

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cerr << "Usage:\n"
                  << "  " << argv[0] << " status <app-dir>\n"
                  << "  " << argv[0] << " fetch <app-dir> <dlss|dlssg|fsr4|xess|xefg>\n"
                  << "  " << argv[0] << " extract <app-dir> <dlss|dlssg|fsr4|xess|xefg> <local-dll>\n"
                  << "  " << argv[0] << " remove <app-dir> <dlss|dlssg|fsr4|xess|xefg>\n";
        return 1;
    }
    const std::string cmd = argv[1];
    const std::filesystem::path app_dir = (argc >= 3) ? argv[2] : ".";
    auto log = [](const std::string& line) { std::cout << line << std::endl; };

    if (cmd == "status") {
        for (const auto& info : rc::fetch::GetUpscalerCatalog()) {
            const auto st = rc::fetch::InspectUpscalerStatus(app_dir, info.id);
            std::cout << info.key << ": bridge=" << st.bridge_present
                      << " assets=" << st.assets_present
                      << " ready=" << st.ready
                      << " bytes=" << st.asset_bytes
                      << " (" << st.detail << ")\n";
        }
        return 0;
    }
    if (argc < 4) {
        std::cerr << "Missing upscaler key\n";
        return 1;
    }
    const auto* info = rc::fetch::FindUpscalerInfoByKey(argv[3]);
    if (!info) {
        std::cerr << "Unknown upscaler key: " << argv[3] << "\n";
        return 1;
    }
    std::string err;
    bool ok = false;
    if (cmd == "fetch") {
        ok = rc::fetch::DownloadAndExtractAsset(app_dir, info->id, nullptr, log, nullptr, &err);
    } else if (cmd == "extract" && argc >= 5) {
        ok = rc::fetch::ExtractFromLocalFile(app_dir, info->id, argv[4], log, &err);
    } else if (cmd == "remove") {
        ok = rc::fetch::RemoveUpscalerAssets(app_dir, info->id, &err);
    } else {
        std::cerr << "Invalid command or missing argument\n";
        return 1;
    }
    if (!ok) {
        std::cerr << "[ERROR] " << err << "\n";
        return 1;
    }
    return 0;
}
