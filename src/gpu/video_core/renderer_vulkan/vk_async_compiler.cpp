// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <fstream>
#include <system_error>

#include "common/assert.h"
#include "common/logging/log.h"
#include "common/thread.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "video_core/renderer_vulkan/vk_async_compiler.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

bool AsyncCompiler::WriteVkPipelineCacheFile(const std::filesystem::path& cache_file,
                                             std::span<const u8> data) {
    if (data.size() <= 32) {
        return false;
    }
    std::error_code ec;
    if (!cache_file.parent_path().empty()) {
        std::filesystem::create_directories(cache_file.parent_path(), ec);
    }
    const auto tmp_file = cache_file.string() + ".tmp";
    std::ofstream file(tmp_file, std::ios::binary | std::ios::trunc);
    if (!file.is_open()) {
        return false;
    }
    file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    file.close();
    if (file.fail()) {
        std::filesystem::remove(tmp_file, ec);
        return false;
    }
    std::filesystem::rename(tmp_file, cache_file, ec);
    if (ec) {
        std::filesystem::remove(tmp_file, ec);
        return false;
    }
    LOG_INFO(Render_Vulkan, "Saved VkPipelineCache to {} ({} bytes)", cache_file.string(),
             data.size());
    return true;
}

AsyncCompiler::AsyncCompiler(const Instance& instance, Scheduler& scheduler,
                             DescriptorHeap& desc_heap, PipelineLayoutCache* layouts,
                             const Shader::Profile& profile, bool spec_fp_cache, u32 num_threads,
                             std::span<const u8> initial_vk_cache_data)
    : instance_{instance}, scheduler_{scheduler}, desc_heap_{desc_heap}, layouts_{layouts},
      profile_{profile}, spec_fp_cache_{spec_fp_cache} {
    const u32 count = std::min(num_threads, 8u);
    workers_.reserve(count);
    const vk::Device device = instance_.GetDevice();
    const bool use_seed =
        !initial_vk_cache_data.empty() && initial_vk_cache_data.size() < 64 * 1024 * 1024;
    for (u32 i = 0; i < count; ++i) {
        auto w = std::make_unique<Worker>();
        const vk::PipelineCacheCreateInfo cache_ci = {
            .initialDataSize = use_seed ? initial_vk_cache_data.size() : 0u,
            .pInitialData = use_seed ? initial_vk_cache_data.data() : nullptr,
        };
        auto [res, cache] = device.createPipelineCacheUnique(cache_ci);
        if (res != vk::Result::eSuccess && use_seed) {
            auto [clean_res, clean_cache] = device.createPipelineCacheUnique({});
            res = clean_res;
            cache = std::move(clean_cache);
        }
        ASSERT_MSG(res == vk::Result::eSuccess, "Failed to create worker pipeline cache: {}",
                   vk::to_string(res));
        w->cache = std::move(cache);
        workers_.push_back(std::move(w));
    }
    for (size_t i = 0; i < workers_.size(); ++i) {
        workers_[i]->thread =
            std::jthread([this, i](std::stop_token stoken) { WorkerLoop(stoken, i); });
    }
    save_thread_ = std::jthread([this](std::stop_token stoken) { SaveLoop(stoken); });
}

AsyncCompiler::~AsyncCompiler() {
    Shutdown();
}

void AsyncCompiler::EnqueueGraphics(std::unique_ptr<AsyncGraphicsJob> job) {
    if (!job || workers_.empty() || shutting_down_.load(std::memory_order_acquire)) {
        return;
    }
    active_jobs_.fetch_add(1, std::memory_order_acq_rel);
    {
        std::scoped_lock lock{queue_mutex_};
        pending_jobs_.push_back(std::move(job));
    }
    queue_cv_.notify_one();
}

std::unique_ptr<AsyncGraphicsJob> AsyncCompiler::TryPopCompleted() {
    if (!has_completed_.load(std::memory_order_acquire)) {
        return nullptr;
    }
    std::scoped_lock lock{completed_mutex_};
    if (completed_jobs_.empty()) {
        has_completed_.store(false, std::memory_order_release);
        return nullptr;
    }
    auto job = std::move(completed_jobs_.front());
    completed_jobs_.pop_front();
    has_completed_.store(!completed_jobs_.empty(), std::memory_order_release);
    return job;
}

void AsyncCompiler::MergeWorkerCaches(vk::PipelineCache dst_cache, bool wait_busy) {
    if (!dst_cache) {
        return;
    }
    const vk::Device device = instance_.GetDevice();
    for (const auto& w : workers_) {
        if (!w || !w->cache) {
            continue;
        }
        std::unique_lock lock{w->cache_mutex, std::defer_lock};
        if (wait_busy) {
            lock.lock();
        } else if (!lock.try_lock()) {
            continue;
        }
        const vk::PipelineCache src = *w->cache;
        const auto res = device.mergePipelineCaches(dst_cache, 1, &src);
        if (res != vk::Result::eSuccess) {
            LOG_WARNING(Render_Vulkan, "mergePipelineCaches failed: {}", vk::to_string(res));
        }
    }
}

