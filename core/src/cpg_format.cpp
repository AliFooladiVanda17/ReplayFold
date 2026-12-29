#include "replayfold/cpg_format.hpp"

#include "json_strict.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#endif

namespace replayfold {
namespace {

constexpr std::size_t kSkipBufferBytes = 64U * 1024U;
constexpr std::size_t kStreamReadSliceBytes = 64U * 1024U;
constexpr std::uint16_t kKnownChunkFlagsMask = kRftbChunkFlagOptional;

std::string PathToUtf8(const std::filesystem::path& path) {
  const std::u8string u8 = path.u8string();
  return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

bool CheckedAddSize(std::size_t a, std::size_t b, std::size_t& out) noexcept {
  if (b > std::numeric_limits<std::size_t>::max() - a) {
    return false;
  }
  out = a + b;
  return true;
}

bool CheckedAddU64(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
  if (b > std::numeric_limits<std::uint64_t>::max() - a) {
    return false;
  }
  out = a + b;
  return true;
}

Verdict SetError(Verdict verdict, Diagnostic& error, std::string code, std::string message,
                 EventId event_id = 0U) {
  error = Diagnostic{std::move(code), std::move(message), 0U, 0U, event_id};
  return verdict;
}

void WriteLe16(std::uint8_t* dst, std::uint16_t value) noexcept {
  dst[0] = static_cast<std::uint8_t>(value & 0xFFU);
  dst[1] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
}

void WriteLe32(std::uint8_t* dst, std::uint32_t value) noexcept {
  dst[0] = static_cast<std::uint8_t>(value & 0xFFU);
  dst[1] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
  dst[2] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
  dst[3] = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
}

void WriteLe64(std::uint8_t* dst, std::uint64_t value) noexcept {
  dst[0] = static_cast<std::uint8_t>(value & 0xFFULL);
  dst[1] = static_cast<std::uint8_t>((value >> 8U) & 0xFFULL);
  dst[2] = static_cast<std::uint8_t>((value >> 16U) & 0xFFULL);
  dst[3] = static_cast<std::uint8_t>((value >> 24U) & 0xFFULL);
  dst[4] = static_cast<std::uint8_t>((value >> 32U) & 0xFFULL);
  dst[5] = static_cast<std::uint8_t>((value >> 40U) & 0xFFULL);
  dst[6] = static_cast<std::uint8_t>((value >> 48U) & 0xFFULL);
  dst[7] = static_cast<std::uint8_t>((value >> 56U) & 0xFFULL);
}

std::uint16_t ReadLe16(const std::uint8_t* src) noexcept {
  const std::uint32_t lo = static_cast<std::uint32_t>(src[0]);
  const std::uint32_t hi = static_cast<std::uint32_t>(src[1]) << 8U;
  return static_cast<std::uint16_t>(lo | hi);
}

std::uint32_t ReadLe32(const std::uint8_t* src) noexcept {
  return static_cast<std::uint32_t>(src[0]) | (static_cast<std::uint32_t>(src[1]) << 8U) |
         (static_cast<std::uint32_t>(src[2]) << 16U) | (static_cast<std::uint32_t>(src[3]) << 24U);
}

std::uint64_t ReadLe64(const std::uint8_t* src) noexcept {
  return static_cast<std::uint64_t>(src[0]) | (static_cast<std::uint64_t>(src[1]) << 8U) |
         (static_cast<std::uint64_t>(src[2]) << 16U) | (static_cast<std::uint64_t>(src[3]) << 24U) |
         (static_cast<std::uint64_t>(src[4]) << 32U) | (static_cast<std::uint64_t>(src[5]) << 40U) |
         (static_cast<std::uint64_t>(src[6]) << 48U) | (static_cast<std::uint64_t>(src[7]) << 56U);
}

void AppendLe16(std::vector<std::uint8_t>& out, std::uint16_t value) {
  std::array<std::uint8_t, 2U> buf{};
  WriteLe16(buf.data(), value);
  out.insert(out.end(), buf.begin(), buf.end());
}

void AppendLe32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  std::array<std::uint8_t, 4U> buf{};
  WriteLe32(buf.data(), value);
  out.insert(out.end(), buf.begin(), buf.end());
}

void AppendLe64(std::vector<std::uint8_t>& out, std::uint64_t value) {
  std::array<std::uint8_t, 8U> buf{};
  WriteLe64(buf.data(), value);
  out.insert(out.end(), buf.begin(), buf.end());
}

bool IsKnownChunkType(std::uint16_t chunk_type) noexcept {
  switch (chunk_type) {
    case static_cast<std::uint16_t>(CpgChunkType::kEvents):
    case static_cast<std::uint16_t>(CpgChunkType::kActorTable):
    case static_cast<std::uint16_t>(CpgChunkType::kMetadata):
    case static_cast<std::uint16_t>(CpgChunkType::kChunkIndex):
    case static_cast<std::uint16_t>(CpgChunkType::kTraceContextTable):
    case static_cast<std::uint16_t>(CpgChunkType::kEofTrailer):
      return true;
    default:
      return false;
  }
}

bool IsValidEventKind(std::uint8_t raw) noexcept {
  return raw >= static_cast<std::uint8_t>(CpgEventKind::kOp) &&
         raw <= static_cast<std::uint8_t>(CpgEventKind::kTrigger);
}

bool IsValidClockTag(std::uint8_t raw) noexcept {
  return raw <= static_cast<std::uint8_t>(ClockTag::kIntervalTreeClock);
}

bool IsValidDropReason(std::uint8_t raw) noexcept {
  return raw >= static_cast<std::uint8_t>(DropReason::kRingFull) &&
         raw <= static_cast<std::uint8_t>(DropReason::kWindowWrapped);
}

bool ValidateUtf8NoControl(std::string_view text, std::string_view field_name, Diagnostic& error) {
  std::size_t err_line = 0U;
  std::size_t err_col = 0U;
  std::string err_msg;
  if (!ValidateUtf8(text, 1U, err_line, err_col, err_msg)) {
    error = Diagnostic{"invalid_utf8", std::string(field_name) + ": " + err_msg, 0U, 0U, 0U};
    return false;
  }
  for (const char ch : text) {
    const auto byte = static_cast<std::uint8_t>(ch);
    if (byte < 0x20U || byte == 0x7FU) {
      error =
          Diagnostic{"control_char_in_text",
                     std::string(field_name) + " must not contain control characters", 0U, 0U, 0U};
      return false;
    }
  }
  return true;
}

Verdict MapClockStatus(ClockStatus status, std::string_view field, EventId event_id,
                       Diagnostic& error) {
  if (status == ClockStatus::kActorLimitExceeded || status == ClockStatus::kItcLimitExceeded) {
    return SetError(Verdict::kResourceExhaustion, error, "clock_limit_exceeded",
                    std::string(field) + ": " + std::string(ToString(status)), event_id);
  }
  return SetError(Verdict::kMalformedInput, error, "invalid_clock_bytes",
                  std::string(field) + ": " + std::string(ToString(status)), event_id);
}

Verdict ValidateGap(const CpgGapMetadata& gap, std::uint64_t seq_in_actor, EventId event_id,
                    Diagnostic& error) {
  if (gap.dropped_count == 0ULL) {
    return SetError(Verdict::kMalformedInput, error, "invalid_gap_metadata",
                    "gap dropped_count must be >= 1", event_id);
  }
  if (gap.first_dropped_seq == 0ULL) {
    return SetError(Verdict::kMalformedInput, error, "invalid_gap_metadata",
                    "gap first_dropped_seq must be >= 1", event_id);
  }
  if (gap.last_dropped_seq < gap.first_dropped_seq) {
    return SetError(Verdict::kMalformedInput, error, "invalid_gap_metadata",
                    "gap last_dropped_seq must be >= first_dropped_seq", event_id);
  }
  if ((gap.last_dropped_seq - gap.first_dropped_seq) != (gap.dropped_count - 1ULL)) {
    return SetError(Verdict::kMalformedInput, error, "invalid_gap_metadata",
                    "gap range does not match dropped_count", event_id);
  }
  if (gap.last_dropped_seq != seq_in_actor) {
    return SetError(Verdict::kMalformedInput, error, "invalid_gap_metadata",
                    "gap last_dropped_seq must equal seq_in_actor", event_id);
  }
  if (!IsValidDropReason(static_cast<std::uint8_t>(gap.drop_reason))) {
    return SetError(Verdict::kMalformedInput, error, "invalid_gap_metadata",
                    "gap drop_reason must be in [1..6]", event_id);
  }
  return Verdict::kClean;
}

Verdict ValidateDeps(EventId event_id, std::span<const EventId> deps, std::size_t max_deps,
                     Diagnostic& error) {
  if (deps.size() > max_deps) {
    return SetError(Verdict::kResourceExhaustion, error, "max_deps_exceeded",
                    "event causal_deps exceeds limits.max_deps", event_id);
  }
  if (deps.size() > static_cast<std::size_t>(std::numeric_limits<std::uint16_t>::max())) {
    return SetError(Verdict::kResourceExhaustion, error, "max_deps_exceeded",
                    "event causal_deps exceeds uint16 wire limit", event_id);
  }
  for (const EventId dep : deps) {
    if (dep == 0ULL) {
      return SetError(Verdict::kMalformedInput, error, "invalid_causal_dep",
                      "causal_deps must not contain event_id 0", event_id);
    }
    if (dep == event_id) {
      return SetError(Verdict::kMalformedInput, error, "self_causal_dep",
                      "event must not depend on itself", event_id);
    }
  }
  if (deps.size() > 1U) {
    std::vector<EventId> sorted(deps.begin(), deps.end());
    std::sort(sorted.begin(), sorted.end());
    for (std::size_t i = 1U; i < sorted.size(); ++i) {
      if (sorted[i] == sorted[i - 1U]) {
        return SetError(Verdict::kMalformedInput, error, "duplicate_causal_dep",
                        "causal_deps contains duplicate event_id", event_id);
      }
    }
  }
  return Verdict::kClean;
}

Verdict ValidateEventSemantics(const CpgEvent& event, std::uint32_t feature_flags,
                               const CpgLimits& limits, std::optional<VectorClock>* out_vc,
                               std::optional<IntervalTreeClock>* out_itc, Diagnostic& error) {
  if (event.event_id == 0ULL) {
    return SetError(Verdict::kMalformedInput, error, "invalid_event_id", "event_id must be >= 1");
  }
  if (!IsValidEventKind(static_cast<std::uint8_t>(event.kind))) {
    return SetError(Verdict::kMalformedInput, error, "invalid_event_kind",
                    "event kind must be in [1..12]", event.event_id);
  }
  if (event.actor_id == 0ULL && event.kind != CpgEventKind::kMetadata) {
    return SetError(Verdict::kMalformedInput, error, "invalid_actor_id",
                    "actor_id 0 is reserved for global metadata events", event.event_id);
  }
  if (event.seq_in_actor == 0ULL) {
    return SetError(Verdict::kMalformedInput, error, "invalid_seq_in_actor",
                    "seq_in_actor must be >= 1", event.event_id);
  }
  if ((event.event_flags & static_cast<std::uint8_t>(~kCpgKnownEventFlags)) != 0U) {
    return SetError(Verdict::kMalformedInput, error, "unknown_event_flags",
                    "event_flags contains unknown bits", event.event_id);
  }
  const bool has_snapshot_flag = (event.event_flags & kCpgFlagHasStateSnapshot) != 0U;
  if (!has_snapshot_flag && !event.state_snapshot_bytes.empty()) {
    return SetError(Verdict::kMalformedInput, error, "unexpected_state_snapshot",
                    "snapshot bytes present without kCpgFlagHasStateSnapshot", event.event_id);
  }
  if (!has_snapshot_flag && (event.event_flags & kCpgFlagSnapshotTruncated) != 0U) {
    return SetError(Verdict::kMalformedInput, error, "invalid_snapshot_truncated_flag",
                    "kCpgFlagSnapshotTruncated requires kCpgFlagHasStateSnapshot", event.event_id);
  }
  if (!IsValidClockTag(static_cast<std::uint8_t>(event.clock_tag))) {
    return SetError(Verdict::kMalformedInput, error, "invalid_clock_tag",
                    "clock_tag must be in [0..2]", event.event_id);
  }

  if (event.kind == CpgEventKind::kDiscontinuityGap) {
    if (!event.gap.has_value()) {
      return SetError(Verdict::kMalformedInput, error, "missing_gap_metadata",
                      "kDiscontinuityGap requires gap metadata", event.event_id);
    }
    const Verdict gap_v = ValidateGap(*event.gap, event.seq_in_actor, event.event_id, error);
    if (gap_v != Verdict::kClean) {
      return gap_v;
    }
  } else if (event.gap.has_value()) {
    return SetError(Verdict::kMalformedInput, error, "unexpected_gap_metadata",
                    "non-gap event must not carry gap metadata", event.event_id);
  }

  const Verdict dep_v = ValidateDeps(event.event_id, event.causal_deps, limits.max_deps, error);
  if (dep_v != Verdict::kClean) {
    return dep_v;
  }

  if (event.op_descriptor.size() > limits.max_op_bytes ||
      event.op_descriptor.size() >
          static_cast<std::size_t>(std::numeric_limits<std::uint16_t>::max())) {
    return SetError(Verdict::kResourceExhaustion, error, "max_op_bytes_exceeded",
                    "op_descriptor exceeds limits.max_op_bytes", event.event_id);
  }
  if (event.clock_bytes.size() > limits.max_clock_bytes ||
      event.clock_bytes.size() >
          static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
    return SetError(Verdict::kResourceExhaustion, error, "max_clock_bytes_exceeded",
                    "clock_bytes exceeds limits.max_clock_bytes", event.event_id);
  }
  if (event.input_bytes.size() > limits.max_input_bytes ||
      event.input_bytes.size() >
          static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
    return SetError(Verdict::kResourceExhaustion, error, "max_input_bytes_exceeded",
                    "input_bytes exceeds limits.max_input_bytes", event.event_id);
  }
  if (event.output_bytes.size() > limits.max_output_bytes ||
      event.output_bytes.size() >
          static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
    return SetError(Verdict::kResourceExhaustion, error, "max_output_bytes_exceeded",
                    "output_bytes exceeds limits.max_output_bytes", event.event_id);
  }
  if (event.state_snapshot_bytes.size() > limits.max_snapshot_bytes ||
      event.state_snapshot_bytes.size() >
          static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
    return SetError(Verdict::kResourceExhaustion, error, "max_snapshot_bytes_exceeded",
                    "state_snapshot_bytes exceeds limits.max_snapshot_bytes", event.event_id);
  }

  if (event.clock_tag == ClockTag::kNone) {
    if (!event.clock_bytes.empty()) {
      return SetError(Verdict::kMalformedInput, error, "unexpected_clock_bytes",
                      "clock_bytes must be empty when clock_tag is kNone", event.event_id);
    }
  } else if (event.clock_tag == ClockTag::kVectorClock) {
    if ((feature_flags & kRftbFeatVectorClock) == 0U) {
      return SetError(Verdict::kMalformedInput, error, "missing_clock_feature_flag",
                      "kVectorClock event requires kRftbFeatVectorClock in header", event.event_id);
    }
    VectorClock vc;
    const ClockStatus st = VectorClock::Decode(event.clock_bytes, vc, limits.max_actors);
    if (st != ClockStatus::kOk) {
      return MapClockStatus(st, "vector_clock", event.event_id, error);
    }
    if (out_vc != nullptr) {
      *out_vc = std::move(vc);
    }
  } else {
    if ((feature_flags & kRftbFeatIntervalTreeClock) == 0U) {
      return SetError(Verdict::kMalformedInput, error, "missing_clock_feature_flag",
                      "kIntervalTreeClock event requires kRftbFeatIntervalTreeClock in header",
                      event.event_id);
    }
    IntervalTreeClock itc;
    const ClockStatus st = IntervalTreeClock::Decode(event.clock_bytes, itc, limits.itc_limits);
    if (st != ClockStatus::kOk) {
      return MapClockStatus(st, "interval_tree_clock", event.event_id, error);
    }
    if (out_itc != nullptr) {
      *out_itc = std::move(itc);
    }
  }

  if (!ValidateUtf8NoControl(event.op_descriptor, "op_descriptor", error)) {
    error.event_id = event.event_id;
    return Verdict::kMalformedInput;
  }

  return Verdict::kClean;
}

class CompactEventIdSet {
public:
  explicit CompactEventIdSet(std::size_t max_elements)
      : max_capacity_(ComputeMaxCapacity(max_elements)) {
    const std::size_t initial = std::min(max_capacity_, std::size_t{64U});
    slots_.assign(initial, 0ULL);
  }

