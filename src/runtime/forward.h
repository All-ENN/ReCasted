#pragma once

// Forwarding into the stock bbport runtime (no bbport changes).
// For Ratchet imports whose symbol bbport implements, the loader calls
// runtime_resolve(rcps4_forward_key(nid), is_data) with the Bloodborne
// spelling from bbkey_table.inc. Returns nullptr when there is no
// Bloodborne spelling (our own tiers handle it).

namespace rcps4::runtime {

const char* rcps4_forward_key(const char* nid);

} // namespace rcps4::runtime
