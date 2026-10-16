#pragma once

// Forwarding into the stock bbport runtime (no bbport changes).
// Two mechanisms, both zero-touch:
//  1. runtime_* tables key off the FULL string via runtime_symbol(), which only
//     knows Bloodborne spellings: the loader calls runtime_resolve(
//     rcps4_forward_key(nid), is_data) with the Bloodborne key from bbkey_table.inc.
//  2. bbgpu_resolve() matches only the NID part (NID = f(name), game-independent):
//     Forward-verdict NIDs missing from bbkey_table.inc pass through AS-IS.
// Returns nullptr when there is no Bloodborne spelling (mechanism 2 applies,
// or our own tiers handle it).

namespace rcps4::runtime {

const char* rcps4_forward_key(const char* nid);

} // namespace rcps4::runtime