  bool Insert(EventId id) {
    if (id == 0ULL) {
      return false;
    }
    if (count_ >= slots_.size() / 2U) {
      if (slots_.size() < max_capacity_) {
        const std::size_t grown =
            slots_.size() <= (max_capacity_ / 2U) ? (slots_.size() * 2U) : max_capacity_;
        Rehash(grown);
      } else if (count_ >= slots_.size()) {
        return false;
      }
    }
    const std::size_t mask = slots_.size() - 1U;
    std::size_t idx = static_cast<std::size_t>(HashId(id)) & mask;
    while (slots_[idx] != 0ULL) {
      if (slots_[idx] == id) {
        return false;
      }
      idx = (idx + 1U) & mask;
    }
    slots_[idx] = id;
    ++count_;
    return true;
  }

private:
  static std::uint64_t HashId(std::uint64_t x) noexcept {
    x = (x ^ (x >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27U)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31U);
  }

  static std::size_t ComputeMaxCapacity(std::size_t max_elements) noexcept {
    const std::size_t half_max = std::numeric_limits<std::size_t>::max() / 2U;
    std::size_t cap = 64U;
    const std::size_t target = max_elements <= half_max ? (max_elements * 2U) : half_max;
    while (cap < target && cap <= (half_max / 2U)) {
      cap *= 2U;
    }
    return cap;
  }

  void Rehash(std::size_t new_capacity) {
    std::vector<EventId> next(new_capacity, 0ULL);
    const std::size_t mask = new_capacity - 1U;
    for (const EventId id : slots_) {
      if (id == 0ULL) {
        continue;
      }
      std::size_t idx = static_cast<std::size_t>(HashId(id)) & mask;
      while (next[idx] != 0ULL) {
        idx = (idx + 1U) & mask;
      }
      next[idx] = id;
    }
    slots_.swap(next);
  }

  std::size_t max_capacity_ = 64U;
  std::size_t count_ = 0U;
  std::vector<EventId> slots_;
};

class RawFileWriter {
public:
  RawFileWriter() = default;
  ~RawFileWriter() {
    Diagnostic ignored;
    (void)Close(ignored);
  }

  RawFileWriter(const RawFileWriter&) = delete;
  RawFileWriter& operator=(const RawFileWriter&) = delete;

  Verdict Open(const std::filesystem::path& path, bool force_overwrite, Diagnostic& error) {
    if (path.empty()) {
      return SetError(Verdict::kMalformedInput, error, "empty_output_path",
                      "output path must not be empty");
    }
#ifdef _WIN32
    const DWORD disposition = force_overwrite ? OPEN_ALWAYS : CREATE_NEW;
    const HANDLE handle =
        CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, disposition,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
      const DWORD err_code = GetLastError();
      if (!force_overwrite && (err_code == ERROR_FILE_EXISTS || err_code == ERROR_ALREADY_EXISTS)) {
        return SetError(Verdict::kMalformedInput, error, "output_exists",
                        "output file already exists: " + PathToUtf8(path));
      }
      return SetError(
          Verdict::kInternalError, error, "file_open_failed",
          "failed to open output file (" + std::to_string(err_code) + "): " + PathToUtf8(path));
    }
    if (force_overwrite) {
      BY_HANDLE_FILE_INFORMATION info{};
      if (!GetFileInformationByHandle(handle, &info)) {
        const DWORD err_code = GetLastError();
        CloseHandle(handle);
        return SetError(Verdict::kInternalError, error, "file_stat_failed",
                        "GetFileInformationByHandle failed (" + std::to_string(err_code) + ")");
      }
      if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
        CloseHandle(handle);
        return SetError(
            Verdict::kMalformedInput, error, "output_is_symlink",
            "refusing to follow symlink/reparse point output path: " + PathToUtf8(path));
      }
      if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) {
        CloseHandle(handle);
        return SetError(Verdict::kMalformedInput, error, "output_is_directory",
                        "output path is a directory: " + PathToUtf8(path));
      }
      LARGE_INTEGER zero{};
      if (!SetFilePointerEx(handle, zero, nullptr, FILE_BEGIN) || !SetEndOfFile(handle)) {
        const DWORD err_code = GetLastError();
        CloseHandle(handle);
        return SetError(Verdict::kInternalError, error, "file_truncate_failed",
                        "failed to truncate output file (" + std::to_string(err_code) + ")");
      }
    }
    handle_ = handle;
    return Verdict::kClean;
#else
    const int flags = O_WRONLY | O_CREAT | O_NOFOLLOW | (force_overwrite ? O_TRUNC : O_EXCL);
    const int fd = ::open(path.c_str(), flags, 0644);
    if (fd < 0) {
      const int err_no = errno;
      if (!force_overwrite && err_no == EEXIST) {
        return SetError(Verdict::kMalformedInput, error, "output_exists",
                        "output file already exists: " + PathToUtf8(path));
      }
      if (err_no == ELOOP) {
        return SetError(Verdict::kMalformedInput, error, "output_is_symlink",
                        "refusing to follow symlink output path: " + PathToUtf8(path));
      }
      return SetError(
          Verdict::kInternalError, error, "file_open_failed",
          "failed to open output file (errno " + std::to_string(err_no) + "): " + PathToUtf8(path));
    }
    fd_ = fd;
    return Verdict::kClean;
#endif
  }

  Verdict Write(std::span<const std::uint8_t> bytes, Diagnostic& error) {
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
#ifdef _WIN32
      if (handle_ == INVALID_HANDLE_VALUE) {
        return SetError(Verdict::kInternalError, error, "file_not_open", "output file is closed");
      }
      const std::size_t remaining = bytes.size() - offset;
      const DWORD to_write =
          static_cast<DWORD>(std::min<std::size_t>(remaining, 16ULL * 1024ULL * 1024ULL));
      DWORD written = 0U;
      if (!WriteFile(handle_, bytes.data() + offset, to_write, &written, nullptr) ||
          written == 0U) {
        return SetError(Verdict::kInternalError, error, "file_write_failed",
                        "WriteFile failed (" + std::to_string(GetLastError()) + ")");
      }
      offset += static_cast<std::size_t>(written);
#else
      if (fd_ < 0) {
        return SetError(Verdict::kInternalError, error, "file_not_open", "output file is closed");
      }
      const ssize_t written = ::write(fd_, bytes.data() + offset, bytes.size() - offset);
      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        return SetError(Verdict::kInternalError, error, "file_write_failed",
                        "write failed (errno " + std::to_string(errno) + ")");
      }
      if (written == 0) {
        return SetError(Verdict::kInternalError, error, "file_write_failed",
                        "write returned 0 bytes");
      }
      offset += static_cast<std::size_t>(written);
#endif
    }
    return Verdict::kClean;
  }

  Verdict Flush(bool sync_storage, Diagnostic& error) {
    if (!sync_storage) {
      return Verdict::kClean;
    }
#ifdef _WIN32
    if (handle_ == INVALID_HANDLE_VALUE) {
      return SetError(Verdict::kInternalError, error, "file_not_open", "output file is closed");
    }
    if (!FlushFileBuffers(handle_)) {
      return SetError(Verdict::kInternalError, error, "file_sync_failed",
                      "FlushFileBuffers failed (" + std::to_string(GetLastError()) + ")");
    }
    return Verdict::kClean;
#else
    if (fd_ < 0) {
      return SetError(Verdict::kInternalError, error, "file_not_open", "output file is closed");
    }
    while (::fsync(fd_) < 0) {
      if (errno == EINTR) {
        continue;
      }
      return SetError(Verdict::kInternalError, error, "file_sync_failed",
                      "fsync failed (errno " + std::to_string(errno) + ")");
    }
    return Verdict::kClean;
#endif
  }

  Verdict Close(Diagnostic& error) {
#ifdef _WIN32
    if (handle_ == INVALID_HANDLE_VALUE) {
      return Verdict::kClean;
    }
    const HANDLE h = handle_;
    handle_ = INVALID_HANDLE_VALUE;
    if (!CloseHandle(h)) {
      return SetError(Verdict::kInternalError, error, "file_close_failed",
                      "CloseHandle failed (" + std::to_string(GetLastError()) + ")");
    }
    return Verdict::kClean;
#else
    if (fd_ < 0) {
      return Verdict::kClean;
    }
    const int fd = fd_;
    fd_ = -1;
    // Never retry close() on EINTR in multithreaded POSIX code.
    if (::close(fd) < 0 && errno != EINTR) {
      return SetError(Verdict::kInternalError, error, "file_close_failed",
                      "close failed (errno " + std::to_string(errno) + ")");
    }
    return Verdict::kClean;
#endif
  }

private:
#ifdef _WIN32
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
  int fd_ = -1;
#endif
};

}  // namespace

std::string_view ToString(CpgEventKind kind) noexcept {
  switch (kind) {
    case CpgEventKind::kOp:
      return "op";
    case CpgEventKind::kSpawn:
      return "spawn";
    case CpgEventKind::kJoin:
      return "join";
    case CpgEventKind::kSyncSend:
      return "sync_send";
    case CpgEventKind::kSyncRecv:
      return "sync_recv";
    case CpgEventKind::kCheckpoint:
      return "checkpoint";
    case CpgEventKind::kDiscontinuityGap:
      return "discontinuity_gap";
    case CpgEventKind::kThreadExit:
      return "thread_exit";
    case CpgEventKind::kMetadata:
      return "metadata";
    case CpgEventKind::kSend:
      return "send";
    case CpgEventKind::kRecv:
      return "recv";
    case CpgEventKind::kTrigger:
      return "trigger";
  }
  return "unknown";
}

std::string_view ToString(ClockTag tag) noexcept {
  switch (tag) {
    case ClockTag::kNone:
      return "none";
    case ClockTag::kVectorClock:
      return "vector_clock";
    case ClockTag::kIntervalTreeClock:
      return "interval_tree_clock";
  }
  return "unknown";
}

std::string_view ToString(DropReason reason) noexcept {
  switch (reason) {
    case DropReason::kNone:
      return "none";
    case DropReason::kRingFull:
      return "ring_full";
    case DropReason::kPayloadOversize:
      return "payload_oversize";
    case DropReason::kMixed:
      return "mixed";
    case DropReason::kShutdownFlush:
      return "shutdown_flush";
    case DropReason::kConsumerError:
      return "consumer_error";
    case DropReason::kWindowWrapped:
      return "window_wrapped";
  }
  return "unknown";
}

std::string_view ToString(CpgEofStatus status) noexcept {
  switch (status) {
    case CpgEofStatus::kNone:
      return "none";
    case CpgEofStatus::kEofComplete:
      return "eof_complete";
    case CpgEofStatus::kEofTruncatedCleanBoundary:
      return "eof_truncated_clean_boundary";
    case CpgEofStatus::kEofTruncatedMidRecord:
      return "eof_truncated_mid_record";
    case CpgEofStatus::kEofError:
      return "eof_error";
  }
  return "unknown";
}

Verdict EncodeCpgFileHeader(const CpgFileHeader& header, std::array<std::uint8_t, 64>& out,
                            Diagnostic& error) {
  if (header.format_major != kRftbFormatMajor) {
    return SetError(Verdict::kMalformedInput, error, "unsupported_format_major",
                    "format_major must equal 1");
  }
  if (header.schema_major != kRftbSchemaMajor) {
    return SetError(Verdict::kMalformedInput, error, "unsupported_schema_major",
                    "schema_major must equal 1");
  }
  if (header.header_len != static_cast<std::uint16_t>(kRftbHeaderBytes)) {
    return SetError(Verdict::kMalformedInput, error, "invalid_header_len",
                    "encoded v1 header_len must equal 64");
  }
  if (header.format_minor == 0U && header.reserved0 != 0U) {
    return SetError(Verdict::kMalformedInput, error, "nonzero_reserved_header",
                    "reserved0 must be 0 when format_minor == 0");
  }
  const std::uint32_t unknown_mandatory =
      header.feature_flags & kRftbMandatoryFeatureMask & ~kRftbKnownMandatoryFeatures;
  if (unknown_mandatory != 0U) {
    return SetError(Verdict::kMalformedInput, error, "unknown_mandatory_feature",
                    "feature_flags contains unknown mandatory bits");
  }
  if (header.checksum_algo != kRftbChecksumCrc32c) {
    return SetError(Verdict::kMalformedInput, error, "unsupported_checksum_algo",
                    "checksum_algo must be 1 (CRC32C)");
  }
  if (header.compression_algo != kRftbCompressionNone) {
    return SetError(Verdict::kMalformedInput, error, "unsupported_compression_algo",
                    "compression_algo must be 0 (none)");
  }

  std::array<std::uint8_t, 64> buf{};
  std::memcpy(buf.data(), kRftbMagic.data(), kRftbMagic.size());
  WriteLe16(buf.data() + 4U, header.format_major);
  WriteLe16(buf.data() + 6U, header.format_minor);
  WriteLe16(buf.data() + 8U, header.schema_major);
  WriteLe16(buf.data() + 10U, header.schema_minor);
  WriteLe16(buf.data() + 12U, header.header_len);
  WriteLe16(buf.data() + 14U, header.reserved0);
  WriteLe32(buf.data() + 16U, header.feature_flags);
  WriteLe16(buf.data() + 20U, header.checksum_algo);
  WriteLe16(buf.data() + 22U, header.compression_algo);
  WriteLe64(buf.data() + 24U, header.trace_id);
  WriteLe64(buf.data() + 32U, header.seed);
  WriteLe64(buf.data() + 40U, header.created_unix_ns);
  WriteLe32(buf.data() + 48U, header.max_chunk_hint);
  // [52..60) remains zero.
  const std::uint32_t crc =
      CpgComputeCrc32c(std::span<const std::uint8_t>(buf.data(), kRftbHeaderBytes - 4U));
  WriteLe32(buf.data() + 60U, crc);
  out = buf;
  return Verdict::kClean;
}

