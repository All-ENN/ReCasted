#pragma once

#include <string>
#include <vector>
#include <filesystem>
#include <memory>
#include <mutex>
#include "config.h"
#include "launcher_process.h"
#include "file_patcher.h"

struct SDL_Window;

namespace rc {

enum class LauncherTab {
    Play,
    Settings,
    Controls,
    ManualEdit,
    GameSetup
};

struct GameIntegrityInfo {
    std::filesystem::path resolved_path;
    bool folder_exists{false};
    bool has_eboot{false};
    uintmax_t eboot_size{0};
    bool has_core{false};
    uintmax_t core_size{0};
    bool has_content{false};
    uintmax_t content_size{0};
    bool has_asset_archive{false};
    bool has_pkg_settings{false};
    bool has_commandline{false};
};

class LauncherUI {
public:
    LauncherUI(const std::filesystem::path& app_dir);
    ~LauncherUI();

    void SetWindow(SDL_Window* window) { window_ = window; }
    void Render();
    void SaveConfig();
    void SetTab(LauncherTab tab) { current_tab_ = tab; }

    void HandleFileDrop(const char* dropped_path);
    void QueueNewGamePath(const std::string& path);
    void SetGamePath(const std::string& path);
    void SetAutoLaunch(bool val) { auto_launch_pending_ = val; }
    bool LaunchGame();
    bool IsProcessRunning() { return process_manager_.IsRunning(); }

    std::vector<std::string> DetectGameInstallations();
    GameIntegrityInfo CheckGameIntegrity(const std::filesystem::path& path);

private:
    std::filesystem::path app_dir_;
    std::filesystem::path config_path_;
    LauncherConfig config_;
    ProcessManager process_manager_;
    LauncherTab current_tab_{LauncherTab::Play};
    SDL_Window* window_{nullptr};

    // UI state
    char manual_command_buf_[4096]{0};
    char game_path_buf_[1024]{0};
    std::string status_message_;
    bool auto_scroll_log_{true};
    std::string flat_log_text_;
    size_t last_log_count_{0};
    bool should_scroll_bottom_{true};
    bool is_preparing_{false};
    bool auto_launch_pending_{false};
    std::string prep_log_;
    float copy_feedback_timer_{0.0f};

    // Thread-safe path update queue from async dialogs / worker threads
    std::mutex pending_mutex_;
    std::string pending_game_path_;
    bool has_pending_game_path_{false};

    void ProcessPendingUpdates();

    // Layout Sections
    void RenderHeader(float width, float height);
    void RenderFooter(float width, float height);
    void RenderSidebar(float width, float height);
    void RenderContentArea(float width, float height);

    // Tab Renderers
    void RenderPlayTab();
    void RenderSettingsTab();
    void RenderControlsTab();
    void RenderManualEditTab();
    void RenderGameSetupTab();

    // Helper utilities
    void UpdateManualCommandFromConfig();
    bool ValidateGameDirectory(const std::filesystem::path& dir, bool& has_eboot, bool& has_core, bool& has_content);
};

} // namespace rc
