#pragma once
#include <string>
#include <filesystem>
#include <functional>

namespace rc {

struct PrepareProgress {
    std::string stage;
    float progress;
};

bool PrepareGame(const std::filesystem::path& game_dir,
                 const std::filesystem::path& out_dir,
                 std::string* error_msg = nullptr,
                 std::function<void(const std::string&)> log_cb = nullptr);

} // namespace rc
