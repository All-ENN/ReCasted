#include "rcps4_resolve.h"

#include <cstring>

namespace rcps4::runtime {

// Matches 11-char NID hash directly (ignoring per-ELF module suffixes after '#').
const ImportEntry* find_import(const char* nid) {
    if (!nid) {
        return nullptr;
    }
    for (unsigned i = 0; i < kImportCount; ++i) {
        if (std::strncmp(kImports[i].nid, nid, 11) == 0) {
            return &kImports[i];
        }
    }
    return nullptr;
}

void* rcps4_resolve(const char* nid) {
    const ImportEntry* e = find_import(nid);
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
