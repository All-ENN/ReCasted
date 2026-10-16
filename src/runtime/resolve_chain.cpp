#include "resolve_chain.h"

#include <stdint.h>

#include "forward.h"
#include "rcps4_resolve.h"
#include "trace_gpu.h"

// Stock runtimes, compiled verbatim from external/ and linked in.
// stdio for the RC_TRACE_RESOLVE log.
#include <cstdio>
#include <cstdlib>
#include <cstring>
extern "C" {
uintptr_t runtime_resolve(const char* name, int is_data);
uintptr_t bbgpu_resolve(const char* scoped_nid);
}

extern "C" uintptr_t rcps4_loader_resolve(const char* name, int is_data) {
    using namespace rcps4::runtime;
    static int trace = -1;
    if (trace < 0) {
        const char* e = getenv("RC_TRACE_RESOLVE");
        trace = (e && e[0] == '1') ? 1 : 0;
    }
    static int trace_gpu = -1;
    if (trace_gpu < 0) {
        const char* e = getenv("RC_TRACE_GPU");
        trace_gpu = (e && e[0] == '1') ? 1 : 0;
    }
    // 1. Our delta (COPY bodies, STUBs, PlayGo; ADAPT profile later).
    if (void* ours = rcps4_resolve(name)) {
        if (trace) {
            fprintf(stderr, "RC resolve %s -> delta %p\n", name, ours);
        }
        return (uintptr_t)ours;
    }
    // 1b. GPU call tracing (env-gated): wraps fall through to the real impl.
    if (trace_gpu) {
        for (unsigned i = 0; i < kImportCount; ++i) {
            if (!std::strcmp(kImports[i].nid, name)) {
                if (void* w = trace_wrap(kImports[i].name)) {
                    return (uintptr_t)w;
                }
                break;
            }
        }
    }
    // 2. Stock bbport tables via the Bloodborne spelling (forward.h).
    //    Covers data imports too (__stack_chk_guard, _Stdout, ...).
    if (const char* key = rcps4_forward_key(name)) {
        if (uintptr_t r = runtime_resolve(key, is_data)) {
            if (trace) {
                fprintf(stderr, "RC resolve %s -> stock %lx\n", name, (unsigned long)r);
            }
            return r;
        }
    }
    // 3. GPU registry matches the NID part as-is (NID = f(name)).
    if (uintptr_t r = bbgpu_resolve(name)) {
        if (trace) {
            fprintf(stderr, "RC resolve %s -> gpu %lx\n", name, (unsigned long)r);
        }
        return r;
    }
    if (trace) {
        fprintf(stderr, "RC resolve %s -> TRAP\n", name);
    }
    return 0;
}