void AsyncCompiler::WaitIdle() {
    if (active_jobs_.load(std::memory_order_acquire) == 0) {
        return;
    }
    std::unique_lock lock{queue_mutex_};
    idle_cv_.wait(lock, [this] { return active_jobs_.load(std::memory_order_acquire) == 0; });
}

bool AsyncCompiler::EnqueueCacheSave(std::filesystem::path cache_file, std::vector<u8> data) {
    if (shutting_down_.load(std::memory_order_acquire) || data.size() <= 32) {
        return false;
    }
    {
        std::scoped_lock lock{save_mutex_};
        if (save_busy_ || save_pending_) {
            return false;
        }
        save_path_ = std::move(cache_file);
        save_data_ = std::move(data);
        save_pending_ = true;
    }
    save_cv_.notify_one();
    return true;
}

void AsyncCompiler::WaitSaveIdle() {
    std::unique_lock lock{save_mutex_};
    save_cv_.wait(lock, [this] { return !save_pending_ && !save_busy_; });
}

void AsyncCompiler::Shutdown() {
    if (shutting_down_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    for (auto& w : workers_) {
        if (w) {
            w->thread.request_stop();
        }
    }
    queue_cv_.notify_all();
    for (auto& w : workers_) {
        if (w && w->thread.joinable()) {
            w->thread.join();
        }
    }
    save_thread_.request_stop();
    save_cv_.notify_all();
    if (save_thread_.joinable()) {
        save_thread_.join();
    }
    const vk::Device device = instance_.GetDevice();
    {
        std::scoped_lock lock{queue_mutex_};
        while (!pending_jobs_.empty()) {
            auto& job = pending_jobs_.front();
            if (job) {
                for (auto& st : job->stages) {
                    if (st.compiled_new_module && st.module) {
                        device.destroyShaderModule(st.module);
                        st.module = nullptr;
                    }
                }
            }
            pending_jobs_.pop_front();
        }
    }
    {
        std::scoped_lock lock{completed_mutex_};
        while (!completed_jobs_.empty()) {
            auto& job = completed_jobs_.front();
            if (job) {
                for (auto& st : job->stages) {
                    if (st.compiled_new_module && st.module) {
                        device.destroyShaderModule(st.module);
                        st.module = nullptr;
                    }
                }
            }
            completed_jobs_.pop_front();
        }
        has_completed_.store(false, std::memory_order_release);
    }
}

void AsyncCompiler::WorkerLoop(std::stop_token stoken, size_t worker_idx) {
    Common::SetCurrentThreadName("shadPS4:AsyncShdr");
    if (const u64 strip_mask = Common::GetExclusionStripMask(); strip_mask != 0) {
        Common::SetCurrentThreadAffinityMask(~strip_mask);
    }
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    Worker& worker = *workers_[worker_idx];
    for (;;) {
        std::unique_ptr<AsyncGraphicsJob> job;
        {
            std::unique_lock lock{queue_mutex_};
            queue_cv_.wait(lock, stoken, [this] { return !pending_jobs_.empty(); });
            if (stoken.stop_requested() && pending_jobs_.empty()) {
                return;
            }
            if (pending_jobs_.empty()) {
                continue;
            }
            job = std::move(pending_jobs_.front());
            pending_jobs_.pop_front();
        }

        if (job && !stoken.stop_requested()) {
            ExecuteJob(worker, *job);
        } else if (job) {
            const vk::Device device = instance_.GetDevice();
            for (auto& st : job->stages) {
                if (st.compiled_new_module && st.module) {
                    device.destroyShaderModule(st.module);
                    st.module = nullptr;
                }
            }
            job.reset();
        }

        if (job) {
            std::scoped_lock lock{completed_mutex_};
            completed_jobs_.push_back(std::move(job));
            has_completed_.store(true, std::memory_order_release);
        }
        if (active_jobs_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            idle_cv_.notify_all();
        }
    }
}

void AsyncCompiler::SaveLoop(std::stop_token stoken) {
    Common::SetCurrentThreadName("shadPS4:VkCacheIO");
    if (const u64 strip_mask = Common::GetExclusionStripMask(); strip_mask != 0) {
        Common::SetCurrentThreadAffinityMask(~strip_mask);
    }
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    for (;;) {
        std::filesystem::path path;
        std::vector<u8> data;
        {
            std::unique_lock lock{save_mutex_};
            save_cv_.wait(lock, stoken, [this] { return save_pending_; });
            if (stoken.stop_requested() && !save_pending_) {
                return;
            }
            if (!save_pending_) {
                continue;
            }
            path = std::move(save_path_);
            data = std::move(save_data_);
            save_pending_ = false;
            save_busy_ = true;
        }

        const auto t0 = std::chrono::steady_clock::now();
        WriteVkPipelineCacheFile(path, data);
        const auto t1 = std::chrono::steady_clock::now();
        last_save_io_ns_.fetch_add(
            static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()),
            std::memory_order_acq_rel);

        {
            std::scoped_lock lock{save_mutex_};
            save_busy_ = false;
        }
        save_cv_.notify_all();
    }
}

