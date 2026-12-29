#include "launcher_process.h"
#include "../tools/rc_upscaler_fetch/rc_upscaler_fetch.h"
#include <iostream>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <cstdint>
#include <cstdio>
#include <cstring>

#if defined(_WIN32)
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0601
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <signal.h>
#include <fcntl.h>
#include <poll.h>
#include <errno.h>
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

static std::string DlssPresetToNum(const std::string& p) {
    if (p.size() == 1 && p[0] >= 'A' && p[0] <= 'M') {
        return std::to_string(1 + (p[0] - 'A'));
    }
    return "0";
}

std::map<std::string, std::string> ProcessManager::BuildEnvironment(
    const LauncherConfig& config, const std::filesystem::path& base_dir) {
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
    envs["RC_HDR"] = config.graphics.hdr ? "1" : "0";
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
    if (config.graphics.present_mode == "Fifo" || config.graphics.present_mode == "Immediate") {
        envs["RC_PRESENT_MODE"] = config.graphics.present_mode;
    } else {
        envs["RC_PRESENT_MODE"] = "Mailbox";
    }
    const std::filesystem::path root = base_dir.empty() ? std::filesystem::path(".") : base_dir;
    const std::string& up = config.graphics.upscaler;
    const std::string& fg = config.graphics.frame_gen;
    const int sharp_val = std::clamp(config.graphics.fsr3_sharpness, 0, 100);
    envs["RC_FSR3_SHARPNESS"] = std::to_string(sharp_val);

    if (up == "dlss" || up == "fsr4" || up == "xess") {
        rc::fetch::UpscalerAssetId sr_id = rc::fetch::UpscalerAssetId::Fsr4;
        if (up == "dlss") sr_id = rc::fetch::UpscalerAssetId::Dlss;
        else if (up == "xess") sr_id = rc::fetch::UpscalerAssetId::XeSs;

        const auto st = rc::fetch::InspectUpscalerStatus(root, sr_id);
        envs["RC_FSR3"] = "0";
        if (st.ready) {
            envs["RC_UPSCALER_PLUGIN"] = rc::fetch::GetBridgePluginPath(root, sr_id).string();
            const auto asset_root = rc::fetch::GetUpscalerAssetRoot(root, sr_id);
            if (up == "dlss") {
                envs["RC_DLSS_DIR"] = asset_root.string();
                envs["RC_DLSS_PRESET"] = DlssPresetToNum(config.graphics.dlss_preset);
                envs["RC_DLSS_RCAS"] = (sharp_val > 0) ? "1" : "0";
            } else if (up == "fsr4") {
                envs["RC_FSR4_DIR"] = asset_root.string();
                envs["RC_FSR4_VARIANT"] = config.graphics.fsr4_variant.empty() ? "auto" : config.graphics.fsr4_variant;
                envs["RC_FSR4_RCAS"] = "1";
            } else if (up == "xess") {
                envs["RC_XESS_DIR"] = asset_root.string();
            }
        }
    } else if (up == "fsr3" || config.graphics.fsr3) {
        envs["RC_FSR3"] = "1";
    } else {
        envs["RC_FSR3"] = "0";
    }

    if (up == "smaa") {
        envs["RC_SMAA"] = "1";
        envs["RC_SMAA_PRESET"] = config.graphics.smaa_preset.empty() ? "high" : config.graphics.smaa_preset;
    } else {
        envs["RC_SMAA"] = "0";
    }

    const bool has_sr = (up == "fsr3" || up == "fsr4" || up == "dlss" || up == "xess" || config.graphics.fsr3);
    if (!has_sr) {
        envs["RC_FSR3_FG"] = "0";
        envs["RC_FSR3_FG_OF_HALF"] = "0";
    } else if (fg == "xefg") {
        const auto fg_st = rc::fetch::InspectUpscalerStatus(root, rc::fetch::UpscalerAssetId::XeFg);
        if (fg_st.ready) {
            envs["RC_FSR3_FG"] = "1";
            envs["RC_FG_PLUGIN"] = rc::fetch::GetBridgePluginPath(root, rc::fetch::UpscalerAssetId::XeFg).string();
            envs["RC_XEFG_DIR"] = rc::fetch::GetUpscalerAssetRoot(root, rc::fetch::UpscalerAssetId::XeFg).string();
        } else {
            envs["RC_FSR3_FG"] = "0";
        }
    } else if (fg == "fsr3" || (fg == "off" && config.graphics.fsr3 && config.graphics.fsr3_fg)) {
        envs["RC_FSR3_FG"] = "1";
        envs["RC_FSR3_FG_OF_HALF"] = config.graphics.fsr3_fg_of_half ? "1" : "0";
    } else {
        envs["RC_FSR3_FG"] = "0";
        envs["RC_FSR3_FG_OF_HALF"] = "0";
    }
    envs["RC_VK_BACKEND"] = config.graphics.vk_backend ? "1" : "0";
    envs["RC_CP_ASYNC"] = config.graphics.cp_async ? "1" : "0";
    envs["RC_PRECOMPILE"] = config.graphics.precompile_shaders ? "1" : "0";
    envs["RC_ASYNC_SHADERS"] = config.graphics.async_shaders ? "1" : "0";
    envs["RC_PRECOMPILE_FORCE"] =
        (config.graphics.precompile_shaders && config.graphics.rebuild_shader_cache_once) ? "1" : "0";

    envs["RC_OCCLUDE_ALL"] = config.experimental.occlude_all ? "1" : "0";
    const std::string& rz_mode = config.experimental.red_zone_mode;
    envs["RC_RED_ZONE"] = (rz_mode == "legacy") ? "legacy" : (rz_mode == "frame" ? "frame" : "0");

    envs["RC_MOUSE_LOOK"] = config.controls.mouse_look ? "1" : "0";
    envs["RC_MOUSE_RAW"] = (config.controls.mouse_look && config.controls.mouse_raw) ? "1" : "0";

    std::ostringstream sens_ss;
    sens_ss << std::fixed << std::setprecision(2) << config.controls.mouse_sensitivity;
    envs["RC_MOUSE_SENSITIVITY"] = sens_ss.str();
    envs["RC_MOUSE_INVERT_Y"] = config.controls.mouse_invert_y ? "1" : "0";
    if (config.controls.button_glyphs == "xbox" || config.controls.button_glyphs == "kbm") {
        envs["RC_GLYPHS"] = config.controls.button_glyphs;
    }

    envs["RC_LANGUAGE"] = std::to_string(config.language);
    envs["RC_AUDIO_LANG"] = std::to_string(config.language);
    envs["RC_AUDIO_VOLUME"] = std::to_string(config.audio.volume);
    envs["RC_NO_TROPHY_POPUP"] = config.launcher.disable_trophy_popup ? "1" : "0";
    envs["RC_DMEM_MB"] = std::to_string(config.graphics.direct_memory_gb * 1024);

    return envs;
}

