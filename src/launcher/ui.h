#pragma once

#include <string>
#include <string_view>
#include <vector>
#include <array>
#include <set>
#include <map>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <atomic>
#include <thread>
#include "config.h"
#include "launcher_process.h"
#include "file_patcher.h"
#include "common/trophy_db.h"
#include "../tools/rc_upscaler_fetch/rc_upscaler_fetch.h"

struct SDL_Window;

namespace rc {

enum class LauncherTab {
    Play,
    Settings,
    Patches,
    Controls,
    Trophies,
    ManualEdit,
    GameSetup
};

enum class AspectMode {
    Aspect16_9,
    Aspect16_10,
    Ultrawide
};

struct ActiveResolutionInfo {
    AspectMode aspect{AspectMode::Aspect16_9};
    int output_w{1920};
    int output_h{1080};
    int render_w{1920};
    int render_h{1080};
    int effective_output_w{1920};
    int effective_output_h{1080};
    int effective_render_w{1920};
    int effective_render_h{1080};
    bool is_neo{false};
    bool uses_patch{false};
    bool patch_fallback{false};
    std::string fallback_reason;
    std::string upscale_tier{"native"};
};

enum class ManagedPatchState {
    Ready,
    Missing,
    Outdated
};

struct ManagedPatchDiagnostic {
    std::string filename;
    std::string feature_label;
    ManagedPatchState state{ManagedPatchState::Ready};
    std::string detail;
};

struct PatchParamOption {
    std::string label;
    std::map<std::string, std::string> constants;
};

struct PatchParam {
    std::string name;
    std::string label;
    std::string type; // "int", "float", "preset"
    int int_min = 0, int_max = 240, int_step = 1;
    float float_min = 0.0f, float_max = 10.0f, float_step = 0.1f;
    std::string current_value;
    std::vector<std::string> option_keys;
    std::map<std::string, PatchParamOption> options;
};

struct PatchCardInfo {
    std::filesystem::path file_path;
    std::string filename;
    std::string title;
    std::string author;
    std::string version;
    std::string description;
    std::vector<std::string> requires_settings;
    std::vector<std::string> incompatible_settings;
    bool is_active = false;
    bool is_locked = false;
    std::string lock_reason;
    std::vector<PatchParam> params;
};

struct GameIntegrityInfo {
    std::filesystem::path resolved_path;
    bool path_configured{false};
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
    bool has_trophies{false};
    int trophy_icons_count{0};

    bool is_ready() const {
        return path_configured && folder_exists && has_eboot && has_asset_archive && has_core;
    }
};

class LauncherUI {
public:
    LauncherUI(const std::filesystem::path& app_dir);
    ~LauncherUI();

    void SetWindow(SDL_Window* window) { window_ = window; }
    void SetScale(float scale) { scale_ = scale > 0.0f ? scale : 1.0f; }
    float GetScale() const { return scale_; }
    void SetInitialScroll(float y) { initial_scroll_y_ = y; }
    void Render();
    void SaveConfig();
    void SetTab(LauncherTab tab) {
        current_tab_ = tab;
        if (tab == LauncherTab::Trophies) {
            RefreshTrophies();
        }
    }

    void HandleFileDrop(const char* dropped_path);
    void QueueNewGamePath(const std::string& path);
    void SetGamePath(const std::string& path);
    void SetAutoLaunch(bool val) { auto_launch_pending_ = val; }
    void SetForceCloseOnExit(bool val) { force_close_on_exit_ = val; }
    bool LaunchGame();
    bool IsProcessRunning() { return process_manager_.IsRunning(); }
    bool IsPreparing() const { return is_preparing_.load(); }
    bool NeedsContinuousRender() const {
        return copy_feedback_timer_ > 0.0f || !rebinding_action_.empty() ||
               intel_modal_pending_ || exit_error_modal_pending_ ||
               is_fetching_upscaler_.load();
    }
    bool ShouldExitRequested() const { return exit_requested_; }
    bool PollIdleUpdates();
    bool ShouldCloseAfterGameExit();

    std::vector<std::string> DetectGameInstallations();
    GameIntegrityInfo CheckGameIntegrity(const std::filesystem::path& path, bool force_refresh = false);

    // Shared helpers used across tab modules
    static std::string GetCurrentTimeString();
    static bool CaseInsensitiveFind(std::string_view haystack, std::string_view needle);

private:
    std::filesystem::path app_dir_;
    std::filesystem::path config_path_;
    LauncherConfig config_;
    ProcessManager process_manager_;
    LauncherTab current_tab_{LauncherTab::Play};
    SDL_Window* window_{nullptr};
    float scale_{1.0f};
    float initial_scroll_y_{0.0f};

