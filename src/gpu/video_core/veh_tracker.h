// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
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

struct HleCopyTracker {
    std::atomic<uint64_t> count{0};
    std::atomic<uint64_t> isolated_count{0};
    std::atomic<uint64_t> bytes{0};

    void Record(uint32_t size, bool is_isolated) {
        count.fetch_add(1, std::memory_order_relaxed);
        bytes.fetch_add(size, std::memory_order_relaxed);
        if (is_isolated) {
            isolated_count.fetch_add(1, std::memory_order_relaxed);
        }
    }

    struct Summary {
        uint64_t count{0};
        uint64_t isolated_count{0};
        uint64_t bytes{0};
    };

    Summary Drain() {
        return {
            count.exchange(0, std::memory_order_relaxed),
            isolated_count.exchange(0, std::memory_order_relaxed),
            bytes.exchange(0, std::memory_order_relaxed),
        };
    }
};

extern HleCopyTracker g_hle_copy_tracker;

std::string FormatGuestRip(uint64_t rip);

} // namespace VideoCore
