// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace rc::fetch {

// Extracts all 4 FSR 4.1.2 model variants + rcas/spd shaders from official
// FidelityFX-SDK v2.4.0 amd_fidelityfx_upscaler_vk.dll into out_dir.
bool ExtractFsr4FromSdkBytes(const std::vector<uint8_t>& dll_bytes,
                             const std::filesystem::path& out_dir,
                             const std::function<void(const std::string&)>& log,
                             std::string* out_error);

} // namespace rc::fetch
