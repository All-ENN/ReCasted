// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <fmt/format.h>
#include "video_core/veh_tracker.h"

namespace VideoCore {

uintptr_t g_guest_image_base = 0;
uint64_t g_guest_image_size = 0;

VehTracker g_veh_tracker{};
HleCopyTracker g_hle_copy_tracker{};

static void RecordEntry(std::array<VehTracker::Entry, VehTracker::NUM_BUCKETS>& table, uint64_t key) {
    if (!key) {
        return;
    }
    const size_t hash = (key ^ (key >> 12) ^ (key >> 20)) % VehTracker::NUM_BUCKETS;
    for (size_t i = 0; i < VehTracker::NUM_BUCKETS; ++i) {
        const size_t slot = (hash + i) % VehTracker::NUM_BUCKETS;
        uint64_t expected = 0;
        if (table[slot].key.compare_exchange_strong(expected, key, std::memory_order_relaxed) ||
            expected == key) {
            table[slot].count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

void VehTracker::Record(uint64_t addr, uint64_t rip, bool is_write) {
    if (is_write) {
        write_faults.fetch_add(1, std::memory_order_relaxed);
    } else {
        read_faults.fetch_add(1, std::memory_order_relaxed);
    }
    RecordEntry(pages, addr & ~0xfffull);
    if (rip) {
        RecordEntry(rips, rip);
    }
}

VehTracker::Summary VehTracker::Drain() {
    Summary s;
    s.write_faults = write_faults.exchange(0, std::memory_order_relaxed);
    s.read_faults = read_faults.exchange(0, std::memory_order_relaxed);

    for (auto& entry : pages) {
        const uint64_t cnt = entry.count.exchange(0, std::memory_order_relaxed);
        const uint64_t k = entry.key.exchange(0, std::memory_order_relaxed);
        if (cnt > 0 && k != 0) {
            s.top_pages.emplace_back(k, cnt);
        }
    }
    for (auto& entry : rips) {
        const uint64_t cnt = entry.count.exchange(0, std::memory_order_relaxed);
        const uint64_t k = entry.key.exchange(0, std::memory_order_relaxed);
        if (cnt > 0 && k != 0) {
            s.top_rips.emplace_back(k, cnt);
        }
    }

    std::sort(s.top_pages.begin(), s.top_pages.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });
    std::sort(s.top_rips.begin(), s.top_rips.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });

    if (s.top_pages.size() > 3) {
        s.top_pages.resize(3);
    }
    if (s.top_rips.size() > 3) {
        s.top_rips.resize(3);
    }
    return s;
}

std::string FormatGuestRip(uint64_t rip) {
    if (g_guest_image_base && rip >= g_guest_image_base && rip < g_guest_image_base + g_guest_image_size) {
        return fmt::format("g+{:#x}", rip - g_guest_image_base);
    }
    return fmt::format("{:#x}", rip);
}

} // namespace VideoCore
