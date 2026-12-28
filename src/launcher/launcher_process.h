#pragma once

#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <thread>
#include <atomic>
#include <filesystem>
#include "config.h"

namespace rc {

class ProcessManager {
public:
    ProcessManager();
    ~ProcessManager();

    // Generate formatted command string for preview / execution
    static std::string GenerateCommandLine(const LauncherConfig& config, bool is_windows,
                                           bool ignore_manual_override = false);
    static std::map<std::string, std::string> BuildEnvironment(
        const LauncherConfig& config, const std::filesystem::path& base_dir = {});
    static std::string GetDefaultBinaryName(bool is_windows);

    // Launch game with current config
    bool Launch(const LauncherConfig& config, const std::filesystem::path& base_dir, std::string* error_msg = nullptr);
    bool IsRunning();
    int GetLastExitCode() const { return last_exit_code_.load(); }
    void Terminate();

    // Thread-safe log retrieval
    std::vector<std::string> GetLogs();
    void ClearLogs();
    void AppendLog(const std::string& line);
    void AppendLogs(const std::vector<std::string>& lines);

    template <typename F>
    void LockLogs(F&& func) {
        std::lock_guard<std::mutex> lock(log_mutex_);
        func(logs_);
    }

private:
    std::atomic<bool> is_running_{false};
    std::atomic<bool> stop_reader_{false};
    std::atomic<int> last_exit_code_{0};
    std::mutex proc_mutex_;
    std::mutex log_mutex_;
    std::vector<std::string> logs_;
    std::thread reader_thread_;

#if defined(_WIN32)
    void* process_handle_{nullptr};
    void* job_handle_{nullptr};
    void* stdout_read_handle_{nullptr};
    void ReadPipeLoop(void* pipe_handle);
#else
    pid_t child_pid_{-1};
    int stdout_pipe_fd_{-1};
    void ReadPipeLoop(int fd);
#endif

    bool CheckProcessExitedLocked();
    void CleanupHandlesLocked();
};

} // namespace rc
