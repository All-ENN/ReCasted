#pragma once

// COPY tier: imports taken as-is — host libc/libm shims and trivial variants
// of already-covered APIs. Bodies land here as the tier is implemented.

namespace rcps4::runtime {

void* resolve_copy(const char* nid);

} // namespace rcps4::runtime
