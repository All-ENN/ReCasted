// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstdint>

namespace VideoCore {

/// Lightweight multi-thread performance counters drained every 300 frames by Rasterizer::OnSubmit.
/// Durations live in raw RDTSC ticks unless suffixed with _ns, keeping hot-path writes cheap.
struct PerfStats {
    // GPU Command Processor (Liverpool::Process)
    std::atomic<uint64_t> cp_active_ticks{0};
    std::atomic<uint64_t> cp_sleep_ticks{0};
    std::atomic<uint64_t> cp_sleep_total_ticks{0};
    std::atomic<uint64_t> cp_sleep_rb_ticks{0};
    std::atomic<uint64_t> cp_volabel_cnt{0};
    std::atomic<uint64_t> cp_volabel_ticks{0};
    std::atomic<uint64_t> cp_wait_cnt{0};
    std::atomic<uint64_t> cp_wait_ticks{0};
    std::atomic<uint64_t> cp_poll_spins{0};

    // Guest GnmDriver waits & submissions
    std::atomic<uint64_t> gnm_idle_cnt{0};
    std::atomic<uint64_t> gnm_idle_ticks{0};
    std::atomic<uint64_t> gnm_submit_flips{0};
    std::atomic<uint64_t> gnm_submit_done{0};

    // Buffer readbacks (OffloadReadback + ReadMemory fallback)
    std::atomic<uint64_t> dlbuf_off_cnt{0};
    std::atomic<uint64_t> dlbuf_off_calls{0};
    std::atomic<uint64_t> dlbuf_off_wr_calls{0};
    std::atomic<uint64_t> dlbuf_off_rounds{0};
    std::atomic<uint64_t> dlbuf_off_busy_cnt{0};
    std::atomic<uint64_t> dlbuf_off_pre_busy_cnt{0};
    std::atomic<uint64_t> dlbuf_off_pre_busy_ticks{0};
    std::atomic<uint64_t> dlbuf_off_rec_busy_cnt{0};
    std::atomic<uint64_t> dlbuf_off_rec_busy_ticks{0};
    std::atomic<uint64_t> dlbuf_off_unsub_cnt{0};
    std::atomic<uint64_t> dlbuf_off_send_ticks{0};
    std::atomic<uint64_t> dlbuf_off_sem_ticks{0};
    std::atomic<uint64_t> dlbuf_off_fin_ticks{0};
    std::atomic<uint64_t> dlbuf_off_empty_cnt{0};
    std::atomic<uint64_t> dlbuf_off_veto_cnt{0};
    std::atomic<uint64_t> dlbuf_off_retry_cnt{0};
    std::atomic<uint64_t> dlbuf_off_fail_cnt{0};
    std::atomic<uint64_t> dlbuf_off_bytes{0};
    std::atomic<uint64_t> dlbuf_off_wait_ticks{0};
    std::atomic<uint64_t> dlbuf_async_ok_cnt{0};
    std::atomic<uint64_t> dlbuf_async_free_cnt{0};
    std::atomic<uint64_t> dlbuf_async_free_ticks{0};
    std::atomic<uint64_t> dlbuf_async_wait_cnt{0};
    std::atomic<uint64_t> dlbuf_async_wait_ticks{0};
    std::atomic<uint64_t> dlbuf_async_b2_cnt{0};
    std::atomic<uint64_t> dlbuf_async_b2_sub_ticks{0};
    std::atomic<uint64_t> dlbuf_async_curr_cnt{0};
    std::atomic<uint64_t> dlbuf_async_ovf_cnt{0};
    std::atomic<uint64_t> dlbuf_async_sem_ticks{0};
    std::atomic<uint64_t> dlbuf_ovlp_cnt{0};
    std::atomic<uint64_t> dlbuf_disjoint_cnt{0};
    std::atomic<uint64_t> dlbuf_sync_cnt{0};
    std::atomic<uint64_t> dlbuf_sync_ticks{0};
    std::atomic<uint64_t> rb_subpage_ok{0};
    std::atomic<uint64_t> rb_subpage_cache_hit{0};
    std::atomic<uint64_t> rb_subpage_fb_ovlp{0};
    std::atomic<uint64_t> rb_subpage_fb_op{0};
    std::atomic<uint64_t> rb_subpage_fb_busy{0};

