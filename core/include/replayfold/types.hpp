/**
 * @file types.hpp
 * @brief Core vocabulary types, semantic failure identity, resource limits, and exit-code mappings.
 *
 * Value types are self-contained and thread-safe for concurrent reads; functions are stateless
 * and perform no global locking.
 */
#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace replayfold {

using EventId = std::uint64_t;
using VirtualTick = std::uint64_t;
using CommandId = std::int64_t;
using ReservationId = std::int64_t;

inline constexpr std::string_view kToolVersion = "0.1.0";
inline constexpr std::uint32_t kTraceSchemaVersion = 1U;
inline constexpr std::uint32_t kReportSchemaVersion = 1U;
inline constexpr std::uint32_t kVerificationSchemaVersion = 1U;

enum class Model : std::uint8_t {
  kRetry,
  kDispatch,
};

enum class Policy : std::uint8_t {
  kFaulty,
  kFixed,
};

enum class Verdict : std::uint8_t {
  kClean,
  kTargetReproduced,
  kDifferentFailure,
  kInvalidHistory,
  kMalformedInput,
  kResourceExhaustion,
  kInternalError,
  kBudgetExhausted,
  kCancelled,
};

struct ClaimPair {
  std::string actor;
  ReservationId reservation_id = 0;

  auto operator<=>(const ClaimPair&) const = default;
};

/**
 * @brief Semantic identity of the first invariant violation.
 *
 * Deliberately excludes incidental fields such as position, tick, wall time,
 * display index, and `stale_release_event_id` so reducers match the exact fault.
 */
struct FailureKey {
  Model model = Model::kRetry;
  std::string invariant;
  EventId trigger_event_id = 0;
  std::string actor;              // Case A (retry)
  CommandId command_id = 0;       // Case A (retry)
  std::string bay;                // Case B (dispatch)
  std::vector<ClaimPair> claims;  // Case B (dispatch), canonically sorted

  bool operator==(const FailureKey&) const = default;
};

struct Diagnostic {
  std::string code;
  std::string message;
  std::size_t line = 0;
  std::size_t col = 0;
  EventId event_id = 0;
};

/** @brief Default parser and simulation bounds for JSONL v1 traces. */
struct Limits {
  std::size_t max_file_bytes = 64ULL * 1024ULL * 1024ULL;
  std::size_t max_line_bytes = 16ULL * 1024ULL;
  std::size_t max_nesting_depth = 16U;
  std::size_t max_object_keys = 32U;
  std::size_t max_string_bytes = 256U;
  std::size_t max_events = 100000U;
  std::size_t max_actors = 4096U;
  std::size_t max_bays = 4096U;
  std::size_t default_queue_limit = 4096U;
  std::size_t max_queue_limit = 4096U;
};

std::string_view ToString(Model model) noexcept;
std::optional<Model> ParseModel(std::string_view text) noexcept;

std::string_view ToString(Policy policy) noexcept;
std::optional<Policy> ParsePolicy(std::string_view text) noexcept;

std::string_view ToString(Verdict verdict) noexcept;
std::optional<Verdict> ParseVerdict(std::string_view text) noexcept;

/** @brief Maps a replay `Verdict` to its CLI exit code (noexcept). */
int ReplayExitCode(Verdict verdict) noexcept;
/** @brief Maps a reduction `Verdict` to its CLI exit code (noexcept). */
int ReduceExitCode(Verdict verdict) noexcept;

/** @brief Escapes UTF-8 bytes as RFC 8259 JSON string content (without surrounding quotes). */
std::string JsonEscapeString(std::string_view text);
/** @brief Serializes a `FailureKey` into canonical JSON (throws only on allocation failure). */
std::string FailureKeyToJson(const FailureKey& key);

}  // namespace replayfold
