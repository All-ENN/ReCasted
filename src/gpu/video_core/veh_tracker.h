// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace VideoCore {

extern uintptr_t g_guest_image_base;
extern uint64_t g_guest_image_size;

struct VehTracker {
    static constexpr size_t NUM_BUCKETS = 64;

    struct Entry {
        std::atomic<uint64_t> key{0};
        std::atomic<uint64_t> count{0};
    };

    std::array<Entry, NUM_BUCKETS> pages{};
    std::array<Entry, NUM_BUCKETS> rips{};
    std::atomic<uint64_t> write_faults{0};
    std::atomic<uint64_t> read_faults{0};

    void Record(uint64_t addr, uint64_t rip, bool is_write);

    struct Summary {
        uint64_t write_faults{0};
        uint64_t read_faults{0};
        std::vector<std::pair<uint64_t, uint64_t>> top_pages;
        std::vector<std::pair<uint64_t, uint64_t>> top_rips;
    };

    Summary Drain();
};

extern VehTracker g_veh_tracker;

struct DlbufTracker {
    static constexpr size_t NUM_BUCKETS = 64;

    struct Entry {
        std::atomic<uint64_t> window{0};
        std::atomic<uint64_t> wait_ticks{0};
        std::atomic<uint32_t> calls{0};
        std::atomic<uint32_t> busy{0};
        std::atomic<uint32_t> veto{0};
        std::atomic<uint32_t> meta{0}; // (size << 1) | is_write
        std::atomic<uint64_t> wr_hash{0};
        std::atomic<uint64_t> wr_addr{0};
        std::atomic<uint64_t> wr_size{0};
        std::atomic<uint64_t> span_pack{0}; // cp_off:16 | cp_sz:16 | req_off:16 | wr_kind:8
    };

    struct Item {
        uint64_t window{0};
        uint64_t wait_ticks{0};
        uint32_t calls{0};
        uint32_t busy{0};
        uint32_t veto{0};
        uint32_t size{0};
        bool is_write{false};
        uint64_t wr_hash{0};
        uint64_t wr_addr{0};
        uint64_t wr_size{0};
        uint16_t cp_off{0};
        uint16_t cp_sz{0};
        uint16_t req_off{0};
        uint8_t wr_kind{0};
    };

    std::array<Entry, NUM_BUCKETS> entries{};

    void Record(uint64_t window, uint64_t wait_ticks, uint32_t size, bool is_write,
                uint32_t busy_inc, uint32_t veto_inc, uint16_t cp_off = 0, uint16_t cp_sz = 0,
                uint16_t req_off = 0, uint8_t wr_kind = 0, uint64_t wr_hash = 0,
                uint64_t wr_addr = 0, uint64_t wr_size = 0);
    std::vector<Item> Drain();
};

extern DlbufTracker g_dlbuf_tracker;

struct HleCopyTracker {
    std::atomic<uint64_t> count{0};
    std::atomic<uint64_t> bytes{0};
    std::atomic<uint64_t> cpu_src{0};
    std::atomic<uint64_t> gpu_src{0};
    std::atomic<uint64_t> pre_src{0};
    std::atomic<uint64_t> dst_gpu{0};
    std::atomic<uint64_t> dst_img{0};
    std::atomic<uint64_t> small_cnt{0};
    std::atomic<uint64_t> cpu_hle{0};
    std::atomic<uint64_t> cpu_hle_fb{0};
    std::array<std::atomic<uint64_t>, 12> small_rej{};
    std::atomic<uint32_t> sm_dx{0};
    std::atomic<uint32_t> sm_dy{0};
    std::atomic<uint32_t> sm_dz{0};
    std::atomic<uint32_t> sm_src_sz{0};
    std::atomic<uint32_t> sm_dst_sz{0};
    std::atomic<uint16_t> sm_nb{0};
    std::atomic<uint16_t> sm_tx{0};
    std::atomic<uint16_t> sm_src_st{0};
    std::atomic<uint16_t> sm_dst_st{0};
    std::atomic<uint8_t> sm_rej{0};
    std::atomic<uint8_t> sm_img{0};
    std::atomic<uint8_t> sm_smp{0};
    std::atomic<uint8_t> sm_fmt{0};
    std::atomic<uint8_t> sm_spc{0};
    std::atomic<uint8_t> sm_src_df{0};
    std::atomic<uint8_t> sm_src_nf{0};
    std::atomic<uint8_t> sm_dst_df{0};
    std::atomic<uint8_t> sm_dst_nf{0};
    std::atomic<uint64_t> smp_src_addr{0};
    std::atomic<uint64_t> smp_dst_addr{0};
    std::atomic<uint32_t> smp_src_sz{0};
    std::atomic<uint32_t> smp_dst_sz{0};
    std::atomic<uint32_t> smp_dx{0};
    std::atomic<uint16_t> smp_nb{0};