    // Runtime barriers & transfers (draw scheduler)
    std::atomic<uint64_t> rt_flush_barriers{0};
    std::atomic<uint64_t> rt_flush_endrender{0};
    std::atomic<uint64_t> rt_flush_eall{0};
    std::atomic<uint64_t> rt_flush_img_barriers{0};
    std::atomic<uint64_t> rt_flush_buf_raw{0};
    std::atomic<uint64_t> rt_flush_buf_war{0};
    std::atomic<uint64_t> rt_raw_copy{0};
    std::atomic<uint64_t> rt_raw_comp{0};
    std::atomic<uint64_t> rt_raw_gfx{0};
    std::atomic<uint64_t> rt_flush_img_only{0};
    std::atomic<uint64_t> rt_flush_dma_mem{0};
    std::atomic<uint64_t> rt_flush_sub_mem{0};
    std::atomic<uint64_t> rt_db_kept_rw{0};
    std::atomic<uint64_t> rt_img_transits{0};
    std::atomic<uint64_t> rt_img_tex{0};
    std::atomic<uint64_t> rt_img_stor{0};
    std::atomic<uint64_t> rt_img_rt{0};
    std::atomic<uint64_t> rt_img_db{0};
    std::atomic<uint64_t> rt_img_fbl{0};
    std::atomic<uint64_t> rt_copy_buf{0};
    std::atomic<uint64_t> rt_fill_buf{0};
    std::atomic<uint64_t> rt_upload_img{0};
    std::atomic<uint64_t> rt_download_img{0};

    // Compute / Fault / Async image downloads / TileManager
    std::atomic<uint64_t> fault_disp_cnt{0};
    std::atomic<uint64_t> tile_cnt{0};
    std::atomic<uint64_t> detile_cnt{0};
    std::atomic<uint64_t> dlimg_async_cnt{0};
    std::atomic<uint64_t> dlimg_async_bytes{0};
    std::atomic<uint64_t> dlimg_bg_cnt{0};
    std::atomic<uint64_t> dlimg_bg_ticks{0};

    // Descriptor binding split (Pipeline::BindResources)
    std::atomic<uint64_t> desc_push_calls{0};
    std::atomic<uint64_t> desc_push_unchanged{0};
    std::atomic<uint64_t> desc_heap_calls{0};
    std::atomic<uint64_t> desc_heap_descs{0};

    // Presenter & VideoOut (PresentThread / Flip / PrepareFrame)
    std::atomic<uint64_t> pres_flips{0};
    std::atomic<uint64_t> pres_idle_frames{0};
    std::atomic<uint64_t> pres_getframe_ticks{0};
    std::atomic<uint64_t> pres_acq_ticks{0};
    std::atomic<uint64_t> pres_prep_ticks{0};
    std::atomic<uint64_t> pres_submit_ticks{0};
    std::atomic<uint64_t> pres_lock_ticks{0};
    std::atomic<uint64_t> pres_khr_ticks{0};

    // Kernel equeue small-timer spins
    std::atomic<uint64_t> equeue_small_yields{0};

    // CopyBuffer caller breakdown: 0=sync, 1=dma, 2=hle_fef, 3=dlbuf, 4=bda
    std::array<std::atomic<uint64_t>, 5> xfer_copy_cnt{};
    std::array<std::atomic<uint64_t>, 5> xfer_copy_bytes{};
    std::array<std::atomic<uint64_t>, 5> xfer_copy_max{};

    void RecordCopyBufferSite(size_t site, uint64_t bytes) noexcept {
        if (site >= xfer_copy_cnt.size()) {
            return;
        }
        xfer_copy_cnt[site].fetch_add(1, std::memory_order_relaxed);
        xfer_copy_bytes[site].fetch_add(bytes, std::memory_order_relaxed);
        uint64_t cur = xfer_copy_max[site].load(std::memory_order_relaxed);
        while (bytes > cur &&
               !xfer_copy_max[site].compare_exchange_weak(cur, bytes, std::memory_order_relaxed)) {
        }
    }

    std::atomic<uint32_t> live_readback_waiters{0};

