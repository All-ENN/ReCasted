#include "resolve_chain.h"

#include <stdint.h>

#include "forward.h"
#include "rcps4_resolve.h"

// Stock runtimes, compiled verbatim from external/ and linked in.
extern "C" {
uintptr_t runtime_resolve(const char* name, int is_data);
uintptr_t bbgpu_resolve(const char* scoped_nid);
}

extern "C" uintptr_t rcps4_loader_resolve(const char* name, int is_data) {
    using namespace rcps4::runtime;
    // 1. Our delta (COPY bodies, STUBs, PlayGo; ADAPT profile later).
    if (void* ours = rcps4_resolve(name)) {
        return (uintptr_t)ours;
    }
    // 2. Stock bbport tables via the Bloodborne spelling (forward.h).
    //    Covers data imports too (__stack_chk_guard, _Stdout, ...).
    if (const char* key = rcps4_forward_key(name)) {
        if (uintptr_t r = runtime_resolve(key, is_data)) {
            return r;
        }
    }
    // 3. GPU registry matches the NID part as-is (NID = f(name)).
    if (uintptr_t r = bbgpu_resolve(name)) {
        return r;
    }
    return 0;
}