Verdict DecodeCpgFileHeader(std::span<const std::uint8_t> bytes, CpgFileHeader& out,
                            const CpgLimits& limits, Diagnostic& error) {
  if (bytes.size() < kRftbHeaderBytes) {
    return SetError(Verdict::kMalformedInput, error, "truncated_header",
                    "RFTB header requires at least 64 bytes");
  }
  if (!std::equal(kRftbMagic.begin(), kRftbMagic.end(), bytes.begin())) {
    return SetError(Verdict::kMalformedInput, error, "invalid_magic", "missing RFTB magic header");
  }
  const std::uint16_t format_major = ReadLe16(bytes.data() + 4U);
  if (format_major != kRftbFormatMajor) {
    return SetError(Verdict::kMalformedInput, error, "unsupported_format_major",
                    "unsupported RFTB format_major");
  }
  const std::uint16_t format_minor = ReadLe16(bytes.data() + 6U);
  const std::uint16_t schema_major = ReadLe16(bytes.data() + 8U);
  if (schema_major != kRftbSchemaMajor) {
    return SetError(Verdict::kMalformedInput, error, "unsupported_schema_major",
                    "unsupported RFTB schema_major");
  }
  const std::uint16_t schema_minor = ReadLe16(bytes.data() + 10U);
  const std::uint16_t header_len = ReadLe16(bytes.data() + 12U);
  if (header_len < kRftbHeaderBytes) {
    return SetError(Verdict::kMalformedInput, error, "invalid_header_len",
                    "RFTB header_len must be >= 64");
  }
  if (format_minor == 0U && header_len != kRftbHeaderBytes) {
    return SetError(Verdict::kMalformedInput, error, "invalid_header_len",
                    "RFTB v1.0 header_len must equal 64");
  }
  if (static_cast<std::size_t>(header_len) > limits.max_header_bytes) {
    return SetError(Verdict::kResourceExhaustion, error, "max_header_bytes_exceeded",
                    "RFTB header_len exceeds limits.max_header_bytes");
  }
  if (bytes.size() < static_cast<std::size_t>(header_len)) {
    return SetError(Verdict::kMalformedInput, error, "truncated_header",
                    "input buffer shorter than declared header_len");
  }

  const std::size_t crc_offset = static_cast<std::size_t>(header_len) - 4U;
  const std::uint32_t expected_crc = ReadLe32(bytes.data() + crc_offset);
  const std::uint32_t actual_crc = CpgComputeCrc32c(bytes.subspan(0U, crc_offset));
  if (actual_crc != expected_crc) {
    return SetError(Verdict::kMalformedInput, error, "header_crc_mismatch",
                    "RFTB header CRC32C verification failed");
  }

  const std::uint16_t reserved0 = ReadLe16(bytes.data() + 14U);
  if (format_minor == 0U) {
    if (reserved0 != 0U) {
      return SetError(Verdict::kMalformedInput, error, "nonzero_reserved_header",
                      "reserved0 must be 0 when format_minor == 0");
    }
    for (std::size_t i = 52U; i < 60U; ++i) {
      if (bytes[i] != 0U) {
        return SetError(Verdict::kMalformedInput, error, "nonzero_reserved_header",
                        "reserved1 must be zero when format_minor == 0");
      }
    }
  }

  const std::uint32_t feature_flags = ReadLe32(bytes.data() + 16U);
  const std::uint32_t unknown_mandatory =
      feature_flags & kRftbMandatoryFeatureMask & ~kRftbKnownMandatoryFeatures;
  if (unknown_mandatory != 0U) {
    return SetError(Verdict::kMalformedInput, error, "unknown_mandatory_feature",
                    "RFTB header specifies unsupported mandatory feature bits");
  }

  const std::uint16_t checksum_algo = ReadLe16(bytes.data() + 20U);
  if (checksum_algo != kRftbChecksumCrc32c) {
    return SetError(Verdict::kMalformedInput, error, "unsupported_checksum_algo",
                    "unsupported RFTB checksum algorithm");
  }
  const std::uint16_t compression_algo = ReadLe16(bytes.data() + 22U);
  if (compression_algo != kRftbCompressionNone) {
    return SetError(Verdict::kMalformedInput, error, "unsupported_compression_algo",
                    "unsupported RFTB compression algorithm");
  }

  CpgFileHeader parsed;
  parsed.format_major = format_major;
  parsed.format_minor = format_minor;
  parsed.schema_major = schema_major;
  parsed.schema_minor = schema_minor;
  parsed.header_len = header_len;
  parsed.reserved0 = reserved0;
  parsed.feature_flags = feature_flags;
  parsed.checksum_algo = checksum_algo;
  parsed.compression_algo = compression_algo;
  parsed.trace_id = ReadLe64(bytes.data() + 24U);
  parsed.seed = ReadLe64(bytes.data() + 32U);
  parsed.created_unix_ns = ReadLe64(bytes.data() + 40U);
  parsed.max_chunk_hint = ReadLe32(bytes.data() + 48U);
  out = parsed;
  return Verdict::kClean;
}

Verdict EncodeCpgEventRecord(const CpgEvent& event, std::uint32_t feature_flags,
                             const CpgLimits& limits, std::vector<std::uint8_t>& out,
                             Diagnostic& error) {
  const Verdict sem_v =
      ValidateEventSemantics(event, feature_flags, limits, nullptr, nullptr, error);
  if (sem_v != Verdict::kClean) {
    return sem_v;
  }

  std::size_t body_len = kRftbEventFixedBodyBytes;
  if (event.kind == CpgEventKind::kDiscontinuityGap) {
    if (!CheckedAddSize(body_len, kRftbGapBlockBytes, body_len)) {
      return SetError(Verdict::kResourceExhaustion, error, "record_size_overflow",
                      "event record size overflow", event.event_id);
    }
  }
  const std::size_t deps_bytes = event.causal_deps.size() * 8U;
  if (!CheckedAddSize(body_len, deps_bytes, body_len) ||
      !CheckedAddSize(body_len, event.clock_bytes.size(), body_len) ||
      !CheckedAddSize(body_len, event.op_descriptor.size(), body_len) ||
      !CheckedAddSize(body_len, event.input_bytes.size(), body_len) ||
      !CheckedAddSize(body_len, event.output_bytes.size(), body_len) ||
      !CheckedAddSize(body_len, event.state_snapshot_bytes.size(), body_len)) {
    return SetError(Verdict::kResourceExhaustion, error, "record_size_overflow",
                    "event record size overflow", event.event_id);
  }
  if (body_len > limits.max_record_bytes ||
      body_len > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
    return SetError(Verdict::kResourceExhaustion, error, "max_record_bytes_exceeded",
                    "event record exceeds limits.max_record_bytes", event.event_id);
  }

  out.clear();
  out.reserve(body_len);

  std::array<std::uint8_t, kRftbEventFixedBodyBytes> fixed{};
  WriteLe64(fixed.data() + 0U, event.event_id);
  WriteLe64(fixed.data() + 8U, event.actor_id);
  WriteLe64(fixed.data() + 16U, event.seq_in_actor);
  fixed[24] = static_cast<std::uint8_t>(event.kind);
  fixed[25] = event.event_flags;
  fixed[26] = static_cast<std::uint8_t>(event.clock_tag);
  fixed[27] = 0U;
  WriteLe16(fixed.data() + 28U, static_cast<std::uint16_t>(event.causal_deps.size()));
  WriteLe16(fixed.data() + 30U, static_cast<std::uint16_t>(event.op_descriptor.size()));
  WriteLe32(fixed.data() + 32U, static_cast<std::uint32_t>(event.clock_bytes.size()));
  WriteLe32(fixed.data() + 36U, static_cast<std::uint32_t>(event.input_bytes.size()));
  WriteLe32(fixed.data() + 40U, static_cast<std::uint32_t>(event.output_bytes.size()));
  WriteLe32(fixed.data() + 44U, static_cast<std::uint32_t>(event.state_snapshot_bytes.size()));
  out.insert(out.end(), fixed.begin(), fixed.end());

  if (event.kind == CpgEventKind::kDiscontinuityGap) {
    std::array<std::uint8_t, kRftbGapBlockBytes> gap_buf{};
    WriteLe64(gap_buf.data() + 0U, event.gap->dropped_count);
    WriteLe64(gap_buf.data() + 8U, event.gap->first_dropped_seq);
    WriteLe64(gap_buf.data() + 16U, event.gap->last_dropped_seq);
    gap_buf[24] = static_cast<std::uint8_t>(event.gap->drop_reason);
    // [25..32) reserved zero.
    out.insert(out.end(), gap_buf.begin(), gap_buf.end());
  }

  for (const EventId dep : event.causal_deps) {
    AppendLe64(out, dep);
  }
  out.insert(out.end(), event.clock_bytes.begin(), event.clock_bytes.end());
  for (const char ch : event.op_descriptor) {
    out.push_back(static_cast<std::uint8_t>(ch));
  }
  out.insert(out.end(), event.input_bytes.begin(), event.input_bytes.end());
  out.insert(out.end(), event.output_bytes.begin(), event.output_bytes.end());
  out.insert(out.end(), event.state_snapshot_bytes.begin(), event.state_snapshot_bytes.end());
  return Verdict::kClean;
}

Verdict DecodeCpgEventRecord(std::span<const std::uint8_t> record_body, std::uint32_t feature_flags,
                             const CpgLimits& limits, CpgEvent& out, Diagnostic& error) {
  if (record_body.size() < kRftbEventFixedBodyBytes) {
    return SetError(Verdict::kMalformedInput, error, "truncated_event_record",
                    "event record body is shorter than 48 bytes");
  }
  if (record_body.size() > limits.max_record_bytes) {
    return SetError(Verdict::kResourceExhaustion, error, "max_record_bytes_exceeded",
                    "event record body exceeds limits.max_record_bytes");
  }

  const std::uint8_t* ptr = record_body.data();
  const EventId event_id = ReadLe64(ptr + 0U);
  const ActorId actor_id = ReadLe64(ptr + 8U);
  const std::uint64_t seq_in_actor = ReadLe64(ptr + 16U);
  const std::uint8_t raw_kind = ptr[24];
  const std::uint8_t event_flags = ptr[25];
  const std::uint8_t raw_clock_tag = ptr[26];
  const std::uint8_t reserved = ptr[27];
  const std::uint16_t dep_count = ReadLe16(ptr + 28U);
  const std::uint16_t op_len = ReadLe16(ptr + 30U);
  const std::uint32_t clock_len = ReadLe32(ptr + 32U);
  const std::uint32_t input_len = ReadLe32(ptr + 36U);
  const std::uint32_t output_len = ReadLe32(ptr + 40U);
  const std::uint32_t snapshot_len = ReadLe32(ptr + 44U);

  if (reserved != 0U) {
    return SetError(Verdict::kMalformedInput, error, "nonzero_event_reserved",
                    "event header reserved byte must be 0", event_id);
  }
  if (!IsValidEventKind(raw_kind)) {
    return SetError(Verdict::kMalformedInput, error, "invalid_event_kind",
                    "event kind must be in [1..12]", event_id);
  }
  if (!IsValidClockTag(raw_clock_tag)) {
    return SetError(Verdict::kMalformedInput, error, "invalid_clock_tag",
                    "clock_tag must be in [0..2]", event_id);
  }
  if (static_cast<std::size_t>(dep_count) > limits.max_deps) {
    return SetError(Verdict::kResourceExhaustion, error, "max_deps_exceeded",
                    "dep_count exceeds limits.max_deps", event_id);
  }
  if (static_cast<std::size_t>(op_len) > limits.max_op_bytes) {
    return SetError(Verdict::kResourceExhaustion, error, "max_op_bytes_exceeded",
                    "op_len exceeds limits.max_op_bytes", event_id);
  }
  if (static_cast<std::size_t>(clock_len) > limits.max_clock_bytes) {
    return SetError(Verdict::kResourceExhaustion, error, "max_clock_bytes_exceeded",
                    "clock_len exceeds limits.max_clock_bytes", event_id);
  }
  if (static_cast<std::size_t>(input_len) > limits.max_input_bytes) {
    return SetError(Verdict::kResourceExhaustion, error, "max_input_bytes_exceeded",
                    "input_len exceeds limits.max_input_bytes", event_id);
  }
  if (static_cast<std::size_t>(output_len) > limits.max_output_bytes) {
    return SetError(Verdict::kResourceExhaustion, error, "max_output_bytes_exceeded",
                    "output_len exceeds limits.max_output_bytes", event_id);
  }
  if (static_cast<std::size_t>(snapshot_len) > limits.max_snapshot_bytes) {
    return SetError(Verdict::kResourceExhaustion, error, "max_snapshot_bytes_exceeded",
                    "snapshot_len exceeds limits.max_snapshot_bytes", event_id);
  }
  if ((event_flags & kCpgFlagHasStateSnapshot) == 0U && snapshot_len != 0U) {
    return SetError(Verdict::kMalformedInput, error, "unexpected_state_snapshot",
                    "snapshot_len must be 0 when kCpgFlagHasStateSnapshot is unset", event_id);
  }

  std::size_t pos = kRftbEventFixedBodyBytes;
  std::size_t remaining = record_body.size() - kRftbEventFixedBodyBytes;

  CpgEvent parsed;
  parsed.event_id = event_id;
  parsed.actor_id = actor_id;
  parsed.seq_in_actor = seq_in_actor;
  parsed.kind = static_cast<CpgEventKind>(raw_kind);
  parsed.event_flags = event_flags;
  parsed.clock_tag = static_cast<ClockTag>(raw_clock_tag);

  if (parsed.kind == CpgEventKind::kDiscontinuityGap) {
    if (remaining < kRftbGapBlockBytes) {
      return SetError(Verdict::kMalformedInput, error, "truncated_gap_block",
                      "event record truncated inside gap metadata block", event_id);
    }
    const std::uint8_t* gp = record_body.data() + pos;
    for (std::size_t i = 25U; i < kRftbGapBlockBytes; ++i) {
      if (gp[i] != 0U) {
        return SetError(Verdict::kMalformedInput, error, "nonzero_gap_reserved",
                        "gap metadata reserved bytes must be zero", event_id);
      }
    }
    const std::uint8_t raw_reason = gp[24];
    if (!IsValidDropReason(raw_reason)) {
      return SetError(Verdict::kMalformedInput, error, "invalid_gap_metadata",
                      "gap drop_reason must be in [1..6]", event_id);
    }
    CpgGapMetadata gap;
    gap.dropped_count = ReadLe64(gp + 0U);
    gap.first_dropped_seq = ReadLe64(gp + 8U);
    gap.last_dropped_seq = ReadLe64(gp + 16U);
    gap.drop_reason = static_cast<DropReason>(raw_reason);
    parsed.gap = gap;
    pos += kRftbGapBlockBytes;
    remaining -= kRftbGapBlockBytes;
  }

  if (static_cast<std::size_t>(dep_count) > remaining / 8U) {
    return SetError(Verdict::kMalformedInput, error, "truncated_causal_deps",
                    "event record truncated inside causal_deps", event_id);
  }
  parsed.causal_deps.reserve(dep_count);
  for (std::uint16_t i = 0U; i < dep_count; ++i) {
    parsed.causal_deps.push_back(
        ReadLe64(record_body.data() + pos + static_cast<std::size_t>(i) * 8U));
  }
  const std::size_t deps_bytes = static_cast<std::size_t>(dep_count) * 8U;
  pos += deps_bytes;
  remaining -= deps_bytes;

  if (static_cast<std::size_t>(clock_len) > remaining) {
    return SetError(Verdict::kMalformedInput, error, "truncated_clock_bytes",
                    "event record truncated inside clock_bytes", event_id);
  }
  parsed.clock_bytes.assign(record_body.begin() + static_cast<std::ptrdiff_t>(pos),
                            record_body.begin() + static_cast<std::ptrdiff_t>(pos + clock_len));
  pos += clock_len;
  remaining -= clock_len;

  if (static_cast<std::size_t>(op_len) > remaining) {
    return SetError(Verdict::kMalformedInput, error, "truncated_op_descriptor",
                    "event record truncated inside op_descriptor", event_id);
  }
  parsed.op_descriptor.assign(reinterpret_cast<const char*>(record_body.data() + pos), op_len);
  pos += op_len;
  remaining -= op_len;

  if (static_cast<std::size_t>(input_len) > remaining) {
    return SetError(Verdict::kMalformedInput, error, "truncated_input_bytes",
                    "event record truncated inside input_bytes", event_id);
  }
  parsed.input_bytes.assign(record_body.begin() + static_cast<std::ptrdiff_t>(pos),
                            record_body.begin() + static_cast<std::ptrdiff_t>(pos + input_len));
  pos += input_len;
  remaining -= input_len;

  if (static_cast<std::size_t>(output_len) > remaining) {
    return SetError(Verdict::kMalformedInput, error, "truncated_output_bytes",
                    "event record truncated inside output_bytes", event_id);
  }
  parsed.output_bytes.assign(record_body.begin() + static_cast<std::ptrdiff_t>(pos),
                             record_body.begin() + static_cast<std::ptrdiff_t>(pos + output_len));
  pos += output_len;
  remaining -= output_len;

  if (static_cast<std::size_t>(snapshot_len) > remaining) {
    return SetError(Verdict::kMalformedInput, error, "truncated_snapshot_bytes",
                    "event record truncated inside state_snapshot_bytes", event_id);
  }
  parsed.state_snapshot_bytes.assign(
      record_body.begin() + static_cast<std::ptrdiff_t>(pos),
      record_body.begin() + static_cast<std::ptrdiff_t>(pos + snapshot_len));
  pos += snapshot_len;
  remaining -= snapshot_len;

  if (remaining != 0U) {
    return SetError(Verdict::kMalformedInput, error, "trailing_event_bytes",
                    "event record has unexpected trailing bytes", event_id);
  }

  const Verdict sem_v =
      ValidateEventSemantics(parsed, feature_flags, limits, nullptr, nullptr, error);
  if (sem_v != Verdict::kClean) {
    return sem_v;
  }

  out = std::move(parsed);
  return Verdict::kClean;
}

