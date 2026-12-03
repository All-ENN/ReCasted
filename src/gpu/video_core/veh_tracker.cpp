// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <fmt/format.h>
#include "video_core/veh_tracker.h"

namespace VideoCore {

uintptr_t g_guest_image_base = 0;
uint64_t g_guest_image_size = 0;

VehTracker g_veh_tracker{};
DlbufTracker g_dlbuf_tracker{};
HleCopyTracker g_hle_copy_tracker{};

void DlbufTracker::Record(uint64_t window, uint64_t wait_ticks, uint32_t size, bool is_write,
                          uint32_t busy_inc, uint32_t veto_inc, uint16_t cp_off, uint16_t cp_sz,
                          uint16_t req_off, uint8_t wr_kind, uint64_t wr_hash, uint64_t wr_addr,
                          uint64_t wr_size) {
    if (!window) {
        return;
    }
    const size_t hash = (window ^ (window >> 12) ^ (window >> 20)) % NUM_BUCKETS;
    for (size_t i = 0; i < NUM_BUCKETS; ++i) {
        const size_t slot = (hash + i) % NUM_BUCKETS;
        uint64_t expected = 0;
        if (entries[slot].window.compare_exchange_strong(expected, window,
                                                         std::memory_order_relaxed) ||
            expected == window) {
            entries[slot].calls.fetch_add(1, std::memory_order_relaxed);
            entries[slot].wait_ticks.fetch_add(wait_ticks, std::memory_order_relaxed);
            if (busy_inc) {
                entries[slot].busy.fetch_add(busy_inc, std::memory_order_relaxed);
            }
            if (veto_inc) {
                entries[slot].veto.fetch_add(veto_inc, std::memory_order_relaxed);
            }
            entries[slot].meta.store((size << 1) | (is_write ? 1u : 0u),
                                     std::memory_order_relaxed);
            if (wr_size || cp_sz) {
                entries[slot].wr_hash.store(wr_hash, std::memory_order_relaxed);
                entries[slot].wr_addr.store(wr_addr, std::memory_order_relaxed);
                entries[slot].wr_size.store(wr_size, std::memory_order_relaxed);
                const uint64_t packed = static_cast<uint64_t>(cp_off) |
                                        (static_cast<uint64_t>(cp_sz) << 16) |
                                        (static_cast<uint64_t>(req_off) << 32) |
                                        (static_cast<uint64_t>(wr_kind) << 48);
                entries[slot].span_pack.store(packed, std::memory_order_relaxed);
            }
            return;
        }
    }
}

std::vector<DlbufTracker::Item> DlbufTracker::Drain() {
    std::vector<Item> items;
    for (auto& e : entries) {
        const uint64_t w = e.window.exchange(0, std::memory_order_relaxed);
        const uint64_t wt = e.wait_ticks.exchange(0, std::memory_order_relaxed);
        const uint32_t c = e.calls.exchange(0, std::memory_order_relaxed);
        const uint32_t b = e.busy.exchange(0, std::memory_order_relaxed);
        const uint32_t v = e.veto.exchange(0, std::memory_order_relaxed);
        const uint32_t m = e.meta.exchange(0, std::memory_order_relaxed);
        const uint64_t wh = e.wr_hash.exchange(0, std::memory_order_relaxed);
        const uint64_t wa = e.wr_addr.exchange(0, std::memory_order_relaxed);
        const uint64_t ws = e.wr_size.exchange(0, std::memory_order_relaxed);
        const uint64_t sp = e.span_pack.exchange(0, std::memory_order_relaxed);
        if (w != 0 && c != 0) {
            items.push_back(Item{
                .window = w,
                .wait_ticks = wt,
                .calls = c,
                .busy = b,
                .veto = v,
                .size = m >> 1,
                .is_write = (m & 1u) != 0,
                .wr_hash = wh,
                .wr_addr = wa,
                .wr_size = ws,
                .cp_off = static_cast<uint16_t>(sp & 0xFFFFu),
                .cp_sz = static_cast<uint16_t>((sp >> 16) & 0xFFFFu),
                .req_off = static_cast<uint16_t>((sp >> 32) & 0xFFFFu),
                .wr_kind = static_cast<uint8_t>((sp >> 48) & 0xFFu),
            });
        }
    }
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        if (a.wait_ticks != b.wait_ticks) {
            return a.wait_ticks > b.wait_ticks;
        }
        return a.calls > b.calls;
    });
    if (items.size() > 4) {
        items.resize(4);
    }
    return items;
}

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
