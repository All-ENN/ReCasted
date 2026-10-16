#include "resolve_adapt.h"

#include <cstring>

#include "playgo.h"
#include "rcps4_resolve.h" // kImports table for NID -> name

namespace rcps4::runtime {

namespace {

// PlayGo is the only implemented ADAPT-family module so far (stateless,
// fully-installed semantics). GnmDriver/VideoOut resolve via stock bbgpu
// (same NIDs) and never reach here; the Ratchet game profile
// (gpu/games/ratchet.cpp) is loader-stage work.
struct Route {
    const char* name;
    void* func;
};

const Route kRoutes[] = {
    {"scePlayGoClose", (void*)&playgo_close},
    {"scePlayGoGetEta", (void*)&playgo_get_eta},
    {"scePlayGoGetProgress", (void*)&playgo_get_progress},
    {"scePlayGoPrefetch", (void*)&playgo_prefetch},
    {"scePlayGoTerminate", (void*)&playgo_terminate},
};

} // namespace

void* resolve_adapt(const char* nid) {
    for (unsigned i = 0; i < kImportCount; ++i) {
        if (std::strcmp(kImports[i].nid, nid) == 0) {
            for (const auto& r : kRoutes) {
                if (std::strcmp(r.name, kImports[i].name) == 0) {
                    return r.func;
                }
            }
            return nullptr;
        }
    }
    return nullptr;
}

} // namespace rcps4::runtime
