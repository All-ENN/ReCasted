#include "launcher_process.h"
#include <iostream>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <cstring>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <signal.h>
#include <fcntl.h>
#endif

namespace rc {

ProcessManager::ProcessManager() = default;

ProcessManager::~ProcessManager() {
    Terminate();
    if (reader_thread_.joinable()) {
        reader_thread_.join();
    }
}

std::string ProcessManager::GetDefaultBinaryName(bool is_windows) {
    return is_windows ? "rcps4-probe.exe" : "rcps4-gpu";
}

static bool WriteRecastedIni(const LauncherConfig& config, const std::filesystem::path& ini_path) {
    std::ofstream out(ini_path);
    if (!out.is_open()) return false;

    out << "# ReCasted Control & Mouse Settings\n";
    out << "mouse_look=" << (config.controls.mouse_look ? "1" : "0") << "\n";
    out << "mouse_invert_y=" << (config.controls.mouse_invert_y ? "1" : "0") << "\n";
    out << "mouse_sensitivity=" << std::fixed << std::setprecision(2) << config.controls.mouse_sensitivity << "\n\n";

    out << "# Key & Mouse Bindings\n";
    for (const auto& [action, keys] : config.controls.key_bindings) {
        std::string line;
        if (!keys.first.empty()) {
            line += keys.first;
        }
        if (!keys.second.empty()) {
            if (!line.empty()) line += ",";
            line += keys.second;
        }
        out << "key." << action << "=" << line << "\n";
    }
    return true;
}

std::map<std::string, std::string> ProcessManager::BuildEnvironment(const LauncherConfig& config) {
    std::map<std::string, std::string> envs;
    // Hard rules: keep readbacks enabled; async linear readbacks are default and can be disabled per user choice
    envs["RC_READBACKS"] = "1";
    envs["RC_READBACK_LINEAR"] = "1";
    envs["RC_READBACK_LINEAR_ASYNC"] = config.experimental.sync_readbacks ? "0" : "1";

    // Neo mode (PS4 Pro / 1440p -> 4K reconstruction)
    if (config.graphics.resolution_mode == "1440p_neo") {
        envs["RC_NEO_MODE"] = "1";
    } else {
        envs["RC_NEO_MODE"] = "0";
    }

    // User settings
    envs["RC_FULLSCREEN"] = config.graphics.fullscreen ? "1" : "0";
    if (config.graphics.window_width > 0) {
        envs["RC_WINDOW_WIDTH"] = std::to_string(config.graphics.window_width);
    }
    if (config.graphics.window_height > 0) {
        envs["RC_WINDOW_HEIGHT"] = std::to_string(config.graphics.window_height);
    }
    if (config.graphics.internal_width > 0) {
        envs["RC_INTERNAL_WIDTH"] = std::to_string(config.graphics.internal_width);
    }
    if (config.graphics.internal_height > 0) {
        envs["RC_INTERNAL_HEIGHT"] = std::to_string(config.graphics.internal_height);
    }

    if (config.graphics.disable_vblank) {
        envs["RC_VBLANK_HZ"] = "0";
    }
    // Always pass RC_FPS_LIMIT ("0" when uncapped) so disabling the limiter overrides any
    // previous value inherited across launches or from the host shell.
    envs["RC_FPS_LIMIT"] = std::to_string(config.graphics.fps_limit > 0 ? config.graphics.fps_limit : 0);

    envs["RC_OCCLUDE_ALL"] = config.experimental.occlude_all ? "1" : "0";
    envs["RC_RED_ZONE"] = config.experimental.red_zone ? "1" : "0";

    envs["RC_MOUSE_LOOK"] = config.controls.mouse_look ? "1" : "0";

    std::ostringstream sens_ss;
    sens_ss << std::fixed << std::setprecision(2) << config.controls.mouse_sensitivity;
    envs["RC_MOUSE_SENSITIVITY"] = sens_ss.str();
    envs["RC_MOUSE_INVERT_Y"] = config.controls.mouse_invert_y ? "1" : "0";

    envs["RC_LANGUAGE"] = std::to_string(config.language);
    envs["RC_AUDIO_LANG"] = std::to_string(config.language);
    envs["RC_AUDIO_VOLUME"] = std::to_string(config.audio.volume);
    envs["RC_DMEM_MB"] = std::to_string(config.graphics.direct_memory_gb * 1024);

    return envs;
}

std::string ProcessManager::GenerateCommandLine(const LauncherConfig& config, bool is_windows) {
    if (config.manual_override.enabled && !config.manual_override.custom_command.empty()) {
        return config.manual_override.custom_command;
    }

    std::vector<std::pair<std::string, std::string>> overrides;
    if (config.graphics.resolution_mode == "1440p_neo") {
        overrides.push_back({"RC_NEO_MODE", "1"});
    }
    if (config.graphics.fullscreen) {
        overrides.push_back({"RC_FULLSCREEN", "1"});
    }
    if (config.graphics.window_width > 0 && config.graphics.window_height > 0 &&
        (config.graphics.window_width != 1280 || config.graphics.window_height != 720)) {
        overrides.push_back({"RC_WINDOW_WIDTH", std::to_string(config.graphics.window_width)});
        overrides.push_back({"RC_WINDOW_HEIGHT", std::to_string(config.graphics.window_height)});
    }
    if (config.graphics.internal_width > 0 && config.graphics.internal_height > 0 &&
        (config.graphics.internal_width != 1920 || config.graphics.internal_height != 1080)) {
        overrides.push_back({"RC_INTERNAL_WIDTH", std::to_string(config.graphics.internal_width)});
        overrides.push_back({"RC_INTERNAL_HEIGHT", std::to_string(config.graphics.internal_height)});
    }
    if (config.graphics.disable_vblank) {
        overrides.push_back({"RC_VBLANK_HZ", "0"});
    }
    if (config.graphics.fps_limit > 0) {
        overrides.push_back({"RC_FPS_LIMIT", std::to_string(config.graphics.fps_limit)});
    }
    if (config.experimental.occlude_all) {
        overrides.push_back({"RC_OCCLUDE_ALL", "1"});
    }
    if (config.experimental.red_zone) {
        overrides.push_back({"RC_RED_ZONE", "1"});
    }
    if (config.experimental.sync_readbacks) {
        overrides.push_back({"RC_READBACK_LINEAR_ASYNC", "0"});
    }
    if (!config.controls.mouse_look) {
        overrides.push_back({"RC_MOUSE_LOOK", "0"});
    }
    if (config.controls.mouse_invert_y) {
        overrides.push_back({"RC_MOUSE_INVERT_Y", "1"});
    }
    if (std::abs(config.controls.mouse_sensitivity - 1.0f) > 0.05f) {
        std::ostringstream sens_ss;
        sens_ss << std::fixed << std::setprecision(2) << config.controls.mouse_sensitivity;
        overrides.push_back({"RC_MOUSE_SENSITIVITY", sens_ss.str()});
    }
    if (config.language != 1) {
        overrides.push_back({"RC_LANGUAGE", std::to_string(config.language)});
    }
    if (config.audio.volume != 100) {
        overrides.push_back({"RC_AUDIO_VOLUME", std::to_string(config.audio.volume)});
    }
    int default_mem = (config.graphics.resolution_mode == "1440p_neo") ? 6 : 5;
    if (config.graphics.direct_memory_gb != default_mem) {
        overrides.push_back({"RC_DMEM_MB", std::to_string(config.graphics.direct_memory_gb * 1024)});
    }

    std::ostringstream ss;
    std::string bin_name = GetDefaultBinaryName(is_windows);

    std::string game_arg = config.game_path;
    if (is_windows) {
        for (char& c : game_arg) if (c == '/') c = '\\';
    }

    std::string patch_path = "patches";
    std::string patches_arg = config.graphics.use_binary_patches ? ("--patches " + patch_path) : "--no-patches";

    if (is_windows) {
        for (const auto& [k, v] : overrides) {
            ss << "set " << k << "=" << v << " && ";
        }
        ss << bin_name << " gamecore.so --app0 \"" << game_arg << "\" --content-profile content.bin " << patches_arg << " --user user --timeout 0";
    } else {
        for (const auto& [k, v] : overrides) {
            ss << k << "=" << v << " ";
        }
        ss << "./" << bin_name << " gamecore.so --app0 \"" << game_arg << "\" --content-profile content.bin " << patches_arg << " --user user --timeout 0";
    }

    return ss.str();
}

bool ProcessManager::IsRunning() {
    if (!is_running_.load()) return false;

#if defined(_WIN32)
    if (process_handle_ != nullptr) {
        DWORD exit_code = 0;
        if (GetExitCodeProcess((HANDLE)process_handle_, &exit_code)) {
            if (exit_code != STILL_ACTIVE) {
                is_running_.store(false);
                return false;
            }
            return true;
        }
    }
#else
    if (child_pid_ > 0) {
        int status = 0;
        pid_t res = waitpid(child_pid_, &status, WNOHANG);
        if (res == child_pid_ || res == -1) {
            is_running_.store(false);
            child_pid_ = -1;
            return false;
        }
        return true;
    }
#endif

    return is_running_.load();
}

void ProcessManager::Terminate() {
    bool was_running = is_running_.exchange(false);

#if defined(_WIN32)
    if (process_handle_ != nullptr) {
        TerminateProcess((HANDLE)process_handle_, 1);
        CloseHandle((HANDLE)process_handle_);
        process_handle_ = nullptr;
    }
    if (stdout_read_handle_ != nullptr) {
        CloseHandle((HANDLE)stdout_read_handle_);
        stdout_read_handle_ = nullptr;
    }
#else
    if (child_pid_ > 0) {
        kill(child_pid_, SIGTERM);
        usleep(50000);
        kill(child_pid_, SIGKILL);
        int status = 0;
        waitpid(child_pid_, &status, WNOHANG);
        child_pid_ = -1;
    }
    if (stdout_pipe_fd_ >= 0) {
        close(stdout_pipe_fd_);
        stdout_pipe_fd_ = -1;
    }
#endif

    if (reader_thread_.joinable()) {
        reader_thread_.join();
    }
    if (was_running) {
        AppendLog("[Launcher] Process terminated.");
    }
}

std::vector<std::string> ProcessManager::GetLogs() {
    std::lock_guard<std::mutex> lock(log_mutex_);
    return logs_;
}

void ProcessManager::ClearLogs() {
    std::lock_guard<std::mutex> lock(log_mutex_);
    logs_.clear();
}

void ProcessManager::AppendLog(const std::string& line) {
    std::lock_guard<std::mutex> lock(log_mutex_);
    logs_.push_back(line);
    // Keep reasonable ring buffer size
    if (logs_.size() > 2500) {
        logs_.erase(logs_.begin(), logs_.begin() + (logs_.size() - 2000));
    }
}

void ProcessManager::AppendLogs(const std::vector<std::string>& lines) {
    if (lines.empty()) return;
    std::lock_guard<std::mutex> lock(log_mutex_);
    logs_.insert(logs_.end(), lines.begin(), lines.end());
    if (logs_.size() > 2500) {
        logs_.erase(logs_.begin(), logs_.begin() + (logs_.size() - 2000));
    }
}

void ProcessManager::ReadPipeLoop() {
    char buffer[65536];
    std::string current_line;
    std::vector<std::string> batch;

#if defined(_WIN32)
    HANDLE read_h = (HANDLE)stdout_read_handle_;
    DWORD bytes_read = 0;
    while (is_running_.load() && read_h != nullptr) {
        if (ReadFile(read_h, buffer, sizeof(buffer) - 1, &bytes_read, NULL) && bytes_read > 0) {
            buffer[bytes_read] = '\0';
            for (DWORD i = 0; i < bytes_read; ++i) {
                if (buffer[i] == '\n' || buffer[i] == '\r') {
                    if (!current_line.empty()) {
                        batch.push_back(std::move(current_line));
                        current_line.clear();
                    }
                } else {
                    current_line += buffer[i];
                }
            }
            if (!batch.empty()) {
                AppendLogs(batch);
                batch.clear();
            }
        } else {
            break;
        }
    }
#else
    int fd = stdout_pipe_fd_;
    while (is_running_.load() && fd >= 0) {
        ssize_t bytes_read = read(fd, buffer, sizeof(buffer) - 1);
        if (bytes_read > 0) {
            buffer[bytes_read] = '\0';
            for (ssize_t i = 0; i < bytes_read; ++i) {
                if (buffer[i] == '\n' || buffer[i] == '\r') {
                    if (!current_line.empty()) {
                        batch.push_back(std::move(current_line));
                        current_line.clear();
                    }
                } else {
                    current_line += buffer[i];
                }
            }
            if (!batch.empty()) {
                AppendLogs(batch);
                batch.clear();
            }
        } else {
            break;
        }
    }
#endif

    if (!current_line.empty()) {
        batch.push_back(std::move(current_line));
    }
    if (!batch.empty()) {
        AppendLogs(batch);
    }
    is_running_.store(false);
}

bool ProcessManager::Launch(
    const LauncherConfig& config,
    const std::filesystem::path& base_dir,
    std::string* error_msg)
{
    if (IsRunning()) {
        if (error_msg) *error_msg = "Process is already running.";
        return false;
    }

    if (reader_thread_.joinable()) {
        reader_thread_.join();
    }

    // Ensure portable 'user' directory exists to prevent shadPS4 fallback to %APPDATA%
    // which can fail on systems with non-ASCII / localized username paths.
    std::error_code ec;
    std::filesystem::create_directories(base_dir / "user", ec);

#if defined(_WIN32)
    bool is_win = true;
#else
    bool is_win = false;
#endif

    std::string cmd = GenerateCommandLine(config, is_win);
    AppendLog("[Launcher] Executing: " + cmd);

    std::filesystem::path ini_path = base_dir / "recasted.ini";
    if (WriteRecastedIni(config, ini_path)) {
        AppendLog("[Launcher] Generated control bindings: " + ini_path.string());
    }

    auto envs = BuildEnvironment(config);
    envs["RC_CONFIG"] = ini_path.string();
    const bool use_custom_cmd = config.manual_override.enabled && !config.manual_override.custom_command.empty();

    static constexpr const char* kManagedEnvKeys[] = {
        "RC_READBACKS", "RC_READBACK_LINEAR", "RC_READBACK_LINEAR_ASYNC",
        "RC_NEO_MODE", "RC_FULLSCREEN", "RC_WINDOW_WIDTH", "RC_WINDOW_HEIGHT",
        "RC_INTERNAL_WIDTH", "RC_INTERNAL_HEIGHT", "RC_VBLANK_HZ", "RC_FPS_LIMIT",
        "RC_OCCLUDE_ALL", "RC_RED_ZONE", "RC_MOUSE_LOOK", "RC_MOUSE_SENSITIVITY",
        "RC_MOUSE_INVERT_Y", "RC_LANGUAGE", "RC_AUDIO_LANG", "RC_AUDIO_VOLUME",
        "RC_DMEM_MB", "RC_CONFIG",
    };

#if defined(_WIN32)
    // Clear all launcher-managed env keys first so toggled-off options (RC_FPS_LIMIT,
    // RC_VBLANK_HZ, etc.) do not stay stuck in recasted-launcher's own environment block.
    for (const char* k : kManagedEnvKeys) {
        SetEnvironmentVariableA(k, NULL);
    }
    if (!use_custom_cmd) {
        for (const auto& [k, v] : envs) {
            SetEnvironmentVariableA(k.c_str(), v.c_str());
        }
    }

    HANDLE h_read = NULL, h_write = NULL;
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(SECURITY_ATTRIBUTES);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = NULL;

    if (!CreatePipe(&h_read, &h_write, &sa, 1048576)) {
        if (error_msg) *error_msg = "Failed to create stdout pipe.";
        return false;
    }
    SetHandleInformation(h_read, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.hStdOutput = h_write;
    si.hStdError = h_write;
    si.dwFlags |= STARTF_USESTDHANDLES;
    ZeroMemory(&pi, sizeof(pi));

    // Resolve binary path
    std::string bin_name = GetDefaultBinaryName(true);
    std::filesystem::path bin_path = base_dir / bin_name;
    if (!std::filesystem::exists(bin_path)) {
        bin_path = base_dir / "out" / "windows" / "bin" / bin_name;
    }

    std::string full_cmd;
    if (config.manual_override.enabled && !config.manual_override.custom_command.empty()) {
        full_cmd = "cmd.exe /c " + config.manual_override.custom_command;
    } else {
        std::string game_arg = config.game_path;
        for (char& c : game_arg) if (c == '/') c = '\\';
        std::string patch_path = "patches";
    std::string patches_arg = config.graphics.use_binary_patches ? ("--patches " + patch_path) : "--no-patches";
        full_cmd = bin_path.string() + " gamecore.so --app0 \"" + game_arg + "\" --content-profile content.bin " + patches_arg + " --user user --timeout 0";
    }

    char cmd_buf[4096];
    strncpy(cmd_buf, full_cmd.c_str(), sizeof(cmd_buf) - 1);
    cmd_buf[sizeof(cmd_buf) - 1] = '\0';

    // Match run.bat (NORMAL_PRIORITY_CLASS) so busy-wait guest/CP loops do not starve
    // DWM, GPU driver workers, audio threads, or the launcher pipe reader.
    DWORD creation_flags = 0;
    if (!CreateProcessA(NULL, cmd_buf, NULL, NULL, TRUE, creation_flags, NULL, base_dir.string().c_str(), &si, &pi)) {
        CloseHandle(h_read);
        CloseHandle(h_write);
        if (error_msg) *error_msg = "CreateProcess failed (error " + std::to_string(GetLastError()) + ")";
        return false;
    }

    CloseHandle(h_write); // parent doesn't write
    process_handle_ = (void*)pi.hProcess;
    stdout_read_handle_ = (void*)h_read;
    CloseHandle(pi.hThread);
    is_running_.store(true);

#else
    // Linux implementation
    int pipe_fds[2];
    if (pipe(pipe_fds) < 0) {
        if (error_msg) *error_msg = "Failed to create pipe.";
        return false;
    }
#if defined(F_SETPIPE_SZ)
    fcntl(pipe_fds[0], F_SETPIPE_SZ, 1048576);
#endif

    // Resolve binary path
    std::string bin_name = GetDefaultBinaryName(false);
    std::filesystem::path bin_path = base_dir / bin_name;
    if (!std::filesystem::exists(bin_path)) {
        bin_path = base_dir / "out" / "rcps4-build" / bin_name;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        if (error_msg) *error_msg = "fork() failed.";
        return false;
    }

    if (pid == 0) {
        // Child
        close(pipe_fds[0]);
        dup2(pipe_fds[1], STDOUT_FILENO);
        dup2(pipe_fds[1], STDERR_FILENO);
        close(pipe_fds[1]);

        // Reset launcher-managed keys and apply current config (unless manual override runs)
        for (const char* k : kManagedEnvKeys) {
            unsetenv(k);
        }
        if (!use_custom_cmd) {
            for (const auto& [k, v] : envs) {
                setenv(k.c_str(), v.c_str(), 1);
            }
        }

        // Prepend bundled library directories so portable Linux releases find lib/ dependencies
        const std::string lib_prefix = (base_dir / "lib").string() + ":" + base_dir.string();
        const char* cur_ld = getenv("LD_LIBRARY_PATH");
        const std::string new_ld = (cur_ld && cur_ld[0] != '\0')
                                       ? (lib_prefix + ":" + std::string(cur_ld))
                                       : lib_prefix;
        setenv("LD_LIBRARY_PATH", new_ld.c_str(), 1);

        // Change directory
        if (chdir(base_dir.string().c_str()) != 0) {
            std::cerr << "Failed to chdir\n";
        }

        if (config.manual_override.enabled && !config.manual_override.custom_command.empty()) {
            execl("/bin/sh", "sh", "-c", config.manual_override.custom_command.c_str(), NULL);
            std::cerr << "Failed to exec custom command via /bin/sh: " << config.manual_override.custom_command << "\n";
            _exit(127);
        } else {
            std::vector<std::string> args_vec;
            args_vec.push_back(bin_path.string());
            args_vec.push_back("gamecore.so");
            args_vec.push_back("--app0");
            args_vec.push_back(config.game_path);
            args_vec.push_back("--content-profile");
            args_vec.push_back("content.bin");
            if (config.graphics.use_binary_patches) {
                args_vec.push_back("--patches");
                args_vec.push_back("patches");
            } else {
                args_vec.push_back("--no-patches");
            }
            args_vec.push_back("--user");
            args_vec.push_back("user");
            args_vec.push_back("--timeout");
            args_vec.push_back("0");

            std::vector<char*> c_args;
            for (auto& s : args_vec) c_args.push_back(s.data());
            c_args.push_back(nullptr);

            execvp(c_args[0], c_args.data());
            std::cerr << "Failed to execvp " << bin_path << "\n";
            _exit(127);
        }
    }

    // Parent
    close(pipe_fds[1]);
    child_pid_ = pid;
    stdout_pipe_fd_ = pipe_fds[0];
    is_running_.store(true);
#endif

    reader_thread_ = std::thread(&ProcessManager::ReadPipeLoop, this);
    return true;
}

} // namespace rc
