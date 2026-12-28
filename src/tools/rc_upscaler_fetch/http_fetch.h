// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace rc::fetch {

// Progress callback receives (downloaded_bytes, total_bytes).
using DownloadProgressFn = std::function<void(uint64_t done, uint64_t total)>;

// Downloads an HTTPS URL into memory, enforcing max_bytes and cancellation.
bool DownloadToMemory(const std::string& url, uint64_t expected_size,
                      std::vector<uint8_t>& out_data,
                      const DownloadProgressFn& progress,
                      const std::atomic<bool>* cancel_flag,
                      std::string* out_error);

} // namespace rc::fetch