    struct Snapshot {
        uint64_t cp_active_ticks{};
        uint64_t cp_sleep_ticks{};
        uint64_t cp_sleep_rb_ticks{};
        uint64_t cp_volabel_cnt{};
        uint64_t cp_volabel_ticks{};
        uint64_t cp_wait_cnt{};
        uint64_t cp_wait_ticks{};
        uint64_t cp_poll_spins{};
        uint64_t gnm_idle_cnt{};
        uint64_t gnm_idle_ticks{};
        uint64_t gnm_submit_flips{};
        uint64_t gnm_submit_done{};
        uint64_t dlbuf_off_cnt{};
        uint64_t dlbuf_off_calls{};
        uint64_t dlbuf_off_wr_calls{};
        uint64_t dlbuf_off_rounds{};
        uint64_t dlbuf_off_busy_cnt{};
        uint64_t dlbuf_off_pre_busy_cnt{};
        uint64_t dlbuf_off_pre_busy_ticks{};
        uint64_t dlbuf_off_rec_busy_cnt{};
        uint64_t dlbuf_off_rec_busy_ticks{};
        uint64_t dlbuf_off_unsub_cnt{};
        uint64_t dlbuf_off_send_ticks{};
        uint64_t dlbuf_off_sem_ticks{};
        uint64_t dlbuf_off_fin_ticks{};
        uint64_t dlbuf_off_empty_cnt{};
        uint64_t dlbuf_off_veto_cnt{};
        uint64_t dlbuf_off_retry_cnt{};
        uint64_t dlbuf_off_fail_cnt{};
        uint64_t dlbuf_off_bytes{};
        uint64_t dlbuf_off_wait_ticks{};
        uint64_t dlbuf_async_ok_cnt{};
        uint64_t dlbuf_async_free_cnt{};
        uint64_t dlbuf_async_free_ticks{};
        uint64_t dlbuf_async_wait_cnt{};
        uint64_t dlbuf_async_wait_ticks{};
        uint64_t dlbuf_async_b2_cnt{};
        uint64_t dlbuf_async_b2_sub_ticks{};
        uint64_t dlbuf_async_curr_cnt{};
        uint64_t dlbuf_async_ovf_cnt{};
        uint64_t dlbuf_async_sem_ticks{};
        uint64_t dlbuf_ovlp_cnt{};
        uint64_t dlbuf_disjoint_cnt{};
        uint64_t dlbuf_sync_cnt{};
        uint64_t dlbuf_sync_ticks{};
        uint64_t rb_subpage_ok{};
        uint64_t rb_subpage_cache_hit{};
        uint64_t rb_subpage_fb_ovlp{};
        uint64_t rb_subpage_fb_op{};
        uint64_t rb_subpage_fb_busy{};
        uint64_t rt_flush_barriers{};
        uint64_t rt_flush_endrender{};
        uint64_t rt_flush_eall{};
        uint64_t rt_flush_img_barriers{};
        uint64_t rt_flush_buf_raw{};
        uint64_t rt_flush_buf_war{};
        uint64_t rt_raw_copy{};
        uint64_t rt_raw_comp{};
        uint64_t rt_raw_gfx{};
        uint64_t rt_flush_img_only{};
        uint64_t rt_flush_dma_mem{};
        uint64_t rt_flush_sub_mem{};
        uint64_t rt_db_kept_rw{};
        uint64_t rt_img_transits{};
        uint64_t rt_img_tex{};
        uint64_t rt_img_stor{};
        uint64_t rt_img_rt{};
        uint64_t rt_img_db{};
        uint64_t rt_img_fbl{};
        uint64_t rt_copy_buf{};
        uint64_t rt_fill_buf{};
        uint64_t rt_upload_img{};
        uint64_t rt_download_img{};
        uint64_t fault_disp_cnt{};
        uint64_t tile_cnt{};
        uint64_t detile_cnt{};
        uint64_t dlimg_async_cnt{};
        uint64_t dlimg_async_bytes{};
        uint64_t dlimg_bg_cnt{};
        uint64_t dlimg_bg_ticks{};
        uint64_t desc_push_calls{};
        uint64_t desc_push_unchanged{};
        uint64_t desc_heap_calls{};
        uint64_t desc_heap_descs{};
        uint64_t pres_flips{};
        uint64_t pres_idle_frames{};
        uint64_t pres_getframe_ticks{};
        uint64_t pres_acq_ticks{};
        uint64_t pres_prep_ticks{};
        uint64_t pres_submit_ticks{};
        uint64_t pres_lock_ticks{};
        uint64_t pres_khr_ticks{};
        uint64_t equeue_small_yields{};
        std::array<uint64_t, 5> xfer_copy_cnt{};
        std::array<uint64_t, 5> xfer_copy_bytes{};
        std::array<uint64_t, 5> xfer_copy_max{};
    };