Verdict EncodeCpgChunk(std::uint16_t chunk_type, std::uint16_t chunk_flags,
                       std::uint32_t record_count, std::span<const std::uint8_t> payload,
                       const CpgLimits& limits, std::vector<std::uint8_t>& out, Diagnostic& error) {
  if (payload.size() > limits.max_payload_bytes ||
      payload.size() > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
    return SetError(Verdict::kResourceExhaustion, error, "max_payload_bytes_exceeded",
                    "chunk payload exceeds limits.max_payload_bytes");
  }
  const std::size_t framing_bytes = kRftbChunkHeaderBytes + kRftbChunkCrcBytes;
  if (limits.max_chunk_bytes < framing_bytes ||
      payload.size() > limits.max_chunk_bytes - framing_bytes) {
    return SetError(Verdict::kResourceExhaustion, error, "max_chunk_bytes_exceeded",
                    "framed chunk exceeds limits.max_chunk_bytes");
  }
  if (IsKnownChunkType(chunk_type)) {
    if ((chunk_flags & static_cast<std::uint16_t>(~kKnownChunkFlagsMask)) != 0U) {
      return SetError(Verdict::kMalformedInput, error, "invalid_chunk_flags",
                      "known chunk type has unknown chunk_flags bits");
    }
    if (chunk_type == static_cast<std::uint16_t>(CpgChunkType::kEofTrailer)) {
      if (chunk_flags != 0U || payload.size() != kRftbTrailerPayloadBytes || record_count != 0U) {
        return SetError(Verdict::kMalformedInput, error, "invalid_eof_trailer",
                        "kEofTrailer must have flags=0, payload_len=44, record_count=0");
      }
    }
  }

  out.clear();
  out.reserve(framing_bytes + payload.size());
  out.resize(kRftbChunkHeaderBytes);
  WriteLe16(out.data() + 0U, chunk_type);
  WriteLe16(out.data() + 2U, chunk_flags);
  WriteLe32(out.data() + 4U, static_cast<std::uint32_t>(payload.size()));
  WriteLe32(out.data() + 8U, record_count);
  WriteLe32(out.data() + 12U, 0U);
  out.insert(out.end(), payload.begin(), payload.end());
  const std::uint32_t crc = CpgComputeCrc32c(out);
  AppendLe32(out, crc);
  return Verdict::kClean;
}

struct CpgStreamWriter::Impl {
  WriteCallback write_cb;
  FlushCallback flush_cb;
  std::unique_ptr<RawFileWriter> file_writer;
  CpgWriterOptions options{};
  bool open = false;
  bool poisoned = false;
  std::uint64_t bytes_written = 0ULL;
  std::uint64_t total_events = 0ULL;
  std::uint64_t total_gap_events = 0ULL;
  std::uint64_t total_chunks = 0ULL;
  std::size_t actor_entries_written = 0U;
  std::size_t metadata_entries_written = 0U;

  std::vector<std::uint8_t> event_buf;
  std::uint32_t event_buf_count = 0U;
  EventId chunk_first_event_id = 0ULL;
  EventId chunk_last_event_id = 0ULL;

  std::vector<std::uint8_t> actor_buf;
  std::uint32_t actor_buf_count = 0U;

  std::vector<std::uint8_t> metadata_buf;
  std::uint32_t metadata_buf_count = 0U;

  std::vector<std::uint8_t> record_scratch;
  std::vector<std::uint8_t> chunk_scratch;
  std::vector<CpgChunkIndexEntry> chunk_index;

  std::size_t EffectiveMaxChunkPayload() const noexcept {
    const std::size_t framing = kRftbChunkHeaderBytes + kRftbChunkCrcBytes;
    const std::size_t limit_by_chunk =
        options.limits.max_chunk_bytes >= framing ? (options.limits.max_chunk_bytes - framing) : 0U;
    return std::min({options.max_chunk_bytes, options.limits.max_payload_bytes, limit_by_chunk});
  }

  Verdict EmitBytes(std::span<const std::uint8_t> bytes, Diagnostic& error) {
    if (bytes.size() > options.limits.max_file_bytes ||
        bytes_written > options.limits.max_file_bytes - static_cast<std::uint64_t>(bytes.size())) {
      poisoned = true;
      return SetError(Verdict::kResourceExhaustion, error, "max_file_bytes_exceeded",
                      "output exceeds limits.max_file_bytes");
    }
    Verdict v = Verdict::kClean;
    if (file_writer) {
      v = file_writer->Write(bytes, error);
    } else if (write_cb) {
      v = write_cb(bytes, error);
    } else {
      v = SetError(Verdict::kInternalError, error, "writer_no_sink", "writer has no output sink");
    }
    if (v != Verdict::kClean) {
      poisoned = true;
      return v;
    }
    bytes_written += static_cast<std::uint64_t>(bytes.size());
    return Verdict::kClean;
  }

  Verdict CallFlush(bool sync_storage, Diagnostic& error) {
    Verdict v = Verdict::kClean;
    if (file_writer) {
      v = file_writer->Flush(sync_storage, error);
    } else if (flush_cb) {
      v = flush_cb(sync_storage, error);
    }
    if (v != Verdict::kClean) {
      poisoned = true;
    }
    return v;
  }

  Verdict WriteChunkInternal(std::uint16_t chunk_type, std::uint16_t chunk_flags,
                             std::uint32_t record_count, std::span<const std::uint8_t> payload,
                             EventId first_event_id, EventId last_event_id, Diagnostic& error) {
    const bool track_index = options.write_index &&
                             chunk_type != static_cast<std::uint16_t>(CpgChunkType::kChunkIndex) &&
                             chunk_type != static_cast<std::uint16_t>(CpgChunkType::kEofTrailer);
    if (track_index && chunk_index.size() >= options.limits.max_index_entries) {
      return SetError(Verdict::kResourceExhaustion, error, "max_index_entries_exceeded",
                      "chunk count exceeds limits.max_index_entries");
    }
    const Verdict enc_v = EncodeCpgChunk(chunk_type, chunk_flags, record_count, payload,
                                         options.limits, chunk_scratch, error);
    if (enc_v != Verdict::kClean) {
      return enc_v;
    }
    const std::uint64_t offset = bytes_written;
    const Verdict emit_v = EmitBytes(chunk_scratch, error);
    if (emit_v != Verdict::kClean) {
      return emit_v;
    }
    if (chunk_type != static_cast<std::uint16_t>(CpgChunkType::kEofTrailer)) {
      ++total_chunks;
    }
    if (track_index) {
      CpgChunkIndexEntry idx;
      idx.chunk_offset = offset;
      idx.payload_len = static_cast<std::uint32_t>(payload.size());
      idx.record_count = record_count;
      idx.chunk_type = chunk_type;
      idx.chunk_flags = chunk_flags;
      idx.first_event_id = first_event_id;
      idx.last_event_id = last_event_id;
      chunk_index.push_back(idx);
    }
    return Verdict::kClean;
  }

  Verdict FlushActors(Diagnostic& error) {
    if (actor_buf.empty()) {
      return Verdict::kClean;
    }
    const Verdict v = WriteChunkInternal(static_cast<std::uint16_t>(CpgChunkType::kActorTable), 0U,
                                         actor_buf_count, actor_buf, 0ULL, 0ULL, error);
    if (v != Verdict::kClean) {
      return v;
    }
    actor_buf.clear();
    actor_buf_count = 0U;
    return Verdict::kClean;
  }

  Verdict FlushMetadata(Diagnostic& error) {
    if (metadata_buf.empty()) {
      return Verdict::kClean;
    }
    const Verdict v = WriteChunkInternal(static_cast<std::uint16_t>(CpgChunkType::kMetadata), 0U,
                                         metadata_buf_count, metadata_buf, 0ULL, 0ULL, error);
    if (v != Verdict::kClean) {
      return v;
    }
    metadata_buf.clear();
    metadata_buf_count = 0U;
    return Verdict::kClean;
  }

  Verdict FlushEvents(Diagnostic& error) {
    if (event_buf.empty()) {
      return Verdict::kClean;
    }
    const Verdict v =
        WriteChunkInternal(static_cast<std::uint16_t>(CpgChunkType::kEvents), 0U, event_buf_count,
                           event_buf, chunk_first_event_id, chunk_last_event_id, error);
    if (v != Verdict::kClean) {
      return v;
    }
    event_buf.clear();
    event_buf_count = 0U;
    chunk_first_event_id = 0ULL;
    chunk_last_event_id = 0ULL;
    return Verdict::kClean;
  }

  Verdict FlushAllBuffers(Diagnostic& error) {
    Verdict v = FlushActors(error);
    if (v != Verdict::kClean) {
      return v;
    }
    v = FlushMetadata(error);
    if (v != Verdict::kClean) {
      return v;
    }
    return FlushEvents(error);
  }

  Verdict CheckReady(Diagnostic& error) const {
    if (!open) {
      return SetError(Verdict::kMalformedInput, error, "writer_not_open", "writer is not open");
    }
    if (poisoned) {
      return SetError(Verdict::kInternalError, error, "writer_failed",
                      "writer encountered a previous fatal I/O error");
    }
    return Verdict::kClean;
  }

  Verdict InitCommon(const CpgWriterOptions& opts, Diagnostic& error) {
    if (opts.max_chunk_events == 0U) {
      return SetError(Verdict::kMalformedInput, error, "invalid_max_chunk_events",
                      "max_chunk_events must be >= 1");
    }
    if (opts.max_chunk_bytes == 0U) {
      return SetError(Verdict::kMalformedInput, error, "invalid_max_chunk_bytes",
                      "max_chunk_bytes must be >= 1");
    }
    std::array<std::uint8_t, 64U> hdr{};
    const Verdict enc_v = EncodeCpgFileHeader(opts.header, hdr, error);
    if (enc_v != Verdict::kClean) {
      return enc_v;
    }
    options = opts;
    bytes_written = 0ULL;
    total_events = 0ULL;
    total_gap_events = 0ULL;
    total_chunks = 0ULL;
    actor_entries_written = 0U;
    metadata_entries_written = 0U;
    event_buf.clear();
    event_buf_count = 0U;
    chunk_first_event_id = 0ULL;
    chunk_last_event_id = 0ULL;
    actor_buf.clear();
    actor_buf_count = 0U;
    metadata_buf.clear();
    metadata_buf_count = 0U;
    chunk_index.clear();
    poisoned = false;
    open = true;

    const Verdict emit_v = EmitBytes(hdr, error);
    if (emit_v != Verdict::kClean) {
      open = false;
      if (file_writer) {
        Diagnostic ignored;
        (void)file_writer->Close(ignored);
        file_writer.reset();
      }
      return emit_v;
    }
    return Verdict::kClean;
  }
};

CpgStreamWriter::CpgStreamWriter() : impl_(std::make_unique<Impl>()) {}
CpgStreamWriter::~CpgStreamWriter() = default;

Verdict CpgStreamWriter::OpenFile(const std::filesystem::path& path,
                                  const CpgWriterOptions& options, Diagnostic& error) {
  if (impl_->open) {
    return SetError(Verdict::kMalformedInput, error, "writer_already_open",
                    "writer is already open");
  }
  if (options.max_chunk_events == 0U) {
    return SetError(Verdict::kMalformedInput, error, "invalid_max_chunk_events",
                    "max_chunk_events must be >= 1");
  }
  if (options.max_chunk_bytes == 0U) {
    return SetError(Verdict::kMalformedInput, error, "invalid_max_chunk_bytes",
                    "max_chunk_bytes must be >= 1");
  }
  std::array<std::uint8_t, 64U> hdr{};
  const Verdict enc_v = EncodeCpgFileHeader(options.header, hdr, error);
  if (enc_v != Verdict::kClean) {
    return enc_v;
  }
  auto raw = std::make_unique<RawFileWriter>();
  const Verdict open_v = raw->Open(path, options.force_overwrite, error);
  if (open_v != Verdict::kClean) {
    return open_v;
  }
  impl_->write_cb = nullptr;
  impl_->flush_cb = nullptr;
  impl_->file_writer = std::move(raw);
  const Verdict init_v = impl_->InitCommon(options, error);
  if (init_v != Verdict::kClean) {
    impl_->file_writer.reset();
  }
  return init_v;
}

Verdict CpgStreamWriter::OpenCallback(WriteCallback write_cb, FlushCallback flush_cb,
                                      const CpgWriterOptions& options, Diagnostic& error) {
  if (impl_->open) {
    return SetError(Verdict::kMalformedInput, error, "writer_already_open",
                    "writer is already open");
  }
  if (!write_cb) {
    return SetError(Verdict::kMalformedInput, error, "invalid_write_callback",
                    "write callback must not be empty");
  }
  impl_->file_writer.reset();
  impl_->write_cb = std::move(write_cb);
  impl_->flush_cb = std::move(flush_cb);
  const Verdict init_v = impl_->InitCommon(options, error);
  if (init_v != Verdict::kClean) {
    impl_->write_cb = nullptr;
    impl_->flush_cb = nullptr;
  }
  return init_v;
}

Verdict CpgStreamWriter::WriteActorEntry(const CpgActorEntry& entry, Diagnostic& error) {
  const Verdict ready_v = impl_->CheckReady(error);
  if (ready_v != Verdict::kClean) {
    return ready_v;
  }
  if (entry.actor_id == 0ULL) {
    return SetError(Verdict::kMalformedInput, error, "invalid_actor_id",
                    "actor table entry actor_id must be >= 1");
  }
  if (entry.label.size() > impl_->options.limits.max_label_bytes ||
      entry.label.size() > static_cast<std::size_t>(std::numeric_limits<std::uint16_t>::max())) {
    return SetError(Verdict::kResourceExhaustion, error, "max_label_bytes_exceeded",
                    "actor label exceeds limits.max_label_bytes");
  }
  if (!ValidateUtf8NoControl(entry.label, "actor_label", error)) {
    return Verdict::kMalformedInput;
  }
  if (impl_->actor_entries_written >= impl_->options.limits.max_actors) {
    return SetError(Verdict::kResourceExhaustion, error, "max_actors_exceeded",
                    "actor table exceeds limits.max_actors");
  }

  const std::size_t entry_bytes = 8U + 2U + entry.label.size();
  const std::size_t max_payload = impl_->EffectiveMaxChunkPayload();
  if (entry_bytes > impl_->options.limits.max_payload_bytes ||
      (impl_->options.limits.max_chunk_bytes < kRftbChunkHeaderBytes + kRftbChunkCrcBytes) ||
      entry_bytes >
          impl_->options.limits.max_chunk_bytes - (kRftbChunkHeaderBytes + kRftbChunkCrcBytes)) {
    return SetError(Verdict::kResourceExhaustion, error, "max_chunk_bytes_exceeded",
                    "actor entry exceeds chunk size limits");
  }

  Verdict v = impl_->FlushMetadata(error);
  if (v != Verdict::kClean) {
    return v;
  }
  v = impl_->FlushEvents(error);
  if (v != Verdict::kClean) {
    return v;
  }
  if (!impl_->actor_buf.empty() && entry_bytes > max_payload - impl_->actor_buf.size()) {
    v = impl_->FlushActors(error);
    if (v != Verdict::kClean) {
      return v;
    }
  }
  AppendLe64(impl_->actor_buf, entry.actor_id);
  AppendLe16(impl_->actor_buf, static_cast<std::uint16_t>(entry.label.size()));
  for (const char ch : entry.label) {
    impl_->actor_buf.push_back(static_cast<std::uint8_t>(ch));
  }
  ++impl_->actor_buf_count;
  ++impl_->actor_entries_written;
  return Verdict::kClean;
}

