// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "common/types.h"

namespace Core {
class MemoryManager;
}

namespace VideoCore {

class BufferCache;

/// Attempts to service a guest read fault on a ReadbackWatch page strictly outside any
/// GPU-modified 64-byte cache lines by decoding the pure-load instruction with Zydis and
/// reading from the physical backing alias without unprotecting the page.
bool TryEmulateDisjointRead(void* context, VAddr fault_addr, BufferCache& buffer_cache,
                            Core::MemoryManager& memory, bool perf_log) noexcept;

/// Returns and clears a formatted summary of unsupported sub-page read-fault instructions
/// encountered during the current telemetry interval.
std::string DrainSubpageOpPerfSummary();

} // namespace VideoCore