void AsyncCompiler::ExecuteJob(Worker& worker, AsyncGraphicsJob& job) {
    const vk::Device device = instance_.GetDevice();
    Shader::Backend::Bindings running_binding{};
    std::array<const Shader::Info*, MaxShaderStages> worker_infos{};
    std::array<vk::ShaderModule, MaxShaderStages> worker_modules{};
    const Shader::Gcn::FetchShaderData* fetch_ptr = job.has_fetch_shader ? &job.fetch_shader : nullptr;

    const auto init_stage_session = [](AsyncStageJob& st) {
        Shader::ShaderParams sp{.user_data = st.user_data_copy,
                                .code = st.code_copy,
                                .hash = st.pgm_hash};
        st.session = std::make_unique<Shader::StageCompileSession>(
            st.hw_stage, st.sw_stage, sp, st.runtime_info_copy);
        st.session->info.pgm_base = st.pgm_base;
        if (st.snapshot_info && st.snapshot_info->fetch_snapshot) {
            st.session->info.fetch_snapshot = st.snapshot_info->fetch_snapshot;
        }
    };

    // Phase-1 SRT discovery for brand-new stages using SMRD loads: compile up to
    // GenerateSrtProgram without reading live guest SRT memory. If any stage emits a non-null
    // walker_func, return the discovered PersistentSrtInfo to PipelineCache so the next draw
    // can snapshot live SRT bytes on the main thread before full compilation.
    bool any_srt_discovered = false;
    for (const auto l_stage : AsyncGraphicsStageOrder) {
        const u32 slot = static_cast<u32>(l_stage);
        auto& st = job.stages[slot];
        if (!st.active || !st.discover_srt_only) {
            continue;
        }
        const auto fe_t0 = std::chrono::steady_clock::now();
        init_stage_session(st);
        st.session->info.skip_srt_refresh = true;
        Shader::TranslateProgramBegin(st.code_copy, *st.session, profile_);
        std::vector<u32>().swap(st.code_copy);
        st.discovered_srt_info = st.session->info.srt_info;
        st.discovered_srt = true;
        st.discover_srt_only = false;
        st.be_ns += static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                                 fe_t0)
                .count());
        if (st.session->info.srt_info.walker_func != nullptr) {
            any_srt_discovered = true;
            st.session.reset();
        } else {
            st.frontend_done = true;
            st.session->info.skip_srt_refresh = false;
        }
    }
    if (any_srt_discovered) {
        for (auto& st : job.stages) {
            st.session.reset();
            std::vector<u32>().swap(st.code_copy);
        }
        return;
    }

    for (const auto l_stage : AsyncGraphicsStageOrder) {
        const u32 slot = static_cast<u32>(l_stage);
        auto& st = job.stages[slot];
        if (!st.active) {
            continue;
        }

        if (!st.needs_compile && !st.existing_candidates.empty()) {
            ASSERT(st.snapshot_info);
            Shader::StageSpecialization probe_spec(*st.snapshot_info, st.runtime_info_copy,
                                                   profile_, running_binding);
            if (spec_fp_cache_) {
                probe_spec.ComputeSig();
            }
            for (const auto& cand : st.existing_candidates) {
                const bool sig_match =
                    (!spec_fp_cache_ || cand.spec.sig == 0 ||
                     (cand.spec.sig == probe_spec.sig && cand.spec.sig2 == probe_spec.sig2));
                if (sig_match && cand.spec == probe_spec) {
                    st.reused_candidate = true;
                    st.reused_perm_idx = cand.perm_idx;
                    st.reused_perm_hash = cand.perm_hash;
                    st.module = cand.module;
                    st.source_perm_hash = cand.perm_hash;
                    break;
                }
            }
            if (!st.reused_candidate) {
                st.needs_compile = true;
            }
        }

        if (st.needs_compile) {
            const Shader::Backend::Bindings start_binding = running_binding;
            const auto be_t0 = std::chrono::steady_clock::now();
            if (!st.frontend_done) {
                if (!st.session) {
                    init_stage_session(st);
                }
                const bool had_pre_flat = !st.pre_flattened_ud.empty();
                st.session->info.pre_flattened_ud = std::move(st.pre_flattened_ud);
                Shader::TranslateProgramBegin(st.code_copy, *st.session, profile_);
                if (st.session->info.srt_info.walker_func != nullptr && !had_pre_flat) {
                    LOG_ERROR(Render_Vulkan,
                              "SRT walker executed on worker without snapshot for stage {} "
                              "shader {:#x} (is_new={})",
                              static_cast<u32>(st.sw_stage), st.pgm_hash,
                              st.is_new_program ? 1 : 0);
                }
                st.frontend_done = true;
                std::vector<u32>().swap(st.code_copy);
            }
            ASSERT(st.session);
            Shader::TranslateProgramFinish(*st.session, profile_);
            st.session->info.ResolveDirectReads();
            if (st.prescan_checked) {
                if (st.sw_stage == Shader::SwStage::Fragment &&
                    st.session->info.mrt_mask != st.prescan_mrt_mask) {
                    LOG_WARNING(Render_Vulkan,
                                "Prescan MRT mask mismatch for PS {:#x}: prescan={:#x} actual={:#x}",
                                st.pgm_hash, st.prescan_mrt_mask, st.session->info.mrt_mask);
                }
                if (!st.prescan_maybe_writes_storage) {
                    bool any_w = false;
                    for (const auto& img : st.session->info.images) {
                        if (img.is_written) {
                            any_w = true;
                            break;
                        }
                    }
                    for (const auto& buf : st.session->info.buffers) {
                        if (!buf.IsSpecial() && buf.is_written) {
                            any_w = true;
                            break;
                        }
                    }
                    if (any_w) {
                        LOG_ERROR(Render_Vulkan,
                                  "Prescan missed storage write for stage {} shader {:#x}",
                                  static_cast<u32>(st.sw_stage), st.pgm_hash);
                    }
                }
            }
            const auto spv_t0 = std::chrono::steady_clock::now();
            if (st.is_new_program) {
                st.spv = Shader::Backend::SPIRV::EmitSPIRV(
                    profile_, st.session->runtime_info, *st.session->ir_program, running_binding);
            } else {
                Shader::Backend::Bindings tmp_binding = start_binding;
                st.spv = Shader::Backend::SPIRV::EmitSPIRV(
                    profile_, st.session->runtime_info, *st.session->ir_program, tmp_binding);
                ASSERT(st.snapshot_info);
                st.snapshot_info->AddBindings(running_binding);
            }
            const auto mod_t0 = std::chrono::steady_clock::now();
            PipelineCache::ScanCommutingBufferAtomics(st.session->info, st.spv,
                                                      start_binding.unified, false);
            st.module = CompileSPV(st.spv, device);
            const auto mod_t1 = std::chrono::steady_clock::now();

            st.spec.emplace(st.session->info, st.session->runtime_info, profile_, start_binding);
            if (spec_fp_cache_) {
                st.spec->ComputeSig();
            }
            if (l_stage == Shader::SwStage::Vertex && !st.spec->fetch_shader_data.Empty()) {
                job.fetch_shader = st.spec->fetch_shader_data;
                job.has_fetch_shader = true;
                fetch_ptr = &job.fetch_shader;
            }
            // Free intermediate IR pools cleanly now that SPIR-V and Info are complete.
            st.session->ir_program.reset();
            st.session->cfg.reset();
            st.session->pools.ReleaseContents();
            st.needs_compile = false;

            st.compiled_new_module = true;
            st.be_ns += static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(spv_t0 - be_t0).count());
            st.spv_ns = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(mod_t0 - spv_t0).count());
            st.mod_ns = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(mod_t1 - mod_t0).count());

            worker_infos[slot] = &st.session->info;
            worker_modules[slot] = st.module;
        } else {
            ASSERT(st.snapshot_info && st.module);
            st.snapshot_info->AddBindings(running_binding);
            worker_infos[slot] = st.snapshot_info.get();
            worker_modules[slot] = st.module;
            st.session.reset();
        }
    }

    const auto pipe_t0 = std::chrono::steady_clock::now();
    {
        std::scoped_lock cache_lock{worker.cache_mutex};
        job.pipeline = std::make_unique<GraphicsPipeline>(
            instance_, scheduler_, desc_heap_, layouts_, profile_, job.key, *worker.cache,
            worker_infos, job.runtime_infos, fetch_ptr, worker_modules, job.sdata, false);
    }
    const auto pipe_t1 = std::chrono::steady_clock::now();
    job.pipe_ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(pipe_t1 - pipe_t0).count());
    job.vk_ns = job.pipeline->VkCreateNs();
}

} // namespace Vulkan
