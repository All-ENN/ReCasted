// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <thread>
#include <vector>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "shader_recompiler/specialization.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"

namespace Vulkan {

// Exact binding order shared with PipelineCache::RefreshGraphicsStages (excludes Compute).
inline constexpr std::array<Shader::SwStage, MaxShaderStages - 1> AsyncGraphicsStageOrder = {
    Shader::SwStage::Fragment,
    Shader::SwStage::TessellationControl,
    Shader::SwStage::TessellationEval,
    Shader::SwStage::Vertex,
    Shader::SwStage::Geometry,
};

class DescriptorHeap;
class Instance;
class PipelineLayoutCache;
class Scheduler;

struct AsyncStageJob {
    struct CandidatePerm {
        vk::ShaderModule module{};
        Shader::StageSpecialization spec{};
        u64 perm_hash{};
        u32 perm_idx{};
    };

    bool active{};
    bool needs_compile{};
    bool is_new_program{};
    bool frontend_done{true};
    bool discover_srt_only{};
    bool discovered_srt{};
    bool prescan_checked{};
    u8 prescan_mrt_mask{};
    bool prescan_maybe_writes_storage{};
    Shader::HwStage hw_stage{};
    Shader::SwStage sw_stage{};
    u64 pgm_hash{};
    u32 out_slot{};
    u64 source_perm_hash{};

    VAddr pgm_base{};
    std::vector<u32> code_copy;
    std::vector<u32> pre_flattened_ud;
    Shader::PersistentSrtInfo discovered_srt_info{};
    std::array<u32, Shader::NUM_USER_DATA_REGS> user_data_copy{};
    Shader::RuntimeInfo runtime_info_copy{};

    std::unique_ptr<Shader::Info> snapshot_info;
    std::array<u32, Shader::NUM_USER_DATA_REGS> snapshot_ud{};
    vk::ShaderModule module{};

    std::unique_ptr<Shader::StageCompileSession> session;
    std::vector<u32> spv;
    std::optional<Shader::StageSpecialization> spec{};

    std::vector<CandidatePerm> existing_candidates;
    bool reused_candidate{};
    u32 reused_perm_idx{};
    u64 reused_perm_hash{};

    u64 be_ns{};
    u64 spv_ns{};
    u64 mod_ns{};
    bool compiled_new_module{};
};

struct AsyncGraphicsJob {
    u64 generation{};
    u64 dedup_key{};
    GraphicsPipelineKey key{};
    std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
    Shader::Gcn::FetchShaderData fetch_shader{};
    bool has_fetch_shader{};
    std::array<AsyncStageJob, MaxShaderStages> stages{};
    GraphicsPipeline::SerializationSupport sdata{};
    std::unique_ptr<GraphicsPipeline> pipeline{};
    u64 pipe_ns{};
    u64 vk_ns{};
    u32 active_mask{};
};

class AsyncCompiler {
public:
    AsyncCompiler(const Instance& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
                  PipelineLayoutCache* layouts, const Shader::Profile& profile, bool spec_fp_cache,
                  u32 num_threads, std::span<const u8> initial_vk_cache_data);
    ~AsyncCompiler();

    AsyncCompiler(const AsyncCompiler&) = delete;
    AsyncCompiler& operator=(const AsyncCompiler&) = delete;

    void EnqueueGraphics(std::unique_ptr<AsyncGraphicsJob> job);
    std::unique_ptr<AsyncGraphicsJob> TryPopCompleted();

    [[nodiscard]] bool HasCompleted() const noexcept {
        return has_completed_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool HasPending() const noexcept {
        return active_jobs_.load(std::memory_order_acquire) > 0;
    }

    [[nodiscard]] u32 WorkerCount() const noexcept {
        return static_cast<u32>(workers_.size());
    }

    void MergeWorkerCaches(vk::PipelineCache dst_cache, bool wait_busy);
    void WaitIdle();
    [[nodiscard]] bool IsSaveBusy() noexcept {
        std::scoped_lock lock{save_mutex_};
        return save_busy_ || save_pending_;
    }
    bool EnqueueCacheSave(std::filesystem::path cache_file, std::vector<u8> data);
    void WaitSaveIdle();
    void Shutdown();

    [[nodiscard]] u64 ConsumeCompletedSaveIoNs() noexcept {
        return last_save_io_ns_.exchange(0, std::memory_order_acq_rel);
    }

    static bool WriteVkPipelineCacheFile(const std::filesystem::path& cache_file,
                                         std::span<const u8> data);

private:
    struct Worker {
        std::mutex cache_mutex;
        vk::UniquePipelineCache cache;
        std::jthread thread;
    };

    void WorkerLoop(std::stop_token stoken, size_t worker_idx);
    void SaveLoop(std::stop_token stoken);
    void ExecuteJob(Worker& worker, AsyncGraphicsJob& job);

    const Instance& instance_;
    Scheduler& scheduler_;
    DescriptorHeap& desc_heap_;
    PipelineLayoutCache* layouts_{};
    const Shader::Profile& profile_;
    bool spec_fp_cache_{};

    std::vector<std::unique_ptr<Worker>> workers_;
    std::mutex queue_mutex_;
    std::condition_variable_any queue_cv_;
    std::deque<std::unique_ptr<AsyncGraphicsJob>> pending_jobs_;

    std::mutex completed_mutex_;
    std::deque<std::unique_ptr<AsyncGraphicsJob>> completed_jobs_;
    std::atomic<bool> has_completed_{false};

    std::atomic<u32> active_jobs_{0};
    std::condition_variable_any idle_cv_;

    std::mutex save_mutex_;
    std::condition_variable_any save_cv_;
    std::jthread save_thread_;
    bool save_pending_{false};
    bool save_busy_{false};
    std::filesystem::path save_path_{};
    std::vector<u8> save_data_{};
    std::atomic<u64> last_save_io_ns_{0};

    std::atomic<bool> shutting_down_{false};
};

} // namespace Vulkan
