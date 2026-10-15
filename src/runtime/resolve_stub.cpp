#include "resolve_stub.h"

namespace rcps4::runtime {

// TODO(§8.6 STUB): NpToolkit ctors/allocators, socket failures, signed-out
// Np*/Tus/WebApi, dialog auto-OK. See ShadPS4 HLE for reference semantics,
// but verify each — some upstream stubs are known-crooked.
void* resolve_stub(const char* nid) {
    (void)nid;
    return nullptr;
}

} // namespace rcps4::runtime
