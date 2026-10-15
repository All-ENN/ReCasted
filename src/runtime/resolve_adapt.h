#pragma once

// ADAPT tier: Ratchet-specific behavior on top of existing pipelines —
// GnmDriver entry points into the PM4 stream, VideoOut modes/gamma/caps,
// Ratchet values for user/saves/content/heaps. No recompiler changes.

namespace rcps4::runtime {

void* resolve_adapt(const char* nid);

} // namespace rcps4::runtime