std::string ProcessManager::GenerateCommandLine(const LauncherConfig& config, bool is_windows,
                                              bool ignore_manual_override) {
    if (!ignore_manual_override && config.manual_override.enabled && !config.manual_override.custom_command.empty()) {
        return config.manual_override.custom_command;
    }

    std::vector<std::pair<std::string, std::string>> overrides;
    if (config.graphics.resolution_mode == "1440p_neo") {
        overrides.push_back({"RC_NEO_MODE", "1"});
    }
    if (config.graphics.fullscreen) {
        overrides.push_back({"RC_FULLSCREEN", "1"});
    }
    if (config.graphics.hdr) {
        overrides.push_back({"RC_HDR", "1"});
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
    if (config.graphics.present_mode == "Fifo" || config.graphics.present_mode == "Immediate") {
        overrides.push_back({"RC_PRESENT_MODE", config.graphics.present_mode});
    }
    const std::string ext = is_windows ? ".dll" : ".so";
    const std::string& up = config.graphics.upscaler;
    const std::string& fg = config.graphics.frame_gen;
    const int sharp = std::clamp(config.graphics.fsr3_sharpness, 0, 100);
    if (up == "dlss") {
        overrides.push_back({"RC_UPSCALER_PLUGIN", "librc_upscaler_dlss" + ext});
        overrides.push_back({"RC_DLSS_DIR", is_windows ? "upscalers\\dlss" : "upscalers/dlss"});
        overrides.push_back({"RC_DLSS_PRESET", DlssPresetToNum(config.graphics.dlss_preset)});
        overrides.push_back({"RC_DLSS_RCAS", (sharp > 0) ? "1" : "0"});
        if (sharp != 50) overrides.push_back({"RC_FSR3_SHARPNESS", std::to_string(sharp)});
    } else if (up == "fsr4") {
        overrides.push_back({"RC_UPSCALER_PLUGIN", "librc_upscaler_fsr4" + ext});
        overrides.push_back({"RC_FSR4_DIR", is_windows ? "upscalers\\fsr4\\fsr4_shaders" : "upscalers/fsr4/fsr4_shaders"});
        if (!config.graphics.fsr4_variant.empty() && config.graphics.fsr4_variant != "auto") {
            overrides.push_back({"RC_FSR4_VARIANT", config.graphics.fsr4_variant});
        }
        if (sharp != 50) overrides.push_back({"RC_FSR3_SHARPNESS", std::to_string(sharp)});
    } else if (up == "xess") {
        overrides.push_back({"RC_UPSCALER_PLUGIN", "librc_upscaler_xess" + ext});
        overrides.push_back({"RC_XESS_DIR", is_windows ? "upscalers\\xess" : "upscalers/xess"});
        if (sharp != 50) overrides.push_back({"RC_FSR3_SHARPNESS", std::to_string(sharp)});
    } else if (up == "fsr3" || config.graphics.fsr3) {
        overrides.push_back({"RC_FSR3", "1"});
        if (sharp != 50) overrides.push_back({"RC_FSR3_SHARPNESS", std::to_string(sharp)});
    }
    const bool has_sr = (up == "fsr3" || up == "fsr4" || up == "dlss" || up == "xess" || config.graphics.fsr3);
    if (up == "smaa") {
        overrides.push_back({"RC_SMAA", "1"});
        const std::string& sp = config.graphics.smaa_preset;
        if (!sp.empty() && sp != "high") {
            overrides.push_back({"RC_SMAA_PRESET", sp});
        }
    }
    if (has_sr && fg == "xefg") {
        overrides.push_back({"RC_FSR3_FG", "1"});
        overrides.push_back({"RC_FG_PLUGIN", "librc_upscaler_xefg" + ext});
        overrides.push_back({"RC_XEFG_DIR", is_windows ? "upscalers\\xefg\\xefg_models" : "upscalers/xefg/xefg_models"});
    } else if (has_sr && fg == "fsr3") {
        overrides.push_back({"RC_FSR3_FG", "1"});
        if (config.graphics.fsr3_fg_of_half) overrides.push_back({"RC_FSR3_FG_OF_HALF", "1"});
    }
    if (config.graphics.vk_backend) {
        overrides.push_back({"RC_VK_BACKEND", "1"});
    }
    if (config.graphics.cp_async) {
        overrides.push_back({"RC_CP_ASYNC", "1"});
    }
    if (!config.graphics.precompile_shaders) {
        overrides.push_back({"RC_PRECOMPILE", "0"});
    } else if (config.graphics.rebuild_shader_cache_once) {
        overrides.push_back({"RC_PRECOMPILE_FORCE", "1"});
    }
    if (!config.graphics.async_shaders) {
        overrides.push_back({"RC_ASYNC_SHADERS", "0"});
    }
    if (config.experimental.occlude_all) {
        overrides.push_back({"RC_OCCLUDE_ALL", "1"});
    }
    if (config.experimental.red_zone_mode == "frame" || config.experimental.red_zone_mode == "legacy") {
        overrides.push_back({"RC_RED_ZONE", config.experimental.red_zone_mode});
    }
    if (config.experimental.sync_readbacks) {
        overrides.push_back({"RC_READBACK_LINEAR_ASYNC", "0"});
    }
    if (!config.controls.mouse_look) {
        overrides.push_back({"RC_MOUSE_LOOK", "0"});
    } else if (config.controls.mouse_raw) {
        overrides.push_back({"RC_MOUSE_RAW", "1"});
    }
    if (config.controls.mouse_invert_y) {
        overrides.push_back({"RC_MOUSE_INVERT_Y", "1"});
    }
    if (config.controls.button_glyphs == "xbox" || config.controls.button_glyphs == "kbm") {
        overrides.push_back({"RC_GLYPHS", config.controls.button_glyphs});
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
    if (config.launcher.disable_trophy_popup) {
        overrides.push_back({"RC_NO_TROPHY_POPUP", "1"});
    }
    overrides.push_back({"RC_DMEM_MB", std::to_string(config.graphics.direct_memory_gb * 1024)});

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

bool ProcessManager::CheckProcessExitedLocked() {
#if defined(_WIN32)
    if (process_handle_ == nullptr) {
        return true;
    }
    if (WaitForSingleObject((HANDLE)process_handle_, 0) == WAIT_OBJECT_0) {
        DWORD code = 0;
        if (GetExitCodeProcess((HANDLE)process_handle_, &code)) {
            last_exit_code_.store(static_cast<int>(code));
        }
        return true;
    }
    return false;
#else
    if (child_pid_ <= 0) {
        return true;
    }
    int status = 0;
    pid_t res = waitpid(child_pid_, &status, WNOHANG);
    if (res == child_pid_) {
        if (WIFEXITED(status)) {
            last_exit_code_.store(WEXITSTATUS(status));
        } else if (WIFSIGNALED(status)) {
            last_exit_code_.store(128 + WTERMSIG(status));
        }
        child_pid_ = -1;
        return true;
    }
    if (res == -1 && errno == ECHILD) {
        child_pid_ = -1;
        return true;
    }
    return false;
#endif
}

void ProcessManager::CleanupHandlesLocked() {
    // Signal reader thread first and join before closing the read end of the pipe;
    // closing a handle/fd while ReadFile()/read() is active causes hangs and handle races.
    stop_reader_.store(true);
    if (reader_thread_.joinable()) {
        reader_thread_.join();
    }

#if defined(_WIN32)
    if (stdout_read_handle_ != nullptr) {
        CloseHandle((HANDLE)stdout_read_handle_);
        stdout_read_handle_ = nullptr;
    }
    if (process_handle_ != nullptr) {
        CloseHandle((HANDLE)process_handle_);
        process_handle_ = nullptr;
    }
    if (job_handle_ != nullptr) {
        CloseHandle((HANDLE)job_handle_);
        job_handle_ = nullptr;
    }
#else
    if (stdout_pipe_fd_ >= 0) {
        close(stdout_pipe_fd_);
        stdout_pipe_fd_ = -1;
    }
    child_pid_ = -1;
#endif
}

bool ProcessManager::IsRunning() {
    std::lock_guard<std::mutex> lock(proc_mutex_);
    if (!is_running_.load()) return false;

    if (CheckProcessExitedLocked()) {
        CleanupHandlesLocked();
        const int code = last_exit_code_.load();
        char hex_buf[32];
        std::snprintf(hex_buf, sizeof(hex_buf), "0x%08X", static_cast<uint32_t>(code));
        AppendLog("[Launcher] Process exited with code " + std::to_string(code) + " (" + hex_buf + ").");
        is_running_.store(false);
        return false;
    }
    return true;
}

void ProcessManager::Terminate() {
    bool was_running = false;
    {
        std::lock_guard<std::mutex> lock(proc_mutex_);
        was_running = is_running_.exchange(false);

#if defined(_WIN32)
        if (job_handle_ != nullptr) {
            TerminateJobObject((HANDLE)job_handle_, 1);
        }
        if (process_handle_ != nullptr) {
            TerminateProcess((HANDLE)process_handle_, 1);
            WaitForSingleObject((HANDLE)process_handle_, 3000);
        }
#else
        if (child_pid_ > 0) {
            kill(-child_pid_, SIGTERM);
            bool exited = false;
            for (int i = 0; i < 20; ++i) {
                int status = 0;
                pid_t res = waitpid(child_pid_, &status, WNOHANG);
                if (res == child_pid_ || (res == -1 && errno == ECHILD)) {
                    exited = true;
                    break;
                }
                usleep(10000);
            }
            // Kill the entire process group (including any sh -c / child processes) before final reap
            kill(-child_pid_, SIGKILL);
            if (!exited) {
                int status = 0;
                while (waitpid(child_pid_, &status, 0) < 0 && errno == EINTR) {}
            }
            child_pid_ = -1;
        }
#endif

        CleanupHandlesLocked();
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

static void FlushPipeBytes(
    const char* data,
    size_t len,
    std::string& current_line,
    std::vector<std::string>& batch)
{
    for (size_t i = 0; i < len; ++i) {
        if (data[i] == '\n' || data[i] == '\r') {
            if (!current_line.empty()) {
                batch.push_back(std::move(current_line));
                current_line.clear();
            }
        } else {
            current_line += data[i];
        }
    }
}

#if defined(_WIN32)
void ProcessManager::ReadPipeLoop(void* pipe_handle) {
    HANDLE read_h = (HANDLE)pipe_handle;
    char buffer[65536];
    std::string current_line;
    std::vector<std::string> batch;

    while (read_h != nullptr) {
        DWORD avail = 0;
        if (!PeekNamedPipe(read_h, NULL, 0, NULL, &avail, NULL)) {
            break; // Write end closed and pipe drained
        }
        if (avail == 0) {
            if (stop_reader_.load()) {
                break;
            }
            Sleep(15);
            continue;
        }

        DWORD to_read = avail < (sizeof(buffer) - 1) ? avail : static_cast<DWORD>(sizeof(buffer) - 1);
        DWORD bytes_read = 0;
        if (ReadFile(read_h, buffer, to_read, &bytes_read, NULL) && bytes_read > 0) {
            FlushPipeBytes(buffer, static_cast<size_t>(bytes_read), current_line, batch);
            if (!batch.empty()) {
                AppendLogs(batch);
                batch.clear();
            }
        } else {
            break;
        }
    }

    if (!current_line.empty()) {
        batch.push_back(std::move(current_line));
    }
    if (!batch.empty()) {
        AppendLogs(batch);
    }
}
#else
void ProcessManager::ReadPipeLoop(int fd) {
    char buffer[65536];
    std::string current_line;
    std::vector<std::string> batch;

    while (fd >= 0) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int pr = poll(&pfd, 1, 50);
        if (pr < 0) {
            if (errno == EINTR) {
                if (stop_reader_.load()) break;
                continue;
            }
            break;
        }
        if (pr == 0) {
            if (stop_reader_.load()) break;
            continue;
        }

        if (pfd.revents & POLLIN) {
            ssize_t bytes_read = read(fd, buffer, sizeof(buffer) - 1);
            if (bytes_read > 0) {
                FlushPipeBytes(buffer, static_cast<size_t>(bytes_read), current_line, batch);
                if (!batch.empty()) {
                    AppendLogs(batch);
                    batch.clear();
                }
                continue;
            }
            if (bytes_read < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                if (stop_reader_.load()) break;
                continue;
            }
            break; // EOF (0) or fatal error
        }

        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
            break;
        }
    }

    if (!current_line.empty()) {
        batch.push_back(std::move(current_line));
    }
    if (!batch.empty()) {
        AppendLogs(batch);
    }
}
#endif

bool ProcessManager::Launch(
    const LauncherConfig& config,
    const std::filesystem::path& base_dir,
    std::string* error_msg)
{
    std::lock_guard<std::mutex> lock(proc_mutex_);
    if (is_running_.load() && !CheckProcessExitedLocked()) {
        if (error_msg) *error_msg = "Process is already running.";
        return false;
    }
    CleanupHandlesLocked();
    is_running_.store(false);
    last_exit_code_.store(0);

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

    auto envs = BuildEnvironment(config, base_dir);
    envs["RC_CONFIG"] = ini_path.string();
    const bool use_custom_cmd = config.manual_override.enabled && !config.manual_override.custom_command.empty();

    static constexpr const char* kManagedEnvKeys[] = {
        "RC_READBACKS", "RC_READBACK_LINEAR", "RC_READBACK_LINEAR_ASYNC",
        "RC_NEO_MODE", "RC_FULLSCREEN", "RC_HDR", "RC_WINDOW_WIDTH", "RC_WINDOW_HEIGHT",
        "RC_INTERNAL_WIDTH", "RC_INTERNAL_HEIGHT", "RC_VBLANK_HZ", "RC_FPS_LIMIT",
        "RC_PRESENT_MODE", "RC_FSR3", "RC_FSR3_SHARPNESS", "RC_FSR3_FG", "RC_FSR3_FG_OF_HALF",
        "RC_SMAA", "RC_SMAA_PRESET",
        "RC_UPSCALER_PLUGIN", "RC_FG_PLUGIN",
        "RC_DLSS_DIR", "RC_DLSS_PRESET", "RC_DLSS_RCAS", "RC_DLSS_FG",
        "RC_FSR4_DIR", "RC_FSR4_VARIANT", "RC_FSR4_RCAS",
        "RC_XESS_DIR", "RC_XEFG_DIR", "RC_XEFG_HUDLESS",
        "RC_VK_BACKEND", "RC_CP_ASYNC",
        "RC_PRECOMPILE", "RC_ASYNC_SHADERS", "RC_PRECOMPILE_FORCE",
        "RC_OCCLUDE_ALL", "RC_RED_ZONE", "RC_MOUSE_LOOK", "RC_MOUSE_RAW", "RC_MOUSE_SENSITIVITY",
        "RC_MOUSE_INVERT_Y", "RC_GLYPHS", "RC_LANGUAGE", "RC_AUDIO_LANG", "RC_AUDIO_VOLUME",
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

    // Job object ensures Stop Game kills child processes too (e.g. cmd.exe /c custom commands)
    HANDLE h_job = CreateJobObjectA(NULL, NULL);
    if (h_job != NULL) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(h_job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli))) {
            CloseHandle(h_job);
            h_job = NULL;
        }
    }

    STARTUPINFOEXA siex;
    ZeroMemory(&siex, sizeof(siex));
    siex.StartupInfo.cb = sizeof(STARTUPINFOEXA);
    siex.StartupInfo.hStdOutput = h_write;
    siex.StartupInfo.hStdError = h_write;
    siex.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;

    // Must remain alive and pointer-aligned until DeleteProcThreadAttributeList() after CreateProcessA.
    HANDLE inherit_handles[1] = { h_write };
    std::vector<ULONG_PTR> attr_buf;
    bool has_attr_list = false;
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
    if (attr_size > 0) {
        attr_buf.resize((attr_size + sizeof(ULONG_PTR) - 1) / sizeof(ULONG_PTR));
        LPPROC_THREAD_ATTRIBUTE_LIST attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
        if (InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size)) {
            if (UpdateProcThreadAttribute(attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                          inherit_handles, sizeof(inherit_handles), NULL, NULL)) {
                siex.lpAttributeList = attr_list;
                has_attr_list = true;
            } else {
                DeleteProcThreadAttributeList(attr_list);
            }
        }
    }
    if (!has_attr_list) {
        siex.StartupInfo.cb = sizeof(STARTUPINFOA);
    }

    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));

    // Resolve binary path
    std::string bin_name = GetDefaultBinaryName(true);
    std::filesystem::path bin_path = base_dir / bin_name;
    if (!std::filesystem::exists(bin_path)) {
        bin_path = base_dir / "out" / "windows" / "bin" / bin_name;
    }

    std::string full_cmd;
    if (use_custom_cmd) {
        full_cmd = "cmd.exe /c " + config.manual_override.custom_command;
    } else {
        std::string game_arg = config.game_path;
        for (char& c : game_arg) if (c == '/') c = '\\';
        std::string patch_path = "patches";
        std::string patches_arg = config.graphics.use_binary_patches ? ("--patches " + patch_path) : "--no-patches";
        full_cmd = "\"" + bin_path.string() + "\" gamecore.so --app0 \"" + game_arg + "\" --content-profile content.bin " + patches_arg + " --user user --timeout 0";
    }

    // Match run.bat (NORMAL_PRIORITY_CLASS) so busy-wait guest/CP loops do not starve
    // DWM, GPU driver workers, audio threads, or the launcher pipe reader.
    // CREATE_NO_WINDOW prevents an extra console window and prevents AttachConsole from
    // detaching rcps4-probe.exe stdout/stderr away from the launcher pipe.
    DWORD creation_flags = CREATE_NO_WINDOW | CREATE_SUSPENDED;
    if (has_attr_list) {
        creation_flags |= EXTENDED_STARTUPINFO_PRESENT;
    }

    BOOL created = CreateProcessA(
        NULL,
        full_cmd.data(),
        NULL,
        NULL,
        TRUE,
        creation_flags,
        NULL,
        base_dir.string().c_str(),
        &siex.StartupInfo,
        &pi);

    if (has_attr_list) {
        DeleteProcThreadAttributeList(siex.lpAttributeList);
    }
    CloseHandle(h_write); // parent doesn't write

    if (!created) {
        DWORD err_code = GetLastError();
        CloseHandle(h_read);
        if (h_job != NULL) CloseHandle(h_job);
        if (error_msg) *error_msg = "CreateProcess failed (error " + std::to_string(err_code) + ")";
        return false;
    }

    if (h_job != NULL) {
        if (!AssignProcessToJobObject(h_job, pi.hProcess)) {
            CloseHandle(h_job);
            h_job = NULL;
        }
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    process_handle_ = (void*)pi.hProcess;
    job_handle_ = (void*)h_job;
    stdout_read_handle_ = (void*)h_read;
    stop_reader_.store(false);
    is_running_.store(true);
    reader_thread_ = std::thread(&ProcessManager::ReadPipeLoop, this, (void*)h_read);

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
    int fd_flags = fcntl(pipe_fds[0], F_GETFL, 0);
    if (fd_flags >= 0) {
        fcntl(pipe_fds[0], F_SETFL, fd_flags | O_NONBLOCK);
    }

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
        // Child: place into its own process group so Terminate() kills the full tree
        setpgid(0, 0);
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

        if (use_custom_cmd) {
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
    setpgid(pid, pid);
    close(pipe_fds[1]);
    child_pid_ = pid;
    stdout_pipe_fd_ = pipe_fds[0];
    stop_reader_.store(false);
    is_running_.store(true);
    reader_thread_ = std::thread(&ProcessManager::ReadPipeLoop, this, pipe_fds[0]);
#endif

    return true;
}

} // namespace rc