    Snapshot Drain() noexcept {
        auto take = [](std::atomic<uint64_t>& a) noexcept {
            return a.exchange(0, std::memory_order_relaxed);
        };
        return Snapshot{
            .cp_active_ticks = take(cp_active_ticks),
            .cp_sleep_ticks = take(cp_sleep_ticks),
            .cp_sleep_rb_ticks = take(cp_sleep_rb_ticks),
            .cp_volabel_cnt = take(cp_volabel_cnt),
            .cp_volabel_ticks = take(cp_volabel_ticks),
            .cp_wait_cnt = take(cp_wait_cnt),
            .cp_wait_ticks = take(cp_wait_ticks),
            .cp_poll_spins = take(cp_poll_spins),
            .gnm_idle_cnt = take(gnm_idle_cnt),
            .gnm_idle_ticks = take(gnm_idle_ticks),
            .gnm_submit_flips = take(gnm_submit_flips),
            .gnm_submit_done = take(gnm_submit_done),
            .dlbuf_off_cnt = take(dlbuf_off_cnt),
            .dlbuf_off_calls = take(dlbuf_off_calls),
            .dlbuf_off_wr_calls = take(dlbuf_off_wr_calls),
            .dlbuf_off_rounds = take(dlbuf_off_rounds),
            .dlbuf_off_busy_cnt = take(dlbuf_off_busy_cnt),
            .dlbuf_off_pre_busy_cnt = take(dlbuf_off_pre_busy_cnt),
            .dlbuf_off_pre_busy_ticks = take(dlbuf_off_pre_busy_ticks),
            .dlbuf_off_rec_busy_cnt = take(dlbuf_off_rec_busy_cnt),
            .dlbuf_off_rec_busy_ticks = take(dlbuf_off_rec_busy_ticks),
            .dlbuf_off_unsub_cnt = take(dlbuf_off_unsub_cnt),
            .dlbuf_off_send_ticks = take(dlbuf_off_send_ticks),
            .dlbuf_off_sem_ticks = take(dlbuf_off_sem_ticks),
            .dlbuf_off_fin_ticks = take(dlbuf_off_fin_ticks),
            .dlbuf_off_empty_cnt = take(dlbuf_off_empty_cnt),
            .dlbuf_off_veto_cnt = take(dlbuf_off_veto_cnt),
            .dlbuf_off_retry_cnt = take(dlbuf_off_retry_cnt),
            .dlbuf_off_fail_cnt = take(dlbuf_off_fail_cnt),
            .dlbuf_off_bytes = take(dlbuf_off_bytes),
            .dlbuf_off_wait_ticks = take(dlbuf_off_wait_ticks),
            .dlbuf_async_ok_cnt = take(dlbuf_async_ok_cnt),
            .dlbuf_async_free_cnt = take(dlbuf_async_free_cnt),
            .dlbuf_async_free_ticks = take(dlbuf_async_free_ticks),
            .dlbuf_async_wait_cnt = take(dlbuf_async_wait_cnt),
            .dlbuf_async_wait_ticks = take(dlbuf_async_wait_ticks),
            .dlbuf_async_b2_cnt = take(dlbuf_async_b2_cnt),
            .dlbuf_async_b2_sub_ticks = take(dlbuf_async_b2_sub_ticks),
            .dlbuf_async_curr_cnt = take(dlbuf_async_curr_cnt),
            .dlbuf_async_ovf_cnt = take(dlbuf_async_ovf_cnt),
            .dlbuf_async_sem_ticks = take(dlbuf_async_sem_ticks),
            .dlbuf_ovlp_cnt = take(dlbuf_ovlp_cnt),
            .dlbuf_disjoint_cnt = take(dlbuf_disjoint_cnt),
            .dlbuf_sync_cnt = take(dlbuf_sync_cnt),
            .dlbuf_sync_ticks = take(dlbuf_sync_ticks),
            .rb_subpage_ok = take(rb_subpage_ok),
            .rb_subpage_cache_hit = take(rb_subpage_cache_hit),
            .rb_subpage_fb_ovlp = take(rb_subpage_fb_ovlp),
            .rb_subpage_fb_op = take(rb_subpage_fb_op),
            .rb_subpage_fb_busy = take(rb_subpage_fb_busy),
            .rt_flush_barriers = take(rt_flush_barriers),
            .rt_flush_endrender = take(rt_flush_endrender),
            .rt_flush_eall = take(rt_flush_eall),
            .rt_flush_img_barriers = take(rt_flush_img_barriers),
            .rt_flush_buf_raw = take(rt_flush_buf_raw),
            .rt_flush_buf_war = take(rt_flush_buf_war),
            .rt_raw_copy = take(rt_raw_copy),
            .rt_raw_comp = take(rt_raw_comp),
            .rt_raw_gfx = take(rt_raw_gfx),
            .rt_flush_img_only = take(rt_flush_img_only),
            .rt_flush_dma_mem = take(rt_flush_dma_mem),
            .rt_flush_sub_mem = take(rt_flush_sub_mem),
            .rt_db_kept_rw = take(rt_db_kept_rw),
            .rt_img_transits = take(rt_img_transits),
            .rt_img_tex = take(rt_img_tex),
            .rt_img_stor = take(rt_img_stor),
            .rt_img_rt = take(rt_img_rt),
            .rt_img_db = take(rt_img_db),
            .rt_img_fbl = take(rt_img_fbl),
            .rt_copy_buf = take(rt_copy_buf),
            .rt_fill_buf = take(rt_fill_buf),
            .rt_upload_img = take(rt_upload_img),
            .rt_download_img = take(rt_download_img),
            .fault_disp_cnt = take(fault_disp_cnt),
            .tile_cnt = take(tile_cnt),
            .detile_cnt = take(detile_cnt),
            .dlimg_async_cnt = take(dlimg_async_cnt),
            .dlimg_async_bytes = take(dlimg_async_bytes),
            .dlimg_bg_cnt = take(dlimg_bg_cnt),
            .dlimg_bg_ticks = take(dlimg_bg_ticks),
            .desc_push_calls = take(desc_push_calls),
            .desc_push_unchanged = take(desc_push_unchanged),
            .desc_heap_calls = take(desc_heap_calls),
            .desc_heap_descs = take(desc_heap_descs),
            .pres_flips = take(pres_flips),
            .pres_idle_frames = take(pres_idle_frames),
            .pres_getframe_ticks = take(pres_getframe_ticks),
            .pres_acq_ticks = take(pres_acq_ticks),
            .pres_prep_ticks = take(pres_prep_ticks),
            .pres_submit_ticks = take(pres_submit_ticks),
            .pres_lock_ticks = take(pres_lock_ticks),
            .pres_khr_ticks = take(pres_khr_ticks),
            .equeue_small_yields = take(equeue_small_yields),
            .xfer_copy_cnt =
                {
                    take(xfer_copy_cnt[0]),
                    take(xfer_copy_cnt[1]),
                    take(xfer_copy_cnt[2]),
                    take(xfer_copy_cnt[3]),
                    take(xfer_copy_cnt[4]),
                },
            .xfer_copy_bytes =
                {
                    take(xfer_copy_bytes[0]),
                    take(xfer_copy_bytes[1]),
                    take(xfer_copy_bytes[2]),
                    take(xfer_copy_bytes[3]),
                    take(xfer_copy_bytes[4]),
                },
            .xfer_copy_max =
                {
                    take(xfer_copy_max[0]),
                    take(xfer_copy_max[1]),
                    take(xfer_copy_max[2]),
                    take(xfer_copy_max[3]),
                    take(xfer_copy_max[4]),
                },
        };
    }
};

/// Single-frame CPU breakdown for the GPU command processor thread (sampled 1 frame per window).
struct CpFrameProfile {
    bool valid{false};
    uint64_t draws{0};
    uint64_t dispatches{0};
    uint64_t frame_wall_ticks{0};
    uint64_t pop_ops_ticks{0};
    uint64_t filter_pipe_ticks{0};
    uint64_t prep_rt_ticks{0};
    uint64_t bind_buf_ticks{0};
    uint64_t bind_tex_ticks{0};
    uint64_t vtx_idx_ticks{0};
    uint64_t barriers_ticks{0};
    uint64_t desc_ticks{0};
    uint64_t dyn_draw_ticks{0};
    uint64_t comp_ticks{0};
    uint64_t copy_fill_ticks{0};