Verdict CpgStreamWriter::WriteMetadataEntry(const CpgMetadataEntry& entry, Diagnostic& error) {
  const Verdict ready_v = impl_->CheckReady(error);
  if (ready_v != Verdict::kClean) {
    return ready_v;
  }
  if (entry.key.size() > impl_->options.limits.max_metadata_key_bytes ||
      entry.key.size() > static_cast<std::size_t>(std::numeric_limits<std::uint16_t>::max())) {
    return SetError(Verdict::kResourceExhaustion, error, "max_metadata_key_bytes_exceeded",
                    "metadata key exceeds limits.max_metadata_key_bytes");
  }
  if (entry.value.size() > impl_->options.limits.max_metadata_val_bytes ||
      entry.value.size() > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
    return SetError(Verdict::kResourceExhaustion, error, "max_metadata_val_bytes_exceeded",
                    "metadata value exceeds limits.max_metadata_val_bytes");
  }
  if (!ValidateUtf8NoControl(entry.key, "metadata_key", error)) {
    return Verdict::kMalformedInput;
  }
  if (impl_->metadata_entries_written >= impl_->options.limits.max_metadata_entries) {
    return SetError(Verdict::kResourceExhaustion, error, "max_metadata_entries_exceeded",
                    "metadata entries exceed limits.max_metadata_entries");
  }

  std::size_t entry_bytes = 2U + 4U;
  if (!CheckedAddSize(entry_bytes, entry.key.size(), entry_bytes) ||
      !CheckedAddSize(entry_bytes, entry.value.size(), entry_bytes)) {
    return SetError(Verdict::kResourceExhaustion, error, "metadata_size_overflow",
                    "metadata entry size overflow");
  }
  const std::size_t max_payload = impl_->EffectiveMaxChunkPayload();
  if (entry_bytes > impl_->options.limits.max_payload_bytes ||
      (impl_->options.limits.max_chunk_bytes < kRftbChunkHeaderBytes + kRftbChunkCrcBytes) ||
      entry_bytes >
          impl_->options.limits.max_chunk_bytes - (kRftbChunkHeaderBytes + kRftbChunkCrcBytes)) {
    return SetError(Verdict::kResourceExhaustion, error, "max_chunk_bytes_exceeded",
                    "metadata entry exceeds chunk size limits");
  }

  Verdict v = impl_->FlushActors(error);
  if (v != Verdict::kClean) {
    return v;
  }
  v = impl_->FlushEvents(error);
  if (v != Verdict::kClean) {
    return v;
  }
  if (!impl_->metadata_buf.empty() && entry_bytes > max_payload - impl_->metadata_buf.size()) {
    v = impl_->FlushMetadata(error);
    if (v != Verdict::kClean) {
      return v;
    }
  }
  AppendLe16(impl_->metadata_buf, static_cast<std::uint16_t>(entry.key.size()));
  for (const char ch : entry.key) {
    impl_->metadata_buf.push_back(static_cast<std::uint8_t>(ch));
  }
  AppendLe32(impl_->metadata_buf, static_cast<std::uint32_t>(entry.value.size()));
  impl_->metadata_buf.insert(impl_->metadata_buf.end(), entry.value.begin(), entry.value.end());
  ++impl_->metadata_buf_count;
  ++impl_->metadata_entries_written;
  return Verdict::kClean;
}

Verdict CpgStreamWriter::WriteEvent(const CpgEvent& event, Diagnostic& error) {
  const Verdict ready_v = impl_->CheckReady(error);
  if (ready_v != Verdict::kClean) {
    return ready_v;
  }
  if (impl_->total_events >= static_cast<std::uint64_t>(impl_->options.limits.max_events)) {
    return SetError(Verdict::kResourceExhaustion, error, "max_events_exceeded",
                    "event count exceeds limits.max_events", event.event_id);
  }
  const Verdict enc_v = EncodeCpgEventRecord(event, impl_->options.header.feature_flags,
                                             impl_->options.limits, impl_->record_scratch, error);
  if (enc_v != Verdict::kClean) {
    return enc_v;
  }
  const std::size_t body_len = impl_->record_scratch.size();
  std::size_t rec_size = 0U;
  if (!CheckedAddSize(kRftbEventLenPrefixBytes, body_len, rec_size)) {
    return SetError(Verdict::kResourceExhaustion, error, "record_size_overflow",
                    "event record size overflow", event.event_id);
  }
  const std::size_t framing = kRftbChunkHeaderBytes + kRftbChunkCrcBytes;
  if (rec_size > impl_->options.limits.max_payload_bytes ||
      impl_->options.limits.max_chunk_bytes < framing ||
      rec_size > impl_->options.limits.max_chunk_bytes - framing) {
    return SetError(Verdict::kResourceExhaustion, error, "max_chunk_bytes_exceeded",
                    "event record exceeds chunk payload limits", event.event_id);
  }

  Verdict v = impl_->FlushActors(error);
  if (v != Verdict::kClean) {
    return v;
  }
  v = impl_->FlushMetadata(error);
  if (v != Verdict::kClean) {
    return v;
  }

  const std::size_t max_payload = impl_->EffectiveMaxChunkPayload();
  if (!impl_->event_buf.empty() &&
      (static_cast<std::size_t>(impl_->event_buf_count) >= impl_->options.max_chunk_events ||
       rec_size > max_payload - impl_->event_buf.size())) {
    v = impl_->FlushEvents(error);
    if (v != Verdict::kClean) {
      return v;
    }
  }

  if (impl_->event_buf.empty()) {
    impl_->chunk_first_event_id = event.event_id;
  }
  impl_->chunk_last_event_id = event.event_id;
  AppendLe32(impl_->event_buf, static_cast<std::uint32_t>(body_len));
  impl_->event_buf.insert(impl_->event_buf.end(), impl_->record_scratch.begin(),
                          impl_->record_scratch.end());
  ++impl_->event_buf_count;
  ++impl_->total_events;
  if (event.kind == CpgEventKind::kDiscontinuityGap) {
    ++impl_->total_gap_events;
  }
  if (static_cast<std::size_t>(impl_->event_buf_count) >= impl_->options.max_chunk_events ||
      impl_->event_buf.size() >= max_payload) {
    return impl_->FlushEvents(error);
  }
  return Verdict::kClean;
}

Verdict CpgStreamWriter::WriteRawChunk(std::uint16_t chunk_type, std::uint16_t chunk_flags,
                                       std::uint32_t record_count,
                                       std::span<const std::uint8_t> payload, Diagnostic& error) {
  const Verdict ready_v = impl_->CheckReady(error);
  if (ready_v != Verdict::kClean) {
    return ready_v;
  }
  if (chunk_type == static_cast<std::uint16_t>(CpgChunkType::kEofTrailer)) {
    return SetError(Verdict::kMalformedInput, error, "reserved_chunk_type",
                    "kEofTrailer is written exclusively by Finalize()");
  }
  const Verdict flush_v = impl_->FlushAllBuffers(error);
  if (flush_v != Verdict::kClean) {
    return flush_v;
  }
  return impl_->WriteChunkInternal(chunk_type, chunk_flags, record_count, payload, 0ULL, 0ULL,
                                   error);
}

Verdict CpgStreamWriter::FlushPending(bool sync_storage, Diagnostic& error) {
  const Verdict ready_v = impl_->CheckReady(error);
  if (ready_v != Verdict::kClean) {
    return ready_v;
  }
  const Verdict flush_v = impl_->FlushAllBuffers(error);
  if (flush_v != Verdict::kClean) {
    return flush_v;
  }
  return impl_->CallFlush(sync_storage, error);
}

Verdict CpgStreamWriter::Finalize(bool sync_storage, Diagnostic& error) {
  const Verdict ready_v = impl_->CheckReady(error);
  if (ready_v != Verdict::kClean) {
    return ready_v;
  }
  Verdict v = impl_->FlushAllBuffers(error);
  if (v != Verdict::kClean) {
    return v;
  }

  std::uint64_t index_chunk_offset = 0ULL;
  if (impl_->options.write_index && !impl_->chunk_index.empty()) {
    std::vector<std::uint8_t> idx_payload;
    idx_payload.reserve(impl_->chunk_index.size() * kRftbIndexEntryBytes);
    for (const CpgChunkIndexEntry& entry : impl_->chunk_index) {
      AppendLe64(idx_payload, entry.chunk_offset);
      AppendLe32(idx_payload, entry.payload_len);
      AppendLe32(idx_payload, entry.record_count);
      AppendLe16(idx_payload, entry.chunk_type);
      AppendLe16(idx_payload, entry.chunk_flags);
      AppendLe64(idx_payload, entry.first_event_id);
      AppendLe64(idx_payload, entry.last_event_id);
      AppendLe32(idx_payload, 0U);
    }
    index_chunk_offset = impl_->bytes_written;
    v = impl_->WriteChunkInternal(static_cast<std::uint16_t>(CpgChunkType::kChunkIndex), 0U,
                                  static_cast<std::uint32_t>(impl_->chunk_index.size()),
                                  idx_payload, 0ULL, 0ULL, error);
    if (v != Verdict::kClean) {
      if (impl_->file_writer) {
        Diagnostic close_ignored;
        (void)impl_->file_writer->Close(close_ignored);
        impl_->file_writer.reset();
      }
      impl_->write_cb = nullptr;
      impl_->flush_cb = nullptr;
      impl_->poisoned = true;
      impl_->open = false;
      return v;
    }
  }

  const std::uint64_t trailer_offset = impl_->bytes_written;
  std::array<std::uint8_t, kRftbTrailerPayloadBytes> trailer_payload{};
  WriteLe64(trailer_payload.data() + 0U, impl_->total_events);
  WriteLe64(trailer_payload.data() + 8U, impl_->total_gap_events);
  WriteLe64(trailer_payload.data() + 16U, impl_->total_chunks);
  WriteLe64(trailer_payload.data() + 24U, index_chunk_offset);
  WriteLe64(trailer_payload.data() + 32U, trailer_offset);
  std::memcpy(trailer_payload.data() + 40U, kRftbEofMagic.data(), kRftbEofMagic.size());

  v = impl_->WriteChunkInternal(static_cast<std::uint16_t>(CpgChunkType::kEofTrailer), 0U, 0U,
                                trailer_payload, 0ULL, 0ULL, error);
  if (v != Verdict::kClean) {
    return v;
  }

  v = impl_->CallFlush(sync_storage, error);
  if (impl_->file_writer) {
    Diagnostic close_err;
    const Verdict close_v = impl_->file_writer->Close(close_err);
    impl_->file_writer.reset();
    if (v == Verdict::kClean && close_v != Verdict::kClean) {
      error = close_err;
      v = close_v;
    }
  }
  impl_->write_cb = nullptr;
  impl_->flush_cb = nullptr;
  impl_->open = false;
  return v;
}

bool CpgStreamWriter::IsOpen() const noexcept {
  return impl_->open;
}

std::uint64_t CpgStreamWriter::TotalEvents() const noexcept {
  return impl_->total_events;
}

std::uint64_t CpgStreamWriter::TotalGapEvents() const noexcept {
  return impl_->total_gap_events;
}

std::uint64_t CpgStreamWriter::TotalChunks() const noexcept {
  return impl_->total_chunks;
}

struct CpgStreamReader::Impl {
  enum class Mode : std::uint8_t {
    kUnset,
    kEvents,
    kChunks,
  };

  std::unique_ptr<std::ifstream> owned_stream;
  std::istream* stream = nullptr;
  CpgLimits limits{};
  bool validate_unique_ids = true;
  bool opened = false;
  bool eof_reached = false;
  Mode mode = Mode::kUnset;

  CpgFileHeader header{};
  CpgStreamSummary summary{};
  std::vector<CpgActorEntry> actors;
  std::vector<CpgMetadataEntry> metadata;
  std::vector<CpgChunkIndexEntry> chunk_index;
  std::optional<CpgEofTrailer> trailer;

  std::unique_ptr<CompactEventIdSet> seen_event_ids;
  std::unordered_map<ActorId, std::uint64_t> actor_last_seq;
  std::size_t non_zero_actor_count = 0U;
  std::unordered_map<ActorId, std::uint64_t> unique_actor_tracker;

  std::vector<CpgChunkIndexEntry> seen_chunks;
  bool seen_chunks_overflowed = false;
  std::uint64_t seen_index_offset = 0ULL;
  bool has_seen_index = false;
  std::uint64_t event_chunk_record_sum = 0ULL;

  std::vector<std::uint8_t> skip_buf;
  std::vector<std::uint8_t> event_chunk_payload;
  std::size_t event_chunk_pos = 0U;
  std::uint32_t event_chunk_record_count = 0U;
  std::uint32_t event_chunk_events_read = 0U;
  std::size_t current_seen_chunk_idx = std::numeric_limits<std::size_t>::max();
  bool has_current_event_chunk = false;

  void ResetState() {
    owned_stream.reset();
    stream = nullptr;
    opened = false;
    eof_reached = false;
    mode = Mode::kUnset;
    header = CpgFileHeader{};
    summary = CpgStreamSummary{};
    actors.clear();
    metadata.clear();
    chunk_index.clear();
    trailer.reset();
    seen_event_ids.reset();
    actor_last_seq.clear();
    non_zero_actor_count = 0U;
    unique_actor_tracker.clear();
    seen_chunks.clear();
    seen_chunks_overflowed = false;
    seen_index_offset = 0ULL;
    has_seen_index = false;
    event_chunk_record_sum = 0ULL;
    event_chunk_payload.clear();
    event_chunk_pos = 0U;
    event_chunk_record_count = 0U;
    event_chunk_events_read = 0U;
    current_seen_chunk_idx = std::numeric_limits<std::size_t>::max();
    has_current_event_chunk = false;
  }