    void Record(uint32_t size, bool src_is_gpu, bool src_is_pre, bool dst_is_gpu, bool dst_is_img,
                uint64_t src_addr = 0, uint32_t src_sz = 0, uint64_t dst_addr = 0,
                uint32_t dst_sz = 0, uint32_t dx = 0, uint16_t nb = 0) {
        count.fetch_add(1, std::memory_order_relaxed);
        bytes.fetch_add(size, std::memory_order_relaxed);
        if (src_is_gpu) {
            gpu_src.fetch_add(1, std::memory_order_relaxed);
        } else {
            cpu_src.fetch_add(1, std::memory_order_relaxed);
        }
        if (src_is_pre) {
            pre_src.fetch_add(1, std::memory_order_relaxed);
        }
        if (dst_is_gpu) {
            dst_gpu.fetch_add(1, std::memory_order_relaxed);
        }
        if (dst_is_img) {
            dst_img.fetch_add(1, std::memory_order_relaxed);
        }
        if (size <= 4096) {
            small_cnt.fetch_add(1, std::memory_order_relaxed);
        }
        if (smp_dst_sz.load(std::memory_order_relaxed) == 0 && dst_sz > 0) {
            smp_src_addr.store(src_addr, std::memory_order_relaxed);
            smp_dst_addr.store(dst_addr, std::memory_order_relaxed);
            smp_src_sz.store(src_sz, std::memory_order_relaxed);
            smp_dst_sz.store(dst_sz, std::memory_order_relaxed);
            smp_dx.store(dx, std::memory_order_relaxed);
            smp_nb.store(nb, std::memory_order_relaxed);
        }
    }