    // bbuf + vtx sub-breakdown (populated only during the 1 profiled frame)
    uint32_t bbuf_calls{0};
    uint32_t bbuf_slots{0};
    uint32_t bbuf_special{0};
    uint32_t bbuf_vsharp{0};
    uint32_t bbuf_written{0};
    uint64_t bbuf_clamp_ticks{0};
    uint64_t bbuf_obtain_ticks{0};
    uint64_t bbuf_acc_ticks{0};

    uint32_t obt_lane_cnt{0};
    uint64_t obt_lane_bytes{0};
    uint64_t obt_lane_ticks{0};
    uint32_t obt_inl_cnt{0};
    uint64_t obt_inl_bytes{0};
    uint64_t obt_inl_ticks{0};
    uint32_t obt_arena_cnt{0};
    uint32_t obt_arena_hit{0};
    uint32_t obt_arena_clean{0};
    uint32_t obt_cln_wr{0};
    uint32_t obt_cln_small{0};
    uint32_t obt_cln_tex{0};
    uint32_t obt_cln_big{0};
    uint32_t obt_cln_cold{0};
    uint32_t obt_arena_sync_cnt{0};
    uint64_t obt_arena_sync_bytes{0};
    uint64_t obt_arena_ticks{0};

    // Detailed CP-Cache breakdown (1 profiled frame per 300)
    uint64_t sleep_ticks{0};
    uint64_t view_ticks{0};
    uint64_t res_wrap_ticks{0};
    uint64_t reset_ticks{0};
    uint64_t flush_ticks{0};
    uint64_t bbuf_pre_ticks{0};
    uint64_t bbuf_res_ticks{0};
    uint32_t bbuf_pre_cnt{0};
    uint32_t bbuf_res_cnt{0};
    uint32_t bbuf_vsh_stage_cnt{0};
    uint32_t bbuf_vsh_stage_hit{0};
    uint32_t bbuf_vsh_256_hit{0};