  Verdict ReadBytes(std::uint8_t* dst, std::size_t count, std::size_t& out_got, Diagnostic& error) {
    out_got = 0U;
    if (count == 0U) {
      return Verdict::kClean;
    }
    if (static_cast<std::uint64_t>(count) > limits.max_file_bytes ||
        summary.bytes_read > limits.max_file_bytes - static_cast<std::uint64_t>(count)) {
      summary.eof_status = CpgEofStatus::kEofError;
      return SetError(Verdict::kResourceExhaustion, error, "max_file_bytes_exceeded",
                      "stream exceeds limits.max_file_bytes");
    }
    while (out_got < count) {
      const std::size_t slice = std::min<std::size_t>(count - out_got, kStreamReadSliceBytes);
      stream->read(reinterpret_cast<char*>(dst + out_got), static_cast<std::streamsize>(slice));
      const std::streamsize got = stream->gcount();
      if (got > 0) {
        const auto got_sz = static_cast<std::size_t>(got);
        out_got += got_sz;
        summary.bytes_read += static_cast<std::uint64_t>(got_sz);
      }
      if (stream->bad()) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kInternalError, error, "stream_read_error",
                        "I/O error while reading RFTB stream");
      }
      if (got < static_cast<std::streamsize>(slice)) {
        break;
      }
    }
    return Verdict::kClean;
  }

  Verdict ReadAndDecodeHeader(Diagnostic& error) {
    if (limits.max_header_bytes < kRftbHeaderBytes) {
      summary.eof_status = CpgEofStatus::kEofError;
      return SetError(Verdict::kMalformedInput, error, "invalid_header_limit",
                      "limits.max_header_bytes must be >= 64");
    }
    std::vector<std::uint8_t> hdr_buf(kRftbHeaderBytes, 0U);
    std::size_t got = 0U;
    Verdict v = ReadBytes(hdr_buf.data(), kRftbHeaderBytes, got, error);
    if (v != Verdict::kClean) {
      return v;
    }
    if (got < kRftbHeaderBytes) {
      summary.eof_status = CpgEofStatus::kEofTruncatedMidRecord;
      return SetError(Verdict::kMalformedInput, error, "truncated_header",
                      "stream ended before 64-byte RFTB header completed");
    }
    if (!std::equal(kRftbMagic.begin(), kRftbMagic.end(), hdr_buf.begin())) {
      summary.eof_status = CpgEofStatus::kEofError;
      return SetError(Verdict::kMalformedInput, error, "invalid_magic",
                      "missing RFTB magic header");
    }
    const std::uint16_t format_minor = ReadLe16(hdr_buf.data() + 6U);
    const std::uint16_t header_len = ReadLe16(hdr_buf.data() + 12U);
    if (format_minor > 0U && header_len > kRftbHeaderBytes) {
      if (static_cast<std::size_t>(header_len) > limits.max_header_bytes) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kResourceExhaustion, error, "max_header_bytes_exceeded",
                        "RFTB header_len exceeds limits.max_header_bytes");
      }
      const std::size_t extra = static_cast<std::size_t>(header_len) - kRftbHeaderBytes;
      hdr_buf.resize(header_len);
      std::size_t extra_got = 0U;
      v = ReadBytes(hdr_buf.data() + kRftbHeaderBytes, extra, extra_got, error);
      if (v != Verdict::kClean) {
        return v;
      }
      if (extra_got < extra) {
        summary.eof_status = CpgEofStatus::kEofTruncatedMidRecord;
        return SetError(Verdict::kMalformedInput, error, "truncated_header",
                        "stream ended inside extended RFTB header");
      }
    }

    v = DecodeCpgFileHeader(hdr_buf, header, limits, error);
    if (v != Verdict::kClean) {
      summary.eof_status = CpgEofStatus::kEofError;
      return v;
    }
    if (validate_unique_ids) {
      seen_event_ids = std::make_unique<CompactEventIdSet>(limits.max_events);
    }
    opened = true;
    return Verdict::kClean;
  }

  Verdict RecordSeenChunk(const CpgChunkIndexEntry& entry) {
    if (!seen_chunks_overflowed) {
      if (seen_chunks.size() < limits.max_index_entries) {
        seen_chunks.push_back(entry);
      } else {
        seen_chunks_overflowed = true;
        seen_chunks.clear();
      }
    }
    return Verdict::kClean;
  }

  Verdict ParseActorTable(const CpgChunkHeader& hdr, const std::vector<std::uint8_t>& payload,
                          Diagnostic& error) {
    std::size_t pos = 0U;
    std::size_t remaining = payload.size();
    for (std::uint32_t i = 0U; i < hdr.record_count; ++i) {
      if (remaining < 10U) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "truncated_actor_entry",
                        "kActorTable payload truncated");
      }
      if (actors.size() >= limits.max_actors) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kResourceExhaustion, error, "max_actors_exceeded",
                        "kActorTable exceeds limits.max_actors");
      }
      const ActorId actor_id = ReadLe64(payload.data() + pos);
      const std::uint16_t label_len = ReadLe16(payload.data() + pos + 8U);
      pos += 10U;
      remaining -= 10U;
      if (actor_id == 0ULL) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "invalid_actor_id",
                        "kActorTable entry actor_id must be >= 1");
      }
      if (static_cast<std::size_t>(label_len) > limits.max_label_bytes) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kResourceExhaustion, error, "max_label_bytes_exceeded",
                        "actor label exceeds limits.max_label_bytes");
      }
      if (static_cast<std::size_t>(label_len) > remaining) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "truncated_actor_label",
                        "kActorTable label truncated");
      }
      std::string label(reinterpret_cast<const char*>(payload.data() + pos), label_len);
      if (!ValidateUtf8NoControl(label, "actor_label", error)) {
        summary.eof_status = CpgEofStatus::kEofError;
        return Verdict::kMalformedInput;
      }
      pos += label_len;
      remaining -= label_len;
      actors.push_back(CpgActorEntry{actor_id, std::move(label)});
    }
    if (remaining != 0U) {
      summary.eof_status = CpgEofStatus::kEofError;
      return SetError(Verdict::kMalformedInput, error, "trailing_actor_table_bytes",
                      "kActorTable payload has trailing bytes");
    }
    return Verdict::kClean;
  }

  Verdict ParseMetadata(const CpgChunkHeader& hdr, const std::vector<std::uint8_t>& payload,
                        Diagnostic& error) {
    std::size_t pos = 0U;
    std::size_t remaining = payload.size();
    for (std::uint32_t i = 0U; i < hdr.record_count; ++i) {
      if (remaining < 2U) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "truncated_metadata_entry",
                        "kMetadata payload truncated");
      }
      if (metadata.size() >= limits.max_metadata_entries) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kResourceExhaustion, error, "max_metadata_entries_exceeded",
                        "kMetadata exceeds limits.max_metadata_entries");
      }
      const std::uint16_t key_len = ReadLe16(payload.data() + pos);
      pos += 2U;
      remaining -= 2U;
      if (static_cast<std::size_t>(key_len) > limits.max_metadata_key_bytes) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kResourceExhaustion, error, "max_metadata_key_bytes_exceeded",
                        "metadata key exceeds limits.max_metadata_key_bytes");
      }
      if (static_cast<std::size_t>(key_len) > remaining) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "truncated_metadata_key",
                        "kMetadata key truncated");
      }
      std::string key(reinterpret_cast<const char*>(payload.data() + pos), key_len);
      if (!ValidateUtf8NoControl(key, "metadata_key", error)) {
        summary.eof_status = CpgEofStatus::kEofError;
        return Verdict::kMalformedInput;
      }
      pos += key_len;
      remaining -= key_len;
      if (remaining < 4U) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "truncated_metadata_val_len",
                        "kMetadata value length truncated");
      }
      const std::uint32_t val_len = ReadLe32(payload.data() + pos);
      pos += 4U;
      remaining -= 4U;
      if (static_cast<std::size_t>(val_len) > limits.max_metadata_val_bytes) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kResourceExhaustion, error, "max_metadata_val_bytes_exceeded",
                        "metadata value exceeds limits.max_metadata_val_bytes");
      }
      if (static_cast<std::size_t>(val_len) > remaining) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "truncated_metadata_val",
                        "kMetadata value truncated");
      }
      std::vector<std::uint8_t> value(payload.begin() + static_cast<std::ptrdiff_t>(pos),
                                      payload.begin() + static_cast<std::ptrdiff_t>(pos + val_len));
      pos += val_len;
      remaining -= val_len;
      metadata.push_back(CpgMetadataEntry{std::move(key), std::move(value)});
    }
    if (remaining != 0U) {
      summary.eof_status = CpgEofStatus::kEofError;
      return SetError(Verdict::kMalformedInput, error, "trailing_metadata_bytes",
                      "kMetadata payload has trailing bytes");
    }
    return Verdict::kClean;
  }

  Verdict ParseChunkIndex(const CpgChunkHeader& hdr, std::uint64_t index_offset,
                          const std::vector<std::uint8_t>& payload, bool verify_event_ids,
                          Diagnostic& error) {
    if (has_seen_index) {
      summary.eof_status = CpgEofStatus::kEofError;
      return SetError(Verdict::kMalformedInput, error, "duplicate_chunk_index",
                      "stream contains more than one kChunkIndex chunk");
    }
    if (static_cast<std::size_t>(hdr.record_count) > limits.max_index_entries) {
      summary.eof_status = CpgEofStatus::kEofError;
      return SetError(Verdict::kResourceExhaustion, error, "max_index_entries_exceeded",
                      "kChunkIndex record_count exceeds limits.max_index_entries");
    }
    if ((payload.size() % kRftbIndexEntryBytes) != 0U ||
        (payload.size() / kRftbIndexEntryBytes) != static_cast<std::size_t>(hdr.record_count)) {
      summary.eof_status = CpgEofStatus::kEofError;
      return SetError(Verdict::kMalformedInput, error, "invalid_chunk_index_size",
                      "kChunkIndex payload_len does not equal record_count * 40");
    }

    std::vector<CpgChunkIndexEntry> parsed;
    parsed.reserve(hdr.record_count);
    std::uint64_t prev_offset = 0ULL;
    bool have_prev = false;
    std::size_t seen_cursor = 0U;

    for (std::uint32_t i = 0U; i < hdr.record_count; ++i) {
      const std::uint8_t* ep = payload.data() + static_cast<std::size_t>(i) * kRftbIndexEntryBytes;
      CpgChunkIndexEntry entry;
      entry.chunk_offset = ReadLe64(ep + 0U);
      entry.payload_len = ReadLe32(ep + 8U);
      entry.record_count = ReadLe32(ep + 12U);
      entry.chunk_type = ReadLe16(ep + 16U);
      entry.chunk_flags = ReadLe16(ep + 18U);
      entry.first_event_id = ReadLe64(ep + 20U);
      entry.last_event_id = ReadLe64(ep + 28U);
      const std::uint32_t reserved = ReadLe32(ep + 36U);
      if (reserved != 0U) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "nonzero_index_reserved",
                        "kChunkIndex reserved field must be 0");
      }
      if (entry.chunk_offset < static_cast<std::uint64_t>(header.header_len) ||
          entry.chunk_offset >= index_offset) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "invalid_index_offset",
                        "kChunkIndex entry offset out of bounds");
      }
      if (have_prev && entry.chunk_offset <= prev_offset) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "non_monotonic_index_offset",
                        "kChunkIndex offsets must strictly increase");
      }
      prev_offset = entry.chunk_offset;
      have_prev = true;

      if (!seen_chunks_overflowed) {
        while (seen_cursor < seen_chunks.size() &&
               seen_chunks[seen_cursor].chunk_offset < entry.chunk_offset) {
          ++seen_cursor;
        }
        if (seen_cursor >= seen_chunks.size() ||
            seen_chunks[seen_cursor].chunk_offset != entry.chunk_offset ||
            seen_chunks[seen_cursor].payload_len != entry.payload_len ||
            seen_chunks[seen_cursor].record_count != entry.record_count ||
            seen_chunks[seen_cursor].chunk_type != entry.chunk_type ||
            seen_chunks[seen_cursor].chunk_flags != entry.chunk_flags) {
          summary.eof_status = CpgEofStatus::kEofError;
          return SetError(Verdict::kMalformedInput, error, "chunk_index_mismatch",
                          "kChunkIndex entry does not match observed chunk header");
        }
        if (verify_event_ids &&
            entry.chunk_type == static_cast<std::uint16_t>(CpgChunkType::kEvents) &&
            (seen_chunks[seen_cursor].first_event_id != entry.first_event_id ||
             seen_chunks[seen_cursor].last_event_id != entry.last_event_id)) {
          summary.eof_status = CpgEofStatus::kEofError;
          return SetError(Verdict::kMalformedInput, error, "chunk_index_event_id_mismatch",
                          "kChunkIndex event ID bounds do not match chunk events");
        }
        ++seen_cursor;
      }
      parsed.push_back(entry);
    }

    has_seen_index = true;
    seen_index_offset = index_offset;
    chunk_index = std::move(parsed);
    return Verdict::kClean;
  }

  Verdict ReadNextRawChunk(CpgChunkHeader& out_header, std::vector<std::uint8_t>& out_payload,
                           std::uint64_t& out_chunk_offset, bool& out_skipped_optional,
                           CpgReadStatus& status, Diagnostic& error) {
    out_skipped_optional = false;
    out_payload.clear();
    if (eof_reached) {
      status = CpgReadStatus::kEndOfFile;
      return Verdict::kClean;
    }

    out_chunk_offset = summary.bytes_read;
    std::array<std::uint8_t, kRftbChunkHeaderBytes> ch_buf{};
    std::size_t got = 0U;
    Verdict v = ReadBytes(ch_buf.data(), kRftbChunkHeaderBytes, got, error);
    if (v != Verdict::kClean) {
      return v;
    }
    if (got == 0U) {
      summary.eof_status = CpgEofStatus::kEofTruncatedCleanBoundary;
      eof_reached = true;
      status = CpgReadStatus::kEndOfFile;
      return Verdict::kClean;
    }
    if (got < kRftbChunkHeaderBytes) {
      summary.eof_status = CpgEofStatus::kEofTruncatedMidRecord;
      return SetError(Verdict::kMalformedInput, error, "truncated_chunk_header",
                      "stream ended inside 16-byte chunk header");
    }

    CpgChunkHeader ch;
    ch.chunk_type = ReadLe16(ch_buf.data() + 0U);
    ch.chunk_flags = ReadLe16(ch_buf.data() + 2U);
    ch.payload_len = ReadLe32(ch_buf.data() + 4U);
    ch.record_count = ReadLe32(ch_buf.data() + 8U);
    ch.reserved = ReadLe32(ch_buf.data() + 12U);

    const std::size_t framing = kRftbChunkHeaderBytes + kRftbChunkCrcBytes;
    if (static_cast<std::size_t>(ch.payload_len) > limits.max_payload_bytes ||
        limits.max_chunk_bytes < framing ||
        static_cast<std::size_t>(ch.payload_len) > limits.max_chunk_bytes - framing) {
      summary.eof_status = CpgEofStatus::kEofError;
      return SetError(Verdict::kResourceExhaustion, error, "max_payload_bytes_exceeded",
                      "chunk payload exceeds configured size limits");
    }

    const bool known = IsKnownChunkType(ch.chunk_type);
    if (known) {
      if ((ch.chunk_flags & static_cast<std::uint16_t>(~kKnownChunkFlagsMask)) != 0U) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "invalid_chunk_flags",
                        "known chunk type contains unknown chunk_flags bits");
      }
      if (ch.reserved != 0U) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "nonzero_chunk_reserved",
                        "known chunk type must have reserved == 0");
      }
    } else if ((ch.chunk_flags & kRftbChunkFlagOptional) == 0U) {
      summary.eof_status = CpgEofStatus::kEofError;
      return SetError(Verdict::kMalformedInput, error, "unknown_mandatory_chunk",
                      "encountered unknown chunk type without kRftbChunkFlagOptional");
    } else {
      // Stream-skip unknown optional chunk payload in a fixed 64 KiB buffer.
      if (skip_buf.size() != kSkipBufferBytes) {
        skip_buf.assign(kSkipBufferBytes, 0U);
      }
      std::uint32_t crc = CpgUpdateCrc32c(0U, ch_buf);
      std::size_t remaining = static_cast<std::size_t>(ch.payload_len);
      while (remaining > 0U) {
        const std::size_t slice = std::min<std::size_t>(remaining, skip_buf.size());
        std::size_t chunk_got = 0U;
        v = ReadBytes(skip_buf.data(), slice, chunk_got, error);
        if (v != Verdict::kClean) {
          return v;
        }
        if (chunk_got < slice) {
          summary.eof_status = CpgEofStatus::kEofTruncatedMidRecord;
          return SetError(Verdict::kMalformedInput, error, "truncated_chunk_payload",
                          "stream ended inside optional chunk payload");
        }
        crc = CpgUpdateCrc32c(crc, std::span<const std::uint8_t>(skip_buf.data(), chunk_got));
        remaining -= chunk_got;
      }
      std::array<std::uint8_t, kRftbChunkCrcBytes> crc_buf{};
      std::size_t crc_got = 0U;
      v = ReadBytes(crc_buf.data(), crc_buf.size(), crc_got, error);
      if (v != Verdict::kClean) {
        return v;
      }
      if (crc_got < crc_buf.size()) {
        summary.eof_status = CpgEofStatus::kEofTruncatedMidRecord;
        return SetError(Verdict::kMalformedInput, error, "truncated_chunk_crc",
                        "stream ended inside optional chunk CRC32C trailer");
      }
      if (crc != ReadLe32(crc_buf.data())) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "chunk_crc_mismatch",
                        "optional chunk CRC32C verification failed");
      }
      ++summary.total_chunks;
      ++summary.unknown_optional_chunks_skipped;
      (void)RecordSeenChunk(CpgChunkIndexEntry{out_chunk_offset, ch.payload_len, ch.record_count,
                                               ch.chunk_type, ch.chunk_flags, 0ULL, 0ULL});
      out_header = ch;
      out_skipped_optional = true;
      status = CpgReadStatus::kChunk;
      return Verdict::kClean;
    }

    if (ch.chunk_type == static_cast<std::uint16_t>(CpgChunkType::kEofTrailer)) {
      if (ch.chunk_flags != 0U || ch.payload_len != kRftbTrailerPayloadBytes ||
          ch.record_count != 0U) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "invalid_eof_trailer",
                        "kEofTrailer header fields are invalid");
      }
    }

    // Grow out_payload incrementally so a tiny truncated file declaring a huge
    // payload_len does not trigger an upfront max_payload_bytes allocation.
    std::size_t remaining = static_cast<std::size_t>(ch.payload_len);
    std::array<std::uint8_t, 4096U> chunk_tmp{};
    while (remaining > 0U) {
      const std::size_t want = std::min<std::size_t>(remaining, chunk_tmp.size());
      std::size_t pay_got = 0U;
      v = ReadBytes(chunk_tmp.data(), want, pay_got, error);
      if (v != Verdict::kClean) {
        return v;
      }
      if (pay_got < want) {
        summary.eof_status = CpgEofStatus::kEofTruncatedMidRecord;
        return SetError(Verdict::kMalformedInput, error, "truncated_chunk_payload",
                        "stream ended inside chunk payload");
      }
      out_payload.insert(out_payload.end(), chunk_tmp.data(), chunk_tmp.data() + pay_got);
      remaining -= pay_got;
    }

    std::array<std::uint8_t, kRftbChunkCrcBytes> crc_buf{};
    std::size_t crc_got = 0U;
    v = ReadBytes(crc_buf.data(), crc_buf.size(), crc_got, error);
    if (v != Verdict::kClean) {
      return v;
    }
    if (crc_got < crc_buf.size()) {
      summary.eof_status = CpgEofStatus::kEofTruncatedMidRecord;
      return SetError(Verdict::kMalformedInput, error, "truncated_chunk_crc",
                      "stream ended inside chunk CRC32C trailer");
    }

    std::uint32_t crc = CpgUpdateCrc32c(0U, ch_buf);
    crc = CpgUpdateCrc32c(crc, out_payload);
    if (crc != ReadLe32(crc_buf.data())) {
      summary.eof_status = CpgEofStatus::kEofError;
      return SetError(Verdict::kMalformedInput, error, "chunk_crc_mismatch",
                      "chunk CRC32C verification failed");
    }

    if (ch.chunk_type == static_cast<std::uint16_t>(CpgChunkType::kEofTrailer)) {
      if (!std::equal(kRftbEofMagic.begin(), kRftbEofMagic.end(), out_payload.data() + 40U)) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "invalid_eof_magic",
                        "kEofTrailer missing RFTE magic");
      }
      CpgEofTrailer tr;
      tr.total_events = ReadLe64(out_payload.data() + 0U);
      tr.total_gap_events = ReadLe64(out_payload.data() + 8U);
      tr.total_chunks = ReadLe64(out_payload.data() + 16U);
      tr.index_chunk_offset = ReadLe64(out_payload.data() + 24U);
      tr.trailer_offset = ReadLe64(out_payload.data() + 32U);

      if (tr.trailer_offset != out_chunk_offset) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "trailer_offset_mismatch",
                        "kEofTrailer trailer_offset does not match actual offset");
      }
      if (tr.total_chunks != summary.total_chunks) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "trailer_chunk_count_mismatch",
                        "kEofTrailer total_chunks does not match chunks read");
      }
      if (tr.index_chunk_offset != seen_index_offset) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "trailer_index_offset_mismatch",
                        "kEofTrailer index_chunk_offset does not match observed kChunkIndex");
      }
      if (mode == Mode::kEvents) {
        if (tr.total_events != summary.total_events ||
            tr.total_gap_events != summary.total_gap_events) {
          summary.eof_status = CpgEofStatus::kEofError;
          return SetError(Verdict::kMalformedInput, error, "trailer_event_count_mismatch",
                          "kEofTrailer event counters do not match decoded events");
        }
      } else {
        if (tr.total_events != event_chunk_record_sum) {
          summary.eof_status = CpgEofStatus::kEofError;
          return SetError(Verdict::kMalformedInput, error, "trailer_event_count_mismatch",
                          "kEofTrailer total_events does not match kEvents record_count sum");
        }
      }

      // Reject any trailing bytes after kEofTrailer.
      char trailing = 0;
      stream->read(&trailing, 1);
      if (stream->bad()) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kInternalError, error, "stream_read_error",
                        "I/O error checking for trailing bytes after kEofTrailer");
      }
      if (stream->gcount() > 0) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "trailing_bytes_after_eof_trailer",
                        "unexpected trailing bytes after kEofTrailer");
      }

      trailer = tr;
      summary.eof_status = CpgEofStatus::kEofComplete;
      eof_reached = true;
      out_header = ch;
      out_payload.clear();
      status = CpgReadStatus::kEndOfFile;
      return Verdict::kClean;
    }

    ++summary.total_chunks;
    if (ch.chunk_type == static_cast<std::uint16_t>(CpgChunkType::kEvents)) {
      ++summary.event_chunks;
      std::uint64_t next_sum = 0ULL;
      if (!CheckedAddU64(event_chunk_record_sum, static_cast<std::uint64_t>(ch.record_count),
                         next_sum)) {
        summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kResourceExhaustion, error, "event_count_overflow",
                        "sum of chunk record_count overflowed uint64");
      }
      event_chunk_record_sum = next_sum;
    }

    out_header = ch;
    status = CpgReadStatus::kChunk;
    return Verdict::kClean;
  }
};

