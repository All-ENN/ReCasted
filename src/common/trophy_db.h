// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace rc::trophy {

constexpr int TOTAL_TROPHIES = 47;
constexpr int PLATINUM_ID = 0;

struct TrophyDef {
    uint8_t id;
    char grade;     // 'P', 'G', 'S', 'B'
    bool hidden;    // true if secret trophy
    const char* name;
    const char* desc;
};

// Returns trophy details in the given SCE Language ID (0..22).
// Falls back to English (1) if the requested language or trophy is unavailable.
const TrophyDef* GetTrophy(int sce_language_id, int trophy_id);

// Returns true if all 46 base trophies (IDs 1..46) are unlocked.
bool IsPlatinumDue(const bool unlocked[TOTAL_TROPHIES]);

} // namespace rc::trophy
