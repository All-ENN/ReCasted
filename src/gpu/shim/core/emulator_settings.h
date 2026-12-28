#pragma once
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <string>
#include "common/types.h"

enum AdaptiveSkipCachesMode : int {
    SkipCachesDisabled = 0,
    SkipCachesAdaptive = 1,
    SkipCachesForced = 2,
    SkipCachesValidateOnly = 3,
};

enum GpuReadbacksMode : int { Disabled, Relaxed, Precise };

class EmulatorSettingsImpl {
public:
    static EmulatorSettingsImpl* GetInstance() { static EmulatorSettingsImpl s; return &s; }
    static bool Flag(const char* name, const char* alt_name, bool fallback) {
        const char* v = std::getenv(name);
        if (!v && alt_name) v = std::getenv(alt_name);
        return v ? (v[0] == '1' || v[0] == 'y' || v[0] == 't') : fallback;
    }
    static long Number(const char* name, const char* alt_name, long fallback) {
        const char* v = std::getenv(name);
        if (!v && alt_name) v = std::getenv(alt_name);
        return v ? std::strtol(v, nullptr, 10) : fallback;
    }

    s32 GetGpuId() { static const auto value = s32(Number("RC_GPU_ID", "BB_GPU_ID", -1)); return value; }
    std::filesystem::path GetSysModulesDir() { return ""; }
    bool IsNeo() {
        static const auto value = [] {
            const char* v = std::getenv("RC_NEO_MODE");
            return v && v[0] != '0';
        }();
        return value;
    }
    u32 GetInternalScreenWidth() {
        static const auto value = [] {
            const char* v = std::getenv("RC_INTERNAL_WIDTH");
            if (!v) v = std::getenv("BB_INTERNAL_WIDTH");
            if (v) return u32(std::strtol(v, nullptr, 10));
            return 1920u;
        }();
        return value;
    }
    u32 GetInternalScreenHeight() {
        static const auto value = [] {
            const char* v = std::getenv("RC_INTERNAL_HEIGHT");
            if (!v) v = std::getenv("BB_INTERNAL_HEIGHT");
            if (v) return u32(std::strtol(v, nullptr, 10));
            return 1080u;
        }();
        return value;
    }
    std::string GetPresentMode() {
        const char* v = std::getenv("RC_PRESENT_MODE");
        if (!v) v = std::getenv("BB_PRESENT_MODE");
        return v ? v : "Mailbox";
    }
    int GetRcasAttenuation() { static const auto value = int(Number("RC_RCAS_ATTENUATION", "BB_RCAS_ATTENUATION", 250)); return value; }
    u32 GetReadbacksMode() { static const auto value = u32(Number("RC_READBACKS", "BB_READBACKS", GpuReadbacksMode::Relaxed)); return value; }
    u32 GetVblankFrequency() {
        static const u32 value = [] {
            const long hz = Number("RC_VBLANK_HZ", "BB_VBLANK_HZ", 60);
            return hz > 0 ? u32(hz) : 0u;
        }();
        return value;
    }
    u32 GetFrameLimit() {
        static const u32 value = u32(std::max(0L, Number("RC_FPS_LIMIT", "BB_FPS_LIMIT", 0)));
        return value;
    }
    s32 GetForceFlipRate() {
        static const auto value = s32(Number("RC_FORCE_FLIP_RATE", "BB_FORCE_FLIP_RATE", 0));
        return value;
    }
    bool IsSyncFlip() { static const auto value = Flag("RC_SYNC_FLIP", "BB_SYNC_FLIP", false); return value; }
    bool IsSyncSubmit() { static const auto value = Flag("RC_SYNC_SUBMIT", "BB_SYNC_SUBMIT", false); return value; }
    u32 GetMaxPendingFlips() { static const auto value = u32(std::max(1L, Number("RC_MAX_PENDING_FLIPS", "BB_MAX_PENDING_FLIPS", 2))); return value; }
    bool IsCopyGpuBuffers() { static const auto value = Flag("RC_COPY_GPU_BUFFERS", "BB_COPY_GPU_BUFFERS", false); return value; }
    bool IsDirectMemoryAccessEnabled() { static const auto value = Flag("RC_DIRECT_MEMORY_ACCESS", "BB_DIRECT_MEMORY_ACCESS", false); return value; }
    bool IsDumpShaders() { static const auto value = Flag("RC_DUMP_SHADERS", "BB_DUMP_SHADERS", false); return value; }
    bool IsFsrEnabled() { static const auto value = Flag("RC_FSR1", "BB_FSR1", false); return value; }
    bool IsFsr3Enabled() { static const auto value = Flag("RC_FSR3", nullptr, false); return value; }
    std::string GetUpscalerPluginPath() {
        static const std::string value = []() -> std::string {
            const char* v = std::getenv("RC_UPSCALER_PLUGIN");
            return (v && v[0] != '\0') ? std::string(v) : std::string{};
        }();
        return value;
    }
    std::string GetFgPluginPath() {
        static const std::string value = []() -> std::string {
            const char* v = std::getenv("RC_FG_PLUGIN");
            return (v && v[0] != '\0') ? std::string(v) : std::string{};
        }();
        return value;
    }
    float GetFsr3Sharpness() {
        static const auto value =
            static_cast<float>(std::clamp(Number("RC_FSR3_SHARPNESS", nullptr, 50), 0L, 100L)) /
            100.0f;
        return value;
    }
    /// Returns: -1 = auto (FP32 on Intel, FP16 on AMD/NVIDIA), 0 = force FP32, 1 = force FP16.
    int GetFsr3Fp16Mode() {
        static const int value = []() {
            const char* v = std::getenv("RC_FSR3_FP16");
            if (!v || v[0] == '\0' || v[0] == 'a' || v[0] == 'A') return -1;
            if (v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' || v[0] == 'F') return 0;
            if (v[0] == '1' || v[0] == 'y' || v[0] == 'Y' || v[0] == 't' || v[0] == 'T') return 1;
            return -1;
        }();
        return value;
    }
    /// Returns: 0 = luna (default), 1 = auto (SDK), 2 = off.
    int GetFsr3ReactiveMode() {
        static const int value = []() {
            const char* v = std::getenv("RC_FSR3_REACTIVE");
            if (!v || v[0] == '\0') return 0;
            if (v[0] == 'a' || v[0] == 'A') return 1;
            if (v[0] == 'o' || v[0] == 'O' || v[0] == '0' || v[0] == 'n' || v[0] == 'N') return 2;
            return 0;
        }();
        return value;
    }
    bool IsFsr3DebugViewEnabled() { static const auto value = Flag("RC_FSR3_DEBUG_VIEW", nullptr, false); return value; }
    bool IsFsr3FgEnabled() { static const auto value = Flag("RC_FSR3_FG", nullptr, false); return value; }
    bool IsFsr3FgPaceEnabled() { static const auto value = Flag("RC_FSR3_FG_PACE", nullptr, true); return value; }
    bool IsFsr3FgDebugViewEnabled() { static const auto value = Flag("RC_FSR3_FG_DEBUG", nullptr, false); return value; }
    bool IsFsr3FgTearLinesEnabled() { static const auto value = Flag("RC_FSR3_FG_TEAR_LINES", nullptr, false); return value; }
    bool IsFsr3FgOfHalfEnabled() { static const auto value = Flag("RC_FSR3_FG_OF_HALF", nullptr, false); return value; }
    bool IsHdrAllowed() { static const auto value = Flag("RC_HDR", "BB_HDR", false); return value; }
    bool IsNullGPU() { static const auto value = Flag("RC_NULL_GPU", "BB_NULL_GPU", false); return value; }
    bool IsPatchShaders() { return false; }
    bool IsPipelineCacheArchived() { return false; }
    bool IsPipelineCacheEnabled() { static const auto value = Flag("RC_PIPELINE_CACHE", "BB_PIPELINE_CACHE", true); return value; }
    bool IsAsyncShadersEnabled() { static const auto value = Flag("RC_ASYNC_SHADERS", "BB_ASYNC_SHADERS", true); return value; }
    u32 GetAsyncShaderThreads() {
        static const auto value =
            static_cast<u32>(std::clamp(Number("RC_ASYNC_SHADER_THREADS", "BB_ASYNC_SHADER_THREADS", 0), 0L, 8L));
        return value;
    }
    bool IsAsyncPipelineSaveEnabled() { static const auto value = Flag("RC_ASYNC_PIPELINE_SAVE", "BB_ASYNC_PIPELINE_SAVE", true); return value; }
    bool IsPrecompileEnabled() { static const auto value = Flag("RC_PRECOMPILE", nullptr, true); return value; }
    bool IsPrecompileForce() { static const auto value = Flag("RC_PRECOMPILE_FORCE", nullptr, false); return value; }
    u32 GetPrecompileThreads() {
        static const auto value =
            static_cast<u32>(std::clamp(Number("RC_PRECOMPILE_THREADS", nullptr, 0), 0L, 16L));
        return value;
    }
    bool IsShaderProfEnabled() { static const auto value = Flag("RC_SHADER_PROF", "BB_SHADER_PROF", false); return value; }
    u32 GetShaderProfThresholdMs() {
        static const auto value =
            static_cast<u32>(std::clamp(Number("RC_SHADER_PROF_MS", "BB_SHADER_PROF_MS", 2), 0L, 10000L));
        return value;
    }
    bool IsRcasEnabled() { static const auto value = Flag("RC_RCAS", "BB_RCAS", true); return value; }
    bool IsSmaaEnabled() { static const auto value = Flag("RC_SMAA", nullptr, false); return value; }
    /// Returns: 0 = low, 1 = medium, 2 = high (default), 3 = ultra.
    u32 GetSmaaPreset() {
        static const u32 value = []() -> u32 {
            const char* v = std::getenv("RC_SMAA_PRESET");
            if (!v || v[0] == '\0') return 2u;
            if (v[0] == '0' || v[0] == 'l' || v[0] == 'L') return 0u;
            if (v[0] == '1' || v[0] == 'm' || v[0] == 'M') return 1u;
            if (v[0] == '2' || v[0] == 'h' || v[0] == 'H') return 2u;
            if (v[0] == '3' || v[0] == 'u' || v[0] == 'U') return 3u;
            return 2u;
        }();
        return value;
    }
    /// Returns custom edge threshold override, or < 0 to use preset default.
    float GetSmaaThreshold() {
        static const float value = []() -> float {
            const char* v = std::getenv("RC_SMAA_THRESHOLD");
            if (!v || v[0] == '\0') return -1.0f;
            char* end = nullptr;
            const float parsed = std::strtof(v, &end);
            if (end == v) return -1.0f;
            return std::clamp(parsed, 0.0f, 0.5f);
        }();
        return value;
    }
    bool IsReadbackLinearImagesEnabled() { static const auto value = Flag("RC_READBACK_LINEAR", "BB_READBACK_LINEAR", true); return value; }
    bool IsReadbackLinearImagesAsync() {
        static const auto default_async =
            Flag("RC_READBACK_LINEAR_ASYNC", "BB_READBACK_LINEAR_ASYNC", true);
        return default_async && readback_linear_async_override_.load(std::memory_order_acquire);
    }
    void DisableReadbackLinearImagesAsync() {
        readback_linear_async_override_.store(false, std::memory_order_release);
    }
    bool IsRenderdocEnabled() { static const auto value = Flag("RC_RENDERDOC", "BB_RENDERDOC", false); return value; }
    bool IsShaderCollect() { return false; }
    bool IsUserfaultfdTracking() { return false; }
    bool IsVkCrashDiagnosticEnabled() { return false; }
    bool IsVkGuestMarkersEnabled() { static const auto value = Flag("RC_VK_MARKERS", "BB_VK_MARKERS", false); return value; }
    bool IsVkHostMarkersEnabled() { static const auto value = Flag("RC_VK_MARKERS", "BB_VK_MARKERS", false); return value; }
    bool IsVkValidationCoreEnabled() { return true; }
    bool IsVkValidationEnabled() { static const auto value = Flag("RC_VK_VALIDATION", "BB_VK_VALIDATION", false); return value; }
    bool IsVkValidationGpuEnabled() { return false; }
    bool IsVkValidationSyncEnabled() { static const auto value = Flag("RC_VK_VALIDATION_SYNC", "BB_VK_VALIDATION_SYNC", false); return value; }
    bool IsInlineFetchShader() { return false; }

    // GR2fork-specific optimizations
    u32 GetAdaptiveSkipCachesMode() { static const auto value = u32(Number("RC_SKIPCACHES", "BB_SKIPCACHES", AdaptiveSkipCachesMode::SkipCachesForced)); return value; }
    bool IsTextureLruLazyTouch() { return true; }
    bool IsGatherInputMemo() { return true; }
    u32 GetTrackerLockSpinRounds() { static const auto value = u32(Number("RC_TRACKER_SPIN", "BB_TRACKER_SPIN", 32)); return value; }
    bool IsGpuThreadCoreReserve() { static const auto value = Flag("RC_GPU_THREAD_CORE_RESERVE", "BB_GPU_THREAD_CORE_RESERVE", true); return value; }
    bool IsVkBackendEnabled() { static const auto value = Flag("RC_VK_BACKEND", "BB_VK_BACKEND", false); return value; }
    u32 GetVkBackendSpinUs() {
        static const auto value =
            static_cast<u32>(std::clamp(Number("RC_VK_BACKEND_SPIN_US", "BB_VK_BACKEND_SPIN_US", 0), 0L, 2000L));
        return value;
    }
    bool IsCpAsyncEnabled() { static const auto value = Flag("RC_CP_ASYNC", "BB_CP_ASYNC", false); return value; }
    u32 GetCpAsyncSpinUs() {
        static const auto value =
            static_cast<u32>(std::clamp(Number("RC_CP_ASYNC_SPIN_US", "BB_CP_ASYNC_SPIN_US", 0), 0L, 2000L));
        return value;
    }
    bool IsCpAsyncSyncFence() { static const auto value = Flag("RC_CP_ASYNC_SYNC_FENCE", "BB_CP_ASYNC_SYNC_FENCE", true); return value; }
    bool IsVertexLayoutMemo() { return true; }
    bool IsCoveredRangeSkip() { return true; }
    bool IsResidencyBitmap() { return true; }
    bool IsStreamBarrierSkip() { return true; }
    bool IsCleanSyncPeek() { return true; }
    bool IsReadbackOffload() { static const auto value = Flag("RC_READBACK_OFFLOAD", "BB_READBACK_OFFLOAD", true); return value; }
    u32 GetRingDrainFlushDraws() { static const auto value = u32(Number("RC_RING_DRAIN_FLUSH_DRAWS", "BB_RING_DRAIN_FLUSH_DRAWS", 256)); return value; }
    u32 GetPendingPopThrottle() { return 64; }
    u32 GetStreamCopyWorkers() { static const auto value = u32(Number("RC_STREAM_WORKERS", "BB_STREAM_WORKERS", 0)); return value; }
    bool IsSpecFpCache() { return true; }
    bool IsDynStateMemo() { return true; }
    bool IsRuntimeInfoStampGate() { return true; }
    bool IsOccludeAll() { static const auto value = Flag("RC_OCCLUDE_ALL", nullptr, false); return value; }
    bool IsOcclusionQueriesEnabled() { static const auto value = Flag("RC_OCCLUSION_QUERIES", "BB_OCCLUSION_QUERIES", true); return value; }
    u32 GetFlushDrawInterval() { static const auto value = u32(Number("RC_FLUSH_DRAW_INTERVAL", "BB_FLUSH_DRAW_INTERVAL", 512)); return value; }
    bool IsPipelineKeyStampReuse() { return true; }
    bool IsShaderParamsMemo() { return true; }
    u32 GetSpecFpCanonical() { return 2; }
    bool IsTextureViewMemo() { static const auto value = Flag("RC_TEXTURE_VIEW_MEMO", nullptr, true); return value; }
    bool IsDescDeltaInplace() { return true; }
    bool IsBindLinePrefetch() { return true; }
    bool IsGuestCopyHoldSegment() { return false; }
    bool IsFindimgTrustGen() { static const auto value = Flag("RC_FINDIMG_TRUST_GEN", nullptr, true); return value; }
    bool IsFindimgRangeInvalidate() { return true; }
    bool IsSpecFpSlotInplace() { return true; }
    bool IsSpecFpFront() { return true; }
    u32 GetFindimgMemoWays() { return 4; }
    u32 GetFindimgMemoEntries() { return 4096; }
    bool IsBindNoopMemo() { return true; }
    u32 GetSpecKeyFast() { return 2; }
    bool IsImageUpdateDirect() { return true; }
    bool IsDescLayoutShare() { return true; }
    bool IsRuntimeInfoInputMemo() { return true; }
    bool IsKeyReuseHashDiff() { return true; }
    bool IsDescDeltaPartial() { return true; }
    u32 GetShaderParamsMemoEntries() { return 1024; }
    bool IsDynStateStamp() { return true; }
    bool IsStaticColorWriteMask() { return true; }
    bool IsSpecKeyFused() { return true; }
    bool IsParserRegRun() { return true; }
    bool IsPushConstDedup() { return true; }
    u32 GetStreamCopyIdleUs() { static const auto value = u32(Number("RC_STREAM_COPY_IDLE_US", "BB_STREAM_COPY_IDLE_US", 20)); return value; }
    u32 GetStreamCopyLaneThreads() { static const auto value = u32(Number("RC_STREAM_COPY_LANE_THREADS", "BB_STREAM_COPY_LANE_THREADS", 1)); return value; }
    u32 GetStreamCopySpinRounds() { static const auto value = u32(Number("RC_STREAM_COPY_SPIN_ROUNDS", "BB_STREAM_COPY_SPIN_ROUNDS", 4)); return value; }
    s64 GetCpIdleSpinUs() { static const auto value = s64(Number("RC_CP_SPIN_US", "BB_CP_SPIN_US", 0)); return value; }
    bool IsTextureInvalidateFilter() { return true; }
    bool IsRtStateStamp() { return true; }
    bool IsPushVpMemo() { return true; }
    bool IsRiMemoFusedCmp() { return true; }
    bool IsBrMemFastState() { return true; }
    bool IsDescHeapRecycle() { return true; }
    bool IsPushDescFullLimit() { return true; }
    u32 GetBindWritePlan() { return 1; }
    bool IsFindimgMemoFirst() { return true; }
    bool IsFindimgSlotHint() { return true; }
    bool IsBindImageLean() { return true; }
    bool IsDescDeltaFlat() { return true; }
    u32 GetDrawGlueMemo() { return 1; }
    bool IsImageFastState() { return true; }
    bool IsGuestCopyLockBatch() { return true; }
    bool IsSpecMruPermProbe() { static const auto value = Flag("RC_SPEC_MRU_PERM_PROBE", "BB_SPEC_MRU_PERM_PROBE", true); return value; }
    bool IsClampAutoVtx() { static const auto value = Flag("RC_CLAMP_AUTO_VTX", "BB_CLAMP_AUTO_VTX", true); return value; }
    bool IsPerfLog() { static const auto value = Flag("RC_PERF_LOG", "BB_PERF_LOG", false); return value; }
    bool IsVramLogEnabled() { static const auto value = Flag("RC_VRAM_LOG", "BB_VRAM_LOG", false); return value; }
    u64 GetSimulatedVramMb() {
        static const auto value = [] {
            const long mb = Number("RC_SIMULATE_VRAM_MB", "BB_SIMULATE_VRAM_MB", 0);
            return mb > 0 ? static_cast<u64>(mb) : u64{0};
        }();
        return value;
    }
    bool IsSimulatedVramHard() {
        static const auto value = Flag("RC_SIMULATE_VRAM_HARD", "BB_SIMULATE_VRAM_HARD", false);
        return value;
    }
    /// -1 = auto (discrete GPU <= 4.5 GiB VRAM or RC_SIMULATE_VRAM_MB <= 4608), 0 = off, 1 = on.
    s32 GetLowVramMode() {
        static const auto value = static_cast<s32>(Number("RC_LOW_VRAM", "BB_LOW_VRAM", -1));
        return value;
    }
    s32 GetAsyncCopyQueueMode() {
        static const auto value =
            static_cast<s32>(Number("RC_ASYNC_COPY_QUEUE", "BB_ASYNC_COPY_QUEUE", -1));
        return value;
    }
    bool IsReadbackSubpage() { static const auto value = Flag("RC_READBACK_SUBPAGE", "BB_READBACK_SUBPAGE", true); return value; }
    bool IsC52fCpuCopy() { static const auto value = Flag("RC_C52F_CPU_COPY", "BB_C52F_CPU_COPY", true); return value; }
    bool IsC52fDedupEnabled() { static const auto value = Flag("RC_C52F_DEDUP", "BB_C52F_DEDUP", true); return value; }
    bool IsC52fDedupHashEnabled() { static const auto value = Flag("RC_C52F_DEDUP_HASH", "BB_C52F_DEDUP_HASH", false); return value; }
    bool IsComputeClear9e9bHleEnabled() { static const auto value = Flag("RC_9E9B_HLE", "BB_9E9B_HLE", true); return value; }
    u64 GetReadbackWindow() {
        static const auto value = [] {
            const char* env = std::getenv("RC_READBACK_WINDOW");
            if (!env) {
                return u64{0}; // Default 0: exact real size, no artificial widening
            }
            const u64 kib = std::strtoull(env, nullptr, 10);
            if (kib == 0) {
                return u64{0};
            }
            return std::bit_ceil(std::clamp<u64>(kib, 4, 16384)) * 1024;
        }();
        return value;
    }
    u64 GetFaultWindow() {
        static const auto value = [this] {
            const char* env = std::getenv("RC_FAULT_WINDOW");
            if (env && env[0] == '0' && env[1] == '\0') {
                return u64{0};
            }
            const u64 kib = env ? std::strtoull(env, nullptr, 10) : 256;
            return std::bit_ceil(std::clamp<u64>(kib, 4, 16384)) * 1024;
        }();
        return value;
    }
    u64 GetStreamThreshold() {
        static const auto value = [this] {
            const char* env = std::getenv("RC_STREAM_THRESHOLD");
            if (!env) {
                env = std::getenv("BB_STREAM_THRESHOLD");
            }
            if (env) {
                const u64 kib = std::strtoull(env, nullptr, 10);
                return kib * 1024ull;
            }
            return 16ull * 1024ull;
        }();
        return value;
    }
    u32 GetStreamCopyMinBytes() {
        static const auto value = [this] {
            const char* env = std::getenv("RC_STREAM_COPY_MIN_BYTES");
            if (!env) {
                env = std::getenv("RC_STREAM_MIN_BYTES");
            }
            if (!env) {
                env = std::getenv("BB_STREAM_COPY_MIN_BYTES");
            }
            if (env) {
                return static_cast<u32>(std::strtoul(env, nullptr, 10));
            }
            return 192u;
        }();
        return value;
    }
    const std::string& GetTrophyNotificationSide() { static const std::string s = "right"; return s; }
    double GetTrophyNotificationDuration() { return 6.0; }
    bool IsTrophyPopupDisabled() {
        static const auto value = Flag("RC_NO_TROPHY_POPUP", nullptr, false);
        return value;
    }
    int GetVolumeSlider() { return 100; }
    int GetAudioBackend() { return 0; } // 0 = SDL

private:
    std::atomic<bool> readback_linear_async_override_{true};
};

#define EmulatorSettings (*EmulatorSettingsImpl::GetInstance())
