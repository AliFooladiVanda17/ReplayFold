#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace replayfold::cpg_detail {

inline constexpr std::uint32_t kCrc32cPolyReflected = 0x82F63B78U;
inline constexpr std::uint32_t kCrc32cInit = 0xFFFFFFFFU;
inline constexpr std::uint32_t kCrc32cXorOut = 0xFFFFFFFFU;

constexpr std::array<std::array<std::uint32_t, 256U>, 8U> BuildCrc32cSliceTables() noexcept {
  std::array<std::array<std::uint32_t, 256U>, 8U> tables{};
  for (std::uint32_t i = 0U; i < 256U; ++i) {
    std::uint32_t c = i;
    for (int bit = 0; bit < 8; ++bit) {
      if ((c & 1U) != 0U) {
        c = (c >> 1U) ^ kCrc32cPolyReflected;
      } else {
        c >>= 1U;
      }
    }
    tables[0][i] = c;
  }
  for (std::size_t t = 1U; t < 8U; ++t) {
    for (std::uint32_t i = 0U; i < 256U; ++i) {
      const std::uint32_t prev = tables[t - 1U][i];
      tables[t][i] = (prev >> 8U) ^ tables[0][prev & 0xFFU];
    }
  }
  return tables;
}

inline constexpr std::array<std::array<std::uint32_t, 256U>, 8U> kCrc32cTables =
    BuildCrc32cSliceTables();

constexpr std::uint32_t ReadLeU32NoAlias(const std::uint8_t* ptr) noexcept {
  return static_cast<std::uint32_t>(ptr[0]) | (static_cast<std::uint32_t>(ptr[1]) << 8U) |
         (static_cast<std::uint32_t>(ptr[2]) << 16U) | (static_cast<std::uint32_t>(ptr[3]) << 24U);
}

// Pure portable ISO C++20 constexpr slice-by-8 Castagnoli CRC32C.
// Reads little-endian 32-bit words strictly via byte shifts (zero unaligned casts).
constexpr std::uint32_t Crc32cUpdateConstexpr(std::uint32_t crc,
                                              std::span<const std::uint8_t> data) noexcept {
  std::uint32_t state = crc ^ kCrc32cXorOut;
  const std::size_t size = data.size();
  const std::size_t full_chunks = size / 8U;
  const std::uint8_t* const base = data.data();

  for (std::size_t i = 0U; i < full_chunks; ++i) {
    const std::uint8_t* ptr = base + (i * 8U);
    const std::uint32_t lo = ReadLeU32NoAlias(ptr) ^ state;
    const std::uint32_t hi = ReadLeU32NoAlias(ptr + 4U);
    state = kCrc32cTables[7][lo & 0xFFU] ^ kCrc32cTables[6][(lo >> 8U) & 0xFFU] ^
            kCrc32cTables[5][(lo >> 16U) & 0xFFU] ^ kCrc32cTables[4][(lo >> 24U) & 0xFFU] ^
            kCrc32cTables[3][hi & 0xFFU] ^ kCrc32cTables[2][(hi >> 8U) & 0xFFU] ^
            kCrc32cTables[1][(hi >> 16U) & 0xFFU] ^ kCrc32cTables[0][(hi >> 24U) & 0xFFU];
  }

  const std::size_t tail_start = full_chunks * 8U;
  const std::size_t tail_len = size - tail_start;
  for (std::size_t i = 0U; i < tail_len; ++i) {
    const std::uint8_t byte = base[tail_start + i];
    state = (state >> 8U) ^ kCrc32cTables[0][(state ^ byte) & 0xFFU];
  }

  return state ^ kCrc32cXorOut;
}

constexpr std::uint32_t Crc32cComputeConstexpr(std::span<const std::uint8_t> data) noexcept {
  return Crc32cUpdateConstexpr(0U, data);
}

}  // namespace replayfold::cpg_detail
