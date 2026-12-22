#include "crc32c.hpp"

#include "replayfold/cpg_format.hpp"

#include <array>
#include <cstdint>
#include <span>

namespace replayfold {
namespace {

constexpr std::array<std::uint8_t, 0U> kEmptyVector{};
constexpr std::array<std::uint8_t, 9U> kStandardVector = {'1', '2', '3', '4', '5',
                                                          '6', '7', '8', '9'};

static_assert(cpg_detail::Crc32cComputeConstexpr(kEmptyVector) == 0x00000000U,
              "CRC32C empty check vector mismatch");
static_assert(cpg_detail::Crc32cComputeConstexpr(kStandardVector) == 0xE3069283U,
              "CRC32C standard check vector mismatch");
static_assert(cpg_detail::Crc32cUpdateConstexpr(
                  cpg_detail::Crc32cUpdateConstexpr(
                      0U, std::span<const std::uint8_t>(kStandardVector).subspan(0U, 4U)),
                  std::span<const std::uint8_t>(kStandardVector).subspan(4U)) == 0xE3069283U,
              "CRC32C incremental update mismatch");

}  // namespace

std::uint32_t CpgUpdateCrc32c(std::uint32_t crc, std::span<const std::uint8_t> data) noexcept {
  return cpg_detail::Crc32cUpdateConstexpr(crc, data);
}

std::uint32_t CpgComputeCrc32c(std::span<const std::uint8_t> data) noexcept {
  return cpg_detail::Crc32cComputeConstexpr(data);
}

}  // namespace replayfold