CpgStreamReader::CpgStreamReader() : impl_(std::make_unique<Impl>()) {}
CpgStreamReader::~CpgStreamReader() = default;

Verdict CpgStreamReader::OpenFile(const std::filesystem::path& path, const CpgLimits& limits,
                                  bool validate_unique_ids, Diagnostic* error) {
  impl_->ResetState();
  impl_->limits = limits;
  impl_->validate_unique_ids = validate_unique_ids;

  Diagnostic local_err;
  Diagnostic& err_ref = error != nullptr ? *error : local_err;

  std::error_code ec;
  const auto status = std::filesystem::status(path, ec);
  if (ec || !std::filesystem::exists(status)) {
    impl_->summary.eof_status = CpgEofStatus::kEofError;
    return SetError(Verdict::kMalformedInput, err_ref, "file_not_found",
                    "trace file does not exist: " + PathToUtf8(path));
  }
  if (!std::filesystem::is_regular_file(status)) {
    impl_->summary.eof_status = CpgEofStatus::kEofError;
    return SetError(Verdict::kMalformedInput, err_ref, "not_regular_file",
                    "trace path is not a regular file: " + PathToUtf8(path));
  }
  const std::uintmax_t file_size = std::filesystem::file_size(path, ec);
  if (ec) {
    impl_->summary.eof_status = CpgEofStatus::kEofError;
    return SetError(Verdict::kInternalError, err_ref, "stat_failed",
                    "failed to stat trace file: " + PathToUtf8(path));
  }
  if (file_size > static_cast<std::uintmax_t>(limits.max_file_bytes)) {
    impl_->summary.eof_status = CpgEofStatus::kEofError;
    return SetError(Verdict::kResourceExhaustion, err_ref, "max_file_bytes_exceeded",
                    "trace file exceeds limits.max_file_bytes");
  }

  auto ifs = std::make_unique<std::ifstream>(path, std::ios::binary);
  if (!ifs->is_open()) {
    impl_->summary.eof_status = CpgEofStatus::kEofError;
    return SetError(Verdict::kMalformedInput, err_ref, "file_open_failed",
                    "failed to open trace file: " + PathToUtf8(path));
  }
  impl_->owned_stream = std::move(ifs);
  impl_->stream = impl_->owned_stream.get();
  return impl_->ReadAndDecodeHeader(err_ref);
}

Verdict CpgStreamReader::OpenStream(std::istream& stream, const CpgLimits& limits,
                                    bool validate_unique_ids, Diagnostic* error) {
  impl_->ResetState();
  impl_->limits = limits;
  impl_->validate_unique_ids = validate_unique_ids;
  impl_->stream = &stream;

  Diagnostic local_err;
  Diagnostic& err_ref = error != nullptr ? *error : local_err;
  return impl_->ReadAndDecodeHeader(err_ref);
}

Verdict CpgStreamReader::NextEvent(CpgEvent& out, CpgReadStatus& status, Diagnostic& error) {
  if (!impl_->opened) {
    return SetError(Verdict::kMalformedInput, error, "reader_not_open", "reader is not open");
  }
  if (impl_->mode == Impl::Mode::kChunks) {
    return SetError(Verdict::kMalformedInput, error, "interleaved_reader_mode",
                    "cannot call NextEvent() after NextChunk()");
  }
  impl_->mode = Impl::Mode::kEvents;

  while (true) {
    if (impl_->has_current_event_chunk) {
      if (impl_->event_chunk_events_read < impl_->event_chunk_record_count) {
        const std::size_t remaining = impl_->event_chunk_payload.size() - impl_->event_chunk_pos;
        if (remaining < kRftbEventLenPrefixBytes) {
          impl_->summary.eof_status = CpgEofStatus::kEofError;
          return SetError(Verdict::kMalformedInput, error, "truncated_event_len",
                          "kEvents chunk ended before next record_len prefix");
        }
        const std::uint32_t record_len =
            ReadLe32(impl_->event_chunk_payload.data() + impl_->event_chunk_pos);
        impl_->event_chunk_pos += kRftbEventLenPrefixBytes;
        const std::size_t body_avail = impl_->event_chunk_payload.size() - impl_->event_chunk_pos;
        if (record_len < kRftbEventFixedBodyBytes) {
          impl_->summary.eof_status = CpgEofStatus::kEofError;
          return SetError(Verdict::kMalformedInput, error, "invalid_event_len",
                          "event record_len must be >= 48");
        }
        if (static_cast<std::size_t>(record_len) > impl_->limits.max_record_bytes) {
          impl_->summary.eof_status = CpgEofStatus::kEofError;
          return SetError(Verdict::kResourceExhaustion, error, "max_record_bytes_exceeded",
                          "event record_len exceeds limits.max_record_bytes");
        }
        if (static_cast<std::size_t>(record_len) > body_avail) {
          impl_->summary.eof_status = CpgEofStatus::kEofError;
          return SetError(Verdict::kMalformedInput, error, "truncated_event_body",
                          "kEvents chunk ended inside event record body");
        }

        if (impl_->summary.total_events >= static_cast<std::uint64_t>(impl_->limits.max_events)) {
          impl_->summary.eof_status = CpgEofStatus::kEofError;
          return SetError(Verdict::kResourceExhaustion, error, "max_events_exceeded",
                          "stream exceeds limits.max_events");
        }

        CpgEvent ev;
        const std::span<const std::uint8_t> body(
            impl_->event_chunk_payload.data() + impl_->event_chunk_pos, record_len);
        const Verdict dec_v =
            DecodeCpgEventRecord(body, impl_->header.feature_flags, impl_->limits, ev, error);
        if (dec_v != Verdict::kClean) {
          impl_->summary.eof_status = CpgEofStatus::kEofError;
          return dec_v;
        }
        impl_->event_chunk_pos += record_len;

        if (impl_->validate_unique_ids) {
          if (!impl_->seen_event_ids->Insert(ev.event_id)) {
            impl_->summary.eof_status = CpgEofStatus::kEofError;
            return SetError(Verdict::kMalformedInput, error, "duplicate_event_id",
                            "duplicate event_id encountered in stream", ev.event_id);
          }
          const auto ait = impl_->actor_last_seq.find(ev.actor_id);
          if (ait == impl_->actor_last_seq.end()) {
            if (ev.actor_id != 0ULL && impl_->non_zero_actor_count >= impl_->limits.max_actors) {
              impl_->summary.eof_status = CpgEofStatus::kEofError;
              return SetError(Verdict::kResourceExhaustion, error, "max_actors_exceeded",
                              "unique actors exceed limits.max_actors", ev.event_id);
            }
            const std::uint64_t expected_first = 1ULL;
            if (ev.kind == CpgEventKind::kDiscontinuityGap) {
              if (ev.gap->first_dropped_seq != expected_first) {
                impl_->summary.eof_status = CpgEofStatus::kEofError;
                return SetError(Verdict::kMalformedInput, error, "non_contiguous_actor_seq",
                                "initial gap event must begin at seq 1", ev.event_id);
              }
            } else if (ev.seq_in_actor != expected_first) {
              impl_->summary.eof_status = CpgEofStatus::kEofError;
              return SetError(Verdict::kMalformedInput, error, "non_contiguous_actor_seq",
                              "initial actor event must have seq_in_actor == 1", ev.event_id);
            }
            impl_->actor_last_seq.emplace(ev.actor_id, ev.seq_in_actor);
            if (ev.actor_id != 0ULL) {
              ++impl_->non_zero_actor_count;
            }
            impl_->summary.unique_actors = static_cast<std::uint64_t>(impl_->actor_last_seq.size());
          } else {
            const std::uint64_t prev_seq = ait->second;
            if (prev_seq == std::numeric_limits<std::uint64_t>::max()) {
              impl_->summary.eof_status = CpgEofStatus::kEofError;
              return SetError(Verdict::kMalformedInput, error, "actor_seq_overflow",
                              "actor sequence number exceeded uint64 range", ev.event_id);
            }
            const std::uint64_t expected_next = prev_seq + 1ULL;
            if (ev.kind == CpgEventKind::kDiscontinuityGap) {
              if (ev.gap->first_dropped_seq != expected_next) {
                impl_->summary.eof_status = CpgEofStatus::kEofError;
                return SetError(Verdict::kMalformedInput, error, "non_contiguous_actor_seq",
                                "gap first_dropped_seq must equal prev_seq + 1", ev.event_id);
              }
            } else if (ev.seq_in_actor != expected_next) {
              impl_->summary.eof_status = CpgEofStatus::kEofError;
              return SetError(Verdict::kMalformedInput, error, "non_contiguous_actor_seq",
                              "seq_in_actor must equal prev_seq + 1", ev.event_id);
            }
            ait->second = ev.seq_in_actor;
          }
        } else {
          if (impl_->unique_actor_tracker.find(ev.actor_id) == impl_->unique_actor_tracker.end() &&
              impl_->unique_actor_tracker.size() < impl_->limits.max_actors) {
            impl_->unique_actor_tracker.emplace(ev.actor_id, ev.seq_in_actor);
            impl_->summary.unique_actors =
                static_cast<std::uint64_t>(impl_->unique_actor_tracker.size());
          }
        }

        if (impl_->current_seen_chunk_idx < impl_->seen_chunks.size()) {
          CpgChunkIndexEntry& idx = impl_->seen_chunks[impl_->current_seen_chunk_idx];
          if (impl_->event_chunk_events_read == 0U) {
            idx.first_event_id = ev.event_id;
          }
          idx.last_event_id = ev.event_id;
        }

        ++impl_->event_chunk_events_read;
        ++impl_->summary.total_events;
        if (ev.kind == CpgEventKind::kDiscontinuityGap) {
          ++impl_->summary.total_gap_events;
          std::uint64_t next_dropped = 0ULL;
          if (!CheckedAddU64(impl_->summary.total_dropped_events, ev.gap->dropped_count,
                             next_dropped)) {
            impl_->summary.eof_status = CpgEofStatus::kEofError;
            return SetError(Verdict::kResourceExhaustion, error, "dropped_count_overflow",
                            "total dropped events overflowed uint64", ev.event_id);
          }
          impl_->summary.total_dropped_events = next_dropped;
        }

        out = std::move(ev);
        status = CpgReadStatus::kEvent;
        return Verdict::kClean;
      }

      if (impl_->event_chunk_pos != impl_->event_chunk_payload.size()) {
        impl_->summary.eof_status = CpgEofStatus::kEofError;
        return SetError(Verdict::kMalformedInput, error, "trailing_bytes_in_events_chunk",
                        "kEvents chunk has trailing bytes after record_count events");
      }
      impl_->has_current_event_chunk = false;
      impl_->event_chunk_payload.clear();
      impl_->event_chunk_pos = 0U;
      impl_->event_chunk_record_count = 0U;
      impl_->event_chunk_events_read = 0U;
      impl_->current_seen_chunk_idx = std::numeric_limits<std::size_t>::max();
    }

    CpgChunkHeader ch{};
    std::vector<std::uint8_t> payload;
    std::uint64_t chunk_offset = 0ULL;
    bool skipped = false;
    CpgReadStatus chunk_status = CpgReadStatus::kChunk;
    const Verdict cv =
        impl_->ReadNextRawChunk(ch, payload, chunk_offset, skipped, chunk_status, error);
    if (cv != Verdict::kClean) {
      return cv;
    }
    if (chunk_status == CpgReadStatus::kEndOfFile) {
      status = CpgReadStatus::kEndOfFile;
      return Verdict::kClean;
    }
    if (skipped) {
      continue;
    }

    if (ch.chunk_type == static_cast<std::uint16_t>(CpgChunkType::kEvents)) {
      const std::size_t seen_idx = impl_->seen_chunks_overflowed
                                       ? std::numeric_limits<std::size_t>::max()
                                       : impl_->seen_chunks.size();
      (void)impl_->RecordSeenChunk(CpgChunkIndexEntry{chunk_offset, ch.payload_len, ch.record_count,
                                                      ch.chunk_type, ch.chunk_flags, 0ULL, 0ULL});
      impl_->current_seen_chunk_idx =
          (!impl_->seen_chunks_overflowed && seen_idx < impl_->seen_chunks.size())
              ? seen_idx
              : std::numeric_limits<std::size_t>::max();
      impl_->event_chunk_payload = std::move(payload);
      impl_->event_chunk_pos = 0U;
      impl_->event_chunk_record_count = ch.record_count;
      impl_->event_chunk_events_read = 0U;
      impl_->has_current_event_chunk = true;
    } else if (ch.chunk_type == static_cast<std::uint16_t>(CpgChunkType::kActorTable)) {
      const Verdict pv = impl_->ParseActorTable(ch, payload, error);
      if (pv != Verdict::kClean) {
        return pv;
      }
      (void)impl_->RecordSeenChunk(CpgChunkIndexEntry{chunk_offset, ch.payload_len, ch.record_count,
                                                      ch.chunk_type, ch.chunk_flags, 0ULL, 0ULL});
    } else if (ch.chunk_type == static_cast<std::uint16_t>(CpgChunkType::kMetadata)) {
      const Verdict pv = impl_->ParseMetadata(ch, payload, error);
      if (pv != Verdict::kClean) {
        return pv;
      }
      (void)impl_->RecordSeenChunk(CpgChunkIndexEntry{chunk_offset, ch.payload_len, ch.record_count,
                                                      ch.chunk_type, ch.chunk_flags, 0ULL, 0ULL});
    } else if (ch.chunk_type == static_cast<std::uint16_t>(CpgChunkType::kTraceContextTable)) {
      // Optional distributed trace-context chunk: record in seen_chunks so kChunkIndex
      // verification matches while NextEvent() streams events transparently.
      (void)impl_->RecordSeenChunk(CpgChunkIndexEntry{chunk_offset, ch.payload_len, ch.record_count,
                                                      ch.chunk_type, ch.chunk_flags, 0ULL, 0ULL});
    } else if (ch.chunk_type == static_cast<std::uint16_t>(CpgChunkType::kChunkIndex)) {
      const Verdict pv =
          impl_->ParseChunkIndex(ch, chunk_offset, payload, /*verify_event_ids=*/true, error);
      if (pv != Verdict::kClean) {
        return pv;
      }
    }
  }
}

