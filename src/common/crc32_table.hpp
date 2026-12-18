#pragma once

#include <array>
#include <cstdint>

namespace sf {

// The standard CRC-32 table (polynomial 0xEDB88320). Built once at startup so
// the 1 KB table is not stored in the file.
[[nodiscard]] inline std::array<std::uint32_t, 256> MakeCrc32Table() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < table.size(); ++i) {
        std::uint32_t value = i;
        for (int bit = 0; bit < 8; ++bit) {
            value = (value & 1U) != 0 ? (value >> 1U) ^ 0xEDB88320U : value >> 1U;
        }
        table[i] = value;
    }
    return table;
}

inline const std::array<std::uint32_t, 256> kCrc32Table = MakeCrc32Table();

}  // namespace sf