    uint32_t pre_vsh_cnt{0};
    uint64_t pre_vsh_bytes{0};
    uint32_t pre_vsh_cln_cnt{0};
    uint64_t pre_vsh_cln_bytes{0};
    uint32_t pre_vsh_rep_cnt{0};
    uint64_t pre_vsh_rep_bytes{0};

    uint32_t pre_vtx_cnt{0};
    uint64_t pre_vtx_bytes{0};
    uint32_t pre_vtx_cln_cnt{0};
    uint64_t pre_vtx_cln_bytes{0};
    uint32_t pre_vtx_rep_cnt{0};
    uint64_t pre_vtx_rep_bytes{0};

    uint32_t pre_idx_cnt{0};
    uint64_t pre_idx_bytes{0};
    uint32_t pre_idx_cln_cnt{0};
    uint64_t pre_idx_cln_bytes{0};
    uint32_t pre_idx_rep_cnt{0};
    uint64_t pre_idx_rep_bytes{0};
};

enum class RefreshSite : uint8_t {
    Tex = 0,
    Stor = 1,
    RT = 2,
    DB = 3,
    Other = 4,
};

/// Single-frame UploadImage breakdown (sampled 1 frame per window alongside GPU_PROF).
struct UpimgFrameProfile {
    struct TopItem {
        uint64_t addr{0};
        uint64_t writer_hash{0};
        uint32_t size{0};
        uint32_t write_size{0};
        uint32_t count{0};
        uint16_t w{0};
        uint16_t h{0};
        uint8_t cause{0};       // 0=new, 1=cpu, 2=gpu, 3=maybe
        uint8_t site{0};        // RefreshSite
        uint8_t writer_kind{0}; // 0=none, 1=cs, 2=gfx, 3=copybuf
        uint16_t vk_fmt{0};
        uint16_t layers{0};
        uint8_t img_type{0};
        uint8_t levels{0};
        uint8_t base_level{0};
        uint8_t tiled{0};
        uint8_t gmod{0};
        uint8_t gpubuf{0};
    };
    bool valid{false};
    uint32_t count{0};
    uint64_t total_bytes{0};
    uint32_t cause_cnt[4]{};
    uint64_t cause_bytes[4]{};
    uint32_t use_cnt[4]{};
    uint32_t site_cnt[5]{};
    uint32_t gmod_cnt{0};
    uint32_t tiled_cnt{0};
    uint32_t gpubuf_cnt{0};
    uint32_t images_created{0};
    uint32_t images_freed{0};
    uint32_t inv_gpu_hits{0};
    uint32_t inv_cpu_hits{0};
    TopItem top[6]{};
};

inline PerfStats g_perf_stats;

} // namespace VideoCore