    void RecordCpuHle(bool took_cpu) {
        if (took_cpu) {
            cpu_hle.fetch_add(1, std::memory_order_relaxed);
        } else {
            cpu_hle_fb.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void RecordSmallReject(uint8_t rej, uint16_t nb, uint8_t img, uint8_t smp, uint8_t fmt,
                           uint8_t spc, uint32_t dx, uint32_t dy, uint32_t dz, uint16_t tx,
                           uint32_t src_sz, uint32_t dst_sz, uint16_t src_st, uint16_t dst_st,
                           uint8_t src_df, uint8_t src_nf, uint8_t dst_df, uint8_t dst_nf) {
        if (rej < small_rej.size()) {
            small_rej[rej].fetch_add(1, std::memory_order_relaxed);
        }
        if (sm_nb.load(std::memory_order_relaxed) == 0 && nb > 0) {
            sm_rej.store(rej, std::memory_order_relaxed);
            sm_img.store(img, std::memory_order_relaxed);
            sm_smp.store(smp, std::memory_order_relaxed);
            sm_fmt.store(fmt, std::memory_order_relaxed);
            sm_spc.store(spc, std::memory_order_relaxed);
            sm_dx.store(dx, std::memory_order_relaxed);
            sm_dy.store(dy, std::memory_order_relaxed);
            sm_dz.store(dz, std::memory_order_relaxed);
            sm_tx.store(tx, std::memory_order_relaxed);
            sm_src_sz.store(src_sz, std::memory_order_relaxed);
            sm_dst_sz.store(dst_sz, std::memory_order_relaxed);
            sm_src_st.store(src_st, std::memory_order_relaxed);
            sm_dst_st.store(dst_st, std::memory_order_relaxed);
            sm_src_df.store(src_df, std::memory_order_relaxed);
            sm_src_nf.store(src_nf, std::memory_order_relaxed);
            sm_dst_df.store(dst_df, std::memory_order_relaxed);
            sm_dst_nf.store(dst_nf, std::memory_order_relaxed);
            sm_nb.store(nb, std::memory_order_relaxed);
        }
    }

    struct Summary {
        uint64_t count{0};
        uint64_t bytes{0};
        uint64_t cpu_src{0};
        uint64_t gpu_src{0};
        uint64_t pre_src{0};
        uint64_t dst_gpu{0};
        uint64_t dst_img{0};
        uint64_t small_cnt{0};
        uint64_t cpu_hle{0};
        uint64_t cpu_hle_fb{0};
        std::array<uint64_t, 12> small_rej{};
        uint32_t sm_dx{0};
        uint32_t sm_dy{0};
        uint32_t sm_dz{0};
        uint32_t sm_src_sz{0};
        uint32_t sm_dst_sz{0};
        uint16_t sm_nb{0};
        uint16_t sm_tx{0};
        uint16_t sm_src_st{0};
        uint16_t sm_dst_st{0};
        uint8_t sm_rej{0};
        uint8_t sm_img{0};
        uint8_t sm_smp{0};
        uint8_t sm_fmt{0};
        uint8_t sm_spc{0};
        uint8_t sm_src_df{0};
        uint8_t sm_src_nf{0};
        uint8_t sm_dst_df{0};
        uint8_t sm_dst_nf{0};
        uint64_t smp_src_addr{0};
        uint64_t smp_dst_addr{0};
        uint32_t smp_src_sz{0};
        uint32_t smp_dst_sz{0};
        uint32_t smp_dx{0};
        uint16_t smp_nb{0};
    };

    Summary Drain() {
        Summary s{};
        s.count = count.exchange(0, std::memory_order_relaxed);
        s.bytes = bytes.exchange(0, std::memory_order_relaxed);
        s.cpu_src = cpu_src.exchange(0, std::memory_order_relaxed);
        s.gpu_src = gpu_src.exchange(0, std::memory_order_relaxed);
        s.pre_src = pre_src.exchange(0, std::memory_order_relaxed);
        s.dst_gpu = dst_gpu.exchange(0, std::memory_order_relaxed);
        s.dst_img = dst_img.exchange(0, std::memory_order_relaxed);
        s.small_cnt = small_cnt.exchange(0, std::memory_order_relaxed);
        s.cpu_hle = cpu_hle.exchange(0, std::memory_order_relaxed);
        s.cpu_hle_fb = cpu_hle_fb.exchange(0, std::memory_order_relaxed);
        for (size_t i = 0; i < small_rej.size(); ++i) {
            s.small_rej[i] = small_rej[i].exchange(0, std::memory_order_relaxed);
        }
        s.sm_dx = sm_dx.exchange(0, std::memory_order_relaxed);
        s.sm_dy = sm_dy.exchange(0, std::memory_order_relaxed);
        s.sm_dz = sm_dz.exchange(0, std::memory_order_relaxed);
        s.sm_src_sz = sm_src_sz.exchange(0, std::memory_order_relaxed);
        s.sm_dst_sz = sm_dst_sz.exchange(0, std::memory_order_relaxed);
        s.sm_nb = sm_nb.exchange(0, std::memory_order_relaxed);
        s.sm_tx = sm_tx.exchange(0, std::memory_order_relaxed);
        s.sm_src_st = sm_src_st.exchange(0, std::memory_order_relaxed);
        s.sm_dst_st = sm_dst_st.exchange(0, std::memory_order_relaxed);
        s.sm_rej = sm_rej.exchange(0, std::memory_order_relaxed);
        s.sm_img = sm_img.exchange(0, std::memory_order_relaxed);
        s.sm_smp = sm_smp.exchange(0, std::memory_order_relaxed);
        s.sm_fmt = sm_fmt.exchange(0, std::memory_order_relaxed);
        s.sm_spc = sm_spc.exchange(0, std::memory_order_relaxed);
        s.sm_src_df = sm_src_df.exchange(0, std::memory_order_relaxed);
        s.sm_src_nf = sm_src_nf.exchange(0, std::memory_order_relaxed);
        s.sm_dst_df = sm_dst_df.exchange(0, std::memory_order_relaxed);
        s.sm_dst_nf = sm_dst_nf.exchange(0, std::memory_order_relaxed);
        s.smp_src_addr = smp_src_addr.exchange(0, std::memory_order_relaxed);
        s.smp_dst_addr = smp_dst_addr.exchange(0, std::memory_order_relaxed);
        s.smp_src_sz = smp_src_sz.exchange(0, std::memory_order_relaxed);
        s.smp_dst_sz = smp_dst_sz.exchange(0, std::memory_order_relaxed);
        s.smp_dx = smp_dx.exchange(0, std::memory_order_relaxed);
        s.smp_nb = smp_nb.exchange(0, std::memory_order_relaxed);
        return s;
    }
};

extern HleCopyTracker g_hle_copy_tracker;

std::string FormatGuestRip(uint64_t rip);

} // namespace VideoCore
