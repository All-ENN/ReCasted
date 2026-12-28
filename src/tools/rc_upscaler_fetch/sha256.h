// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace rc::fetch {

class Sha256 {
public:
    Sha256();
    void Update(const uint8_t* data, size_t len);
    std::array<uint8_t, 32> Finalize();
    std::string FinalizeHex();

    static std::string DigestHex(const uint8_t* data, size_t len);
    static std::array<uint8_t, 32> Digest(const uint8_t* data, size_t len);
    static std::string ToHex(const std::array<uint8_t, 32>& digest);

private:
    void Transform(const uint8_t block[64]);
    std::array<uint32_t, 8> state_{};
    std::array<uint8_t, 64> buffer_{};
    uint64_t bit_len_{0};
    size_t buf_len_{0};
};

uint32_t Crc32(const uint8_t* data, size_t len);

} // namespace rc::fetch
