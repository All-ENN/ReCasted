// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstddef>
#include <span>

namespace rc::resources {

std::span<const unsigned char> Get_platinum_png();
std::span<const unsigned char> Get_gold_png();
std::span<const unsigned char> Get_silver_png();
std::span<const unsigned char> Get_bronze_png();
std::span<const unsigned char> Get_trophy_wav();
} // namespace rc::resources
