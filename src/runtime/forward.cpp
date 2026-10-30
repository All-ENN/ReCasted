#include "forward.h"

#include <cstring>

namespace rcps4::runtime {

namespace {

struct KeyMap {
    const char* ratchet;
    const char* bloodborne;
};

const KeyMap kKeys[] = {
#include "bbkey_table.inc"
};

} // namespace

const char* rcps4_forward_key(const char* nid) {
    if (!nid) {
        return nullptr;
    }
    for (const auto& k : kKeys) {
        if (std::strncmp(k.ratchet, nid, 11) == 0) {
            return k.bloodborne;
        }
    }
    return nullptr;
}

} // namespace rcps4::runtime