Verdict CpgStreamReader::NextChunk(CpgChunkHeader& out_header,
                                   std::vector<std::uint8_t>& out_payload, CpgReadStatus& status,
                                   Diagnostic& error) {
  if (!impl_->opened) {
    return SetError(Verdict::kMalformedInput, error, "reader_not_open", "reader is not open");
  }
  if (impl_->mode == Impl::Mode::kEvents) {
    return SetError(Verdict::kMalformedInput, error, "interleaved_reader_mode",
                    "cannot call NextChunk() after NextEvent()");
  }
  impl_->mode = Impl::Mode::kChunks;

  std::uint64_t chunk_offset = 0ULL;
  bool skipped = false;
  const Verdict cv =
      impl_->ReadNextRawChunk(out_header, out_payload, chunk_offset, skipped, status, error);
  if (cv != Verdict::kClean || status == CpgReadStatus::kEndOfFile || skipped) {
    return cv;
  }

  if (out_header.chunk_type == static_cast<std::uint16_t>(CpgChunkType::kChunkIndex)) {
    const Verdict pv = impl_->ParseChunkIndex(out_header, chunk_offset, out_payload,
                                              /*verify_event_ids=*/false, error);
    if (pv != Verdict::kClean) {
      return pv;
    }
  } else {
    (void)impl_->RecordSeenChunk(CpgChunkIndexEntry{chunk_offset, out_header.payload_len,
                                                    out_header.record_count, out_header.chunk_type,
                                                    out_header.chunk_flags, 0ULL, 0ULL});
  }
  return Verdict::kClean;
}

const CpgFileHeader& CpgStreamReader::Header() const noexcept {
  return impl_->header;
}

const CpgStreamSummary& CpgStreamReader::Summary() const noexcept {
  return impl_->summary;
}

const std::vector<CpgActorEntry>& CpgStreamReader::Actors() const noexcept {
  return impl_->actors;
}

const std::vector<CpgMetadataEntry>& CpgStreamReader::Metadata() const noexcept {
  return impl_->metadata;
}

const std::vector<CpgChunkIndexEntry>& CpgStreamReader::ChunkIndex() const noexcept {
  return impl_->chunk_index;
}

const std::optional<CpgEofTrailer>& CpgStreamReader::Trailer() const noexcept {
  return impl_->trailer;
}

CpgEofStatus CpgStreamReader::EofStatus() const noexcept {
  return impl_->summary.eof_status;
}

CpgDagValidationResult ValidateCpgDag(std::span<const CpgEvent> events, const CpgLimits& limits) {
  CpgDagValidationResult result;
  result.node_count = events.size();

  if (events.size() > limits.max_events) {
    result.verdict = SetError(Verdict::kResourceExhaustion, result.error, "max_events_exceeded",
                              "event count exceeds limits.max_events");
    return result;
  }
  if (events.empty()) {
    return result;
  }

  std::unordered_map<EventId, std::size_t> id_to_idx;
  id_to_idx.reserve(events.size());
  std::unordered_map<ActorId, std::vector<std::size_t>> actor_events;
  std::size_t non_zero_actors = 0U;
  std::vector<std::optional<VectorClock>> vector_clocks(events.size());
  std::vector<std::optional<IntervalTreeClock>> itc_clocks(events.size());

  // Pass 1: validate individual events, clock encodings, ID uniqueness, and gap presence.
  for (std::size_t i = 0U; i < events.size(); ++i) {
    const CpgEvent& ev = events[i];
    std::uint32_t event_flags_mask = 0U;
    if (ev.clock_tag == ClockTag::kVectorClock) {
      event_flags_mask = kRftbFeatVectorClock;
    } else if (ev.clock_tag == ClockTag::kIntervalTreeClock) {
      event_flags_mask = kRftbFeatIntervalTreeClock;
    }
    const Verdict ev_v = ValidateEventSemantics(ev, event_flags_mask, limits, &vector_clocks[i],
                                                &itc_clocks[i], result.error);
    if (ev_v != Verdict::kClean) {
      result.verdict = ev_v;
      return result;
    }
    if (ev.kind == CpgEventKind::kDiscontinuityGap) {
      result.has_gaps = true;
    }
    const bool inserted = id_to_idx.emplace(ev.event_id, i).second;
    if (!inserted) {
      result.verdict = SetError(Verdict::kInvalidHistory, result.error, "duplicate_event_id",
                                "duplicate event_id in trace", ev.event_id);
      return result;
    }
    auto [ait, actor_inserted] = actor_events.emplace(ev.actor_id, std::vector<std::size_t>{});
    if (actor_inserted && ev.actor_id != 0ULL) {
      if (non_zero_actors >= limits.max_actors) {
        result.verdict = SetError(Verdict::kResourceExhaustion, result.error, "max_actors_exceeded",
                                  "unique actor count exceeds limits.max_actors", ev.event_id);
        return result;
      }
      ++non_zero_actors;
    }
    ait->second.push_back(i);
  }

  std::vector<std::vector<std::size_t>> adj(events.size());
  std::vector<std::size_t> indegree(events.size(), 0U);

  // Pass 2a: per-actor sequence contiguity, gap contiguity, and intra-actor order edges.
  for (auto& [aid, indices] : actor_events) {
    (void)aid;
    std::sort(indices.begin(), indices.end(), [&](std::size_t a, std::size_t b) {
      if (events[a].seq_in_actor != events[b].seq_in_actor) {
        return events[a].seq_in_actor < events[b].seq_in_actor;
      }
      const bool ag = events[a].kind == CpgEventKind::kDiscontinuityGap;
      const bool bg = events[b].kind == CpgEventKind::kDiscontinuityGap;
      if (ag != bg) {
        return ag;
      }
      return a < b;
    });
    std::uint64_t expected_next = 1ULL;
    bool seq_exhausted = false;
    for (std::size_t pos = 0U; pos < indices.size(); ++pos) {
      const std::size_t idx = indices[pos];
      const CpgEvent& ev = events[idx];
      if (seq_exhausted) {
        result.verdict = SetError(Verdict::kInvalidHistory, result.error, "actor_seq_overflow",
                                  "actor sequence continued past uint64 max", ev.event_id);
        return result;
      }
      if (pos > 0U && ev.seq_in_actor == events[indices[pos - 1U]].seq_in_actor) {
        result.verdict = SetError(Verdict::kInvalidHistory, result.error, "duplicate_actor_seq",
                                  "duplicate seq_in_actor for actor", ev.event_id);
        return result;
      }
      if (ev.kind == CpgEventKind::kDiscontinuityGap) {
        if (ev.gap->first_dropped_seq != expected_next) {
          result.verdict =
              SetError(Verdict::kInvalidHistory, result.error, "actor_seq_discontinuity",
                       "gap first_dropped_seq does not match expected next sequence", ev.event_id);
          return result;
        }
      } else if (ev.seq_in_actor != expected_next) {
        result.verdict =
            SetError(Verdict::kInvalidHistory, result.error, "actor_seq_discontinuity",
                     "seq_in_actor does not match expected next sequence", ev.event_id);
        return result;
      }
      if (ev.seq_in_actor == std::numeric_limits<std::uint64_t>::max()) {
        seq_exhausted = true;
      } else {
        expected_next = ev.seq_in_actor + 1ULL;
      }
      if (pos > 0U) {
        const std::size_t prev_idx = indices[pos - 1U];
        const CpgEvent& prev_ev = events[prev_idx];
        if (prev_ev.clock_tag != ClockTag::kNone && prev_ev.clock_tag == ev.clock_tag) {
          bool monotonic = false;
          if (prev_ev.clock_tag == ClockTag::kVectorClock) {
            monotonic = VectorClock::HappensBefore(*vector_clocks[prev_idx], *vector_clocks[idx]);
          } else {
            monotonic = IntervalTreeClock::HappensBefore(*itc_clocks[prev_idx], *itc_clocks[idx]);
          }
          if (!monotonic) {
            result.verdict =
                SetError(Verdict::kInvalidHistory, result.error, "clock_order_violation",
                         "intra-actor event does not satisfy strict clock happens-before (u < v)",
                         ev.event_id);
            return result;
          }
        }
        adj[prev_idx].push_back(idx);
        ++indegree[idx];
      }
    }
  }

  // Pass 2b: causal_deps existence and clock-edge monotonicity.
  for (std::size_t v_idx = 0U; v_idx < events.size(); ++v_idx) {
    const CpgEvent& v = events[v_idx];
    for (const EventId dep_id : v.causal_deps) {
      const auto dit = id_to_idx.find(dep_id);
      if (dit == id_to_idx.end()) {
        result.missing_dep_with_trace_gap = result.has_gaps;
        result.verdict = SetError(
            Verdict::kInvalidHistory, result.error, "missing_causal_dep",
            "event references missing causal_dep event_id " + std::to_string(dep_id), v.event_id);
        return result;
      }
      const std::size_t u_idx = dit->second;
      const CpgEvent& u = events[u_idx];
      if (u.clock_tag != ClockTag::kNone && u.clock_tag == v.clock_tag) {
        bool monotonic = false;
        if (u.clock_tag == ClockTag::kVectorClock) {
          monotonic = VectorClock::HappensBefore(*vector_clocks[u_idx], *vector_clocks[v_idx]);
        } else {
          monotonic = IntervalTreeClock::HappensBefore(*itc_clocks[u_idx], *itc_clocks[v_idx]);
        }
        if (!monotonic) {
          result.verdict = SetError(
              Verdict::kInvalidHistory, result.error, "clock_order_violation",
              "causal dependency does not satisfy strict clock happens-before (u < v)", v.event_id);
          return result;
        }
      }
      adj[u_idx].push_back(v_idx);
      ++indegree[v_idx];
      ++result.edge_count;
    }
  }

  // Iterative Kahn topological sort (zero recursion).
  std::vector<std::size_t> queue;
  queue.reserve(events.size());
  for (std::size_t i = 0U; i < events.size(); ++i) {
    if (indegree[i] == 0U) {
      queue.push_back(i);
    }
  }
  std::size_t head = 0U;
  while (head < queue.size()) {
    const std::size_t cur = queue[head++];
    for (const std::size_t nxt : adj[cur]) {
      --indegree[nxt];
      if (indegree[nxt] == 0U) {
        queue.push_back(nxt);
      }
    }
  }
  if (queue.size() != events.size()) {
    EventId cycle_ev = 0ULL;
    for (std::size_t i = 0U; i < events.size(); ++i) {
      if (indegree[i] > 0U) {
        cycle_ev = events[i].event_id;
        break;
      }
    }
    result.verdict = SetError(Verdict::kInvalidHistory, result.error, "causal_cycle",
                              "causal graph contains a cycle", cycle_ev);
    return result;
  }

  return result;
}

CutCheckResult CheckConsistentCut(std::span<const CpgEvent> events,
                                  std::span<const EventId> cut_ids, const ItcLimits& itc_limits) {
  std::vector<CutEventView> views;
  views.reserve(events.size());
  const CpgLimits defaults;

  for (const CpgEvent& ev : events) {
    if (ev.event_id == 0ULL) {
      CutCheckResult err;
      err.status = CutStatus::kInconsistent;
      err.code = "invalid_event_id";
      err.message = "event_id must be >= 1";
      err.offending_event_id = ev.event_id;
      return err;
    }
    if (ev.actor_id == 0ULL && ev.kind != CpgEventKind::kMetadata) {
      CutCheckResult err;
      err.status = CutStatus::kInconsistent;
      err.code = "invalid_actor_id";
      err.message = "actor_id 0 is reserved for kMetadata events";
      err.offending_event_id = ev.event_id;
      return err;
    }
    if (ev.seq_in_actor == 0ULL) {
      CutCheckResult err;
      err.status = CutStatus::kInconsistent;
      err.code = "invalid_seq_in_actor";
      err.message = "seq_in_actor must be >= 1";
      err.offending_event_id = ev.event_id;
      return err;
    }
    if (ev.kind == CpgEventKind::kDiscontinuityGap) {
      if (!ev.gap.has_value()) {
        CutCheckResult err;
        err.status = CutStatus::kInconsistent;
        err.code = "missing_gap_metadata";
        err.message = "kDiscontinuityGap event must carry gap metadata";
        err.offending_event_id = ev.event_id;
        return err;
      }
      Diagnostic gap_err;
      if (ValidateGap(*ev.gap, ev.seq_in_actor, ev.event_id, gap_err) != Verdict::kClean) {
        CutCheckResult err;
        err.status = CutStatus::kInconsistent;
        err.code = gap_err.code;
        err.message = gap_err.message;
        err.offending_event_id = ev.event_id;
        return err;
      }
    } else if (ev.gap.has_value()) {
      CutCheckResult err;
      err.status = CutStatus::kInconsistent;
      err.code = "unexpected_gap_metadata";
      err.message = "non-gap event must not carry gap metadata";
      err.offending_event_id = ev.event_id;
      return err;
    }
    CutEventView view;
    view.event_id = ev.event_id;
    view.actor_id = ev.actor_id;
    view.seq_in_actor = ev.seq_in_actor;
    view.is_discontinuity_gap = (ev.kind == CpgEventKind::kDiscontinuityGap);
    view.first_dropped_seq = ev.gap.has_value() ? ev.gap->first_dropped_seq : 0ULL;
    view.causal_deps = ev.causal_deps;

    if (ev.clock_tag == ClockTag::kVectorClock) {
      VectorClock vc;
      const ClockStatus st = VectorClock::Decode(ev.clock_bytes, vc, defaults.max_actors);
      if (st != ClockStatus::kOk) {
        CutCheckResult err;
        err.status = CutStatus::kInconsistent;
        err.code = "invalid_clock";
        err.message = "failed to decode VectorClock: " + std::string(ToString(st));
        err.offending_event_id = ev.event_id;
        return err;
      }
      view.vector_clock = std::move(vc);
    } else if (ev.clock_tag == ClockTag::kIntervalTreeClock) {
      IntervalTreeClock itc;
      const ClockStatus st = IntervalTreeClock::Decode(ev.clock_bytes, itc, itc_limits);
      if (st != ClockStatus::kOk) {
        CutCheckResult err;
        err.status = CutStatus::kInconsistent;
        err.code = "invalid_clock";
        err.message = "failed to decode IntervalTreeClock: " + std::string(ToString(st));
        err.offending_event_id = ev.event_id;
        return err;
      }
      view.itc_clock = std::move(itc);
    } else if (!ev.clock_bytes.empty()) {
      CutCheckResult err;
      err.status = CutStatus::kInconsistent;
      err.code = "invalid_clock";
      err.message = "clock_bytes must be empty when clock_tag is kNone";
      err.offending_event_id = ev.event_id;
      return err;
    }

    views.push_back(std::move(view));
  }

  return IsConsistentCut(views, cut_ids);
}

}  // namespace replayfold
