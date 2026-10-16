#include "rcps4_resolve.h"

#include <cstring>

namespace rcps4::runtime {

namespace {

// Linear scan is fine for 574 entries at load time; the loader caches results.
const ImportEntry* find(const char* nid) {
    for (unsigned i = 0; i < kImportCount; ++i) {
        if (std::strcmp(kImports[i].nid, nid) == 0) {
            return &kImports[i];
        }
    }
    return nullptr;
}

} // namespace

void* rcps4_resolve(const char* nid) {
    const ImportEntry* e = find(nid);
    if (!e) {
        return nullptr;
    }
    switch (e->verdict) {
    case Verdict::Copy:
        return resolve_copy(nid);
    case Verdict::Stub:
        return resolve_stub(nid);
    case Verdict::Adapt:
    case Verdict::Research:
        return resolve_adapt(nid);
    case Verdict::Pending:
        return nullptr; // deliberate trap (names the caller if it fires)
    case Verdict::Forward:
        return nullptr; // loader forwards via rcps4_forward_key() + stock runtime_resolve()
    }
    return nullptr;
}

} // namespace rcps4::runtime
