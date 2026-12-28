// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace rc::fetch {

// Extracts XeSS 2.0.2 SR model (xess-quality-1.xessvk) from Intel XeSS SDK 3.0.2 libxess.dll.
bool ExtractXessSrFromSdkBytes(const std::vector<uint8_t>& dll_bytes,
                               const std::filesystem::path& out_dir,
                               const std::function<void(const std::string&)>& log,
                               std::string* out_error);

// Extracts XeFG 1.3 shaders + weights.bin from Intel XeSS SDK 3.0.2 libxess_fg.dll.
bool ExtractXefgFromSdkBytes(const std::vector<uint8_t>& dll_bytes,
                             const std::filesystem::path& out_dir,
                             const std::function<void(const std::string&)>& log,
                             std::string* out_error);

} // namespace rc::fetch