    // UI state
    char manual_command_buf_[4096]{0};
    char game_path_buf_[1024]{0};
    bool auto_scroll_log_{true};
    std::string flat_log_text_;
    size_t last_log_count_{0};
    bool should_scroll_bottom_{true};
    std::atomic<bool> is_preparing_{false};
    bool last_is_preparing_{false};
    size_t last_prep_log_len_{0};
    std::thread prep_thread_;
    // Optional upscaler asset fetcher state
    std::atomic<bool> is_fetching_upscaler_{false};
    std::atomic<bool> fetch_cancel_{false};
    std::atomic<float> fetch_progress_{0.0f};
    std::thread fetch_thread_;
    std::string fetch_stage_;
    std::string fetch_active_key_;
    std::string fetch_log_;
    bool upscaler_status_dirty_{true};
    std::map<std::string, rc::fetch::UpscalerAssetStatus> upscaler_statuses_;
    std::string pending_import_upscaler_key_;
    std::string pending_import_dll_path_;
    bool has_pending_import_dll_{false};
    void RefreshUpscalerStatuses(bool force = false);
    void QueueUpscalerImport(const std::string& key, const std::string& path);
    void StartUpscalerFetch(rc::fetch::UpscalerAssetId id, const std::filesystem::path& local_file = {});
    bool auto_launch_pending_{false};
    bool force_close_on_exit_{false};
    bool game_launched_in_session_{false};
    bool stopped_by_user_{false};
    std::string prep_log_;
    float copy_feedback_timer_{0.0f};
    bool intel_modal_pending_{false};
    bool intel_modal_opened_{false};
    enum class ExitErrorKind {
        None,
        UnsupportedCpu,
        UnsupportedBuild
    };
    ExitErrorKind exit_error_kind_{ExitErrorKind::None};
    bool exit_error_modal_pending_{false};
    bool exit_error_modal_opened_{false};
    std::string exit_error_detail_;
    bool exit_requested_{false};

    // Thread-safe path update queue from async dialogs / worker threads
    std::mutex pending_mutex_;
    std::string pending_game_path_;
    bool has_pending_game_path_{false};

    bool ProcessPendingUpdates();

    // Layout & Modal Sections
    void RenderHeader(float width, float height);
    void RenderSidebar(float width, float height);
    void RenderContentArea(float width, float height);
    void RenderIntelWarningModal();
    void HandleGameExitIfNeeded();
    void RenderExitErrorModal();

    // Tab Renderers
    void RenderPlayTab();
    void RenderSettingsTab();
    void RenderPatchesTab();
    void RenderControlsTab();
    void RenderTrophiesTab();
    void RenderManualEditTab();
    void RenderGameSetupTab();

    // Resolution, Memory & Preset Orchestration
    static std::pair<int, int> ComputeScaledRenderSize(int output_w, int output_h, const std::string& tier);
    ActiveResolutionInfo GetActiveResolutionInfo() const;
    void ApplyDisplayResolution(AspectMode aspect, int output_w, int output_h, const std::string& tier,
                                int custom_render_w = 0, int custom_render_h = 0);
    void RecomputeAutomaticMemory();
    void ApplySmartPreset(const std::string& preset_id);
    std::string DetectSmartPreset() const;
    void SeedDefaultPatchesIfFirstRun();
    bool EnsurePatchActive(const std::string& filename, bool active);
    bool SetPatchPresetParam(const std::string& filename, const std::string& param_name, const std::string& opt_key);
    bool SetPatchIntParam(const std::string& filename, const std::string& param_name, int val);

    // Patches helpers
    static bool IsLauncherManagedPatch(std::string_view filename);
    ManagedPatchState CheckManagedPatchState(std::string_view filename, std::string* out_detail = nullptr) const;
    std::vector<ManagedPatchDiagnostic> GetManagedPatchDiagnostics(bool only_required_by_active_config) const;
    bool HasFpsPatchFallback(std::string* out_reason = nullptr) const;
    bool HasAaModePatchFallback(std::string* out_reason = nullptr) const;
    void SyncAaModePatch(bool save_immediately = false);
    int GetActiveFpsTarget() const;
    void ApplyFpsTarget(int target_fps, bool sync_fps_limit = true);
    void RefreshPatches();
    void RefreshPatchLocks();
    void SaveActivePatches();
    void UpdatePatchParamInFile(const std::filesystem::path& file_path, const std::string& param_name, const std::string& new_val);
    bool IsSettingActive(const std::string& key) const;
    std::string GetSettingDisplayName(const std::string& key) const;
    std::string GetUpscalerPipelineLabel(bool is_native, bool compact = false) const;

    // Patches UI state
    std::vector<PatchCardInfo> loaded_patches_;
    std::set<std::string> active_patch_filenames_;

    // Trophies helpers
    enum class TrophyFilter {
        All,
        Unlocked,
        Locked
    };

    struct TrophyState {
        bool unlocked{false};
        int64_t timestamp{0};
    };

    void RefreshTrophies();
    void ResetTrophyProgress();
    void CheckTrophiesRefresh(bool force = false);
    std::filesystem::path GetTrophiesLogPath() const;

    // Helper utilities
    void UpdateManualCommandFromConfig();
    bool ValidateGameDirectory(const std::filesystem::path& dir, bool& has_eboot, bool& has_core, bool& has_content);
    bool SyncConfigFromGameFiles(bool force_all, bool throttle, bool log_changes);
    bool ApplyGameFilesPatch(bool create_if_missing, std::string* error_msg = nullptr);

    // Game config file sync state (detects external edits to pkg_settings.set / commandline.txt)
    std::filesystem::path synced_game_dir_;
    bool has_pkg_mtime_{false};
    std::filesystem::file_time_type last_pkg_mtime_{};
    bool has_cmd_mtime_{false};
    std::filesystem::file_time_type last_cmd_mtime_{};
    std::chrono::steady_clock::time_point last_file_sync_check_{};

    // Trophies UI state
    std::array<TrophyState, rc::trophy::TOTAL_TROPHIES> trophy_states_{};
    int unlocked_count_{0};
    int count_p_{0};
    int count_g_{0};
    int count_s_{0};
    int count_b_{0};
    TrophyFilter trophy_filter_{TrophyFilter::All};
    bool show_hidden_trophies_{false};
    char trophy_search_buf_[128]{0};
    std::chrono::steady_clock::time_point last_trophy_refresh_{};

    // Controls UI state
    std::string rebinding_action_;
    bool rebinding_is_secondary_{false};
    bool rebinding_just_started_{false};
};

} // namespace rc
