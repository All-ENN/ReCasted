#include "resolve_copy.h"

namespace rcps4::runtime {

// TODO(§8.6 COPY): route host-libc names (memcpy/strlen/asin/…) and trivial
// variants (scePadClose, sceUserServiceGetUserName, …) here.
void* resolve_copy(const char* nid) {
    (void)nid;
    return nullptr;
}

} // namespace rcps4::runtime
