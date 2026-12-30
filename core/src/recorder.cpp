#include "replayfold/recorder.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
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

constexpr std::size_t kMinRingCapacity = 2U;
constexpr std::size_t kMaxRingCapacity = 1048576U;
constexpr int kBlockSpinIters = 64;
constexpr int kSeqlockSpinIters = 64;

std::atomic<std::uint64_t> g_next_recorder_id{1ULL};

std::string PathToUtf8(const std::filesystem::path& path) {
  const std::u8string u8 = path.u8string();
  return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

Verdict SetError(Verdict verdict, Diagnostic& error, std::string code, std::string message) {
  error = Diagnostic{std::move(code), std::move(message), 0U, 0U, 0U};
  return verdict;
}

bool IsPowerOfTwo(std::size_t value) noexcept {
  return value >= 2U && (value & (value - 1U)) == 0U;
}

bool IsValidEventKind(CpgEventKind kind) noexcept {
  const auto raw = static_cast<std::uint8_t>(kind);
  return raw >= static_cast<std::uint8_t>(CpgEventKind::kOp) &&
         raw <= static_cast<std::uint8_t>(CpgEventKind::kTrigger);
}

bool IsValidClockTag(ClockTag tag) noexcept {
  const auto raw = static_cast<std::uint8_t>(tag);
  return raw <= static_cast<std::uint8_t>(ClockTag::kIntervalTreeClock);
}

bool IsValidDropReasonByte(std::uint8_t raw) noexcept {
  return raw >= static_cast<std::uint8_t>(DropReason::kRingFull) &&
         raw <= static_cast<std::uint8_t>(DropReason::kWindowWrapped);
}

// Zero-allocation strict RFC 3629 UTF-8 validator rejecting control chars (< 0x20 or 0x7F).
bool IsValidDescriptorNoAlloc(std::string_view text) noexcept {
  std::size_t i = 0U;
  const std::size_t n = text.size();
  while (i < n) {
    const auto b0 = static_cast<std::uint8_t>(text[i]);
    if (b0 < 0x80U) {
      if (b0 < 0x20U || b0 == 0x7FU) {
        return false;
      }
      ++i;
      continue;
    }
    if (b0 >= 0xC2U && b0 <= 0xDFU) {
      if (i + 1U >= n) {
        return false;
      }
      const auto b1 = static_cast<std::uint8_t>(text[i + 1U]);
      if ((b1 & 0xC0U) != 0x80U) {
        return false;
      }
      i += 2U;
      continue;
    }
    if (b0 >= 0xE0U && b0 <= 0xEFU) {
      if (i + 2U >= n) {
        return false;
      }
      const auto b1 = static_cast<std::uint8_t>(text[i + 1U]);
      const auto b2 = static_cast<std::uint8_t>(text[i + 2U]);
      if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U) {
        return false;
      }
      if (b0 == 0xE0U && b1 < 0xA0U) {
        return false;  // overlong
      }
      if (b0 == 0xEDU && b1 >= 0xA0U) {
        return false;  // UTF-16 surrogate
      }
      i += 3U;
      continue;
    }
    if (b0 >= 0xF0U && b0 <= 0xF4U) {
      if (i + 3U >= n) {
        return false;
      }
      const auto b1 = static_cast<std::uint8_t>(text[i + 1U]);
      const auto b2 = static_cast<std::uint8_t>(text[i + 2U]);
      const auto b3 = static_cast<std::uint8_t>(text[i + 3U]);
      if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U || (b3 & 0xC0U) != 0x80U) {
        return false;
      }
      if (b0 == 0xF0U && b1 < 0x90U) {
        return false;  // overlong
      }
      if (b0 == 0xF4U && b1 >= 0x90U) {
        return false;  // > U+10FFFF
      }
      i += 4U;
      continue;
    }
    return false;
  }
  return true;
}

DropReason MergeDropReason(DropReason existing, DropReason added) noexcept {
  if (existing == DropReason::kNone) {
    return added;
  }
  if (existing == added) {
    return existing;
  }
  return DropReason::kMixed;
}

void CopyToInline(std::uint8_t* dst, std::size_t& offset, const std::uint8_t* src,
                  std::size_t len) noexcept {
  if (len > 0U) {
    std::memcpy(dst + offset, src, len);
    offset += len;
  }
}

class FileCpgSink final : public CpgSink {
public:
  FileCpgSink() = default;
  ~FileCpgSink() override {
    Diagnostic ignored;
    (void)Close(ignored);
  }

  FileCpgSink(const FileCpgSink&) = delete;
  FileCpgSink& operator=(const FileCpgSink&) = delete;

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

  Verdict Write(std::span<const std::uint8_t> bytes, Diagnostic& error) override {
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

  Verdict Flush(bool sync_storage, Diagnostic& error) override {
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

  Verdict Close(Diagnostic& error) override {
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

// Fixed 512-byte slot: zero hot-path heap allocations.
// Inline bytes pack [op | clock | input | output | snapshot].
struct RingSlot {
  EventId event_id = 0ULL;
  std::uint64_t seq_in_actor = 0ULL;
  std::uint64_t gap_first_seq = 0ULL;
  std::uint64_t gap_last_seq = 0ULL;
  std::uint64_t gap_count = 0ULL;
  std::array<EventId, kRecorderMaxInlineDeps> deps{};
  std::uint16_t op_len = 0U;
  std::uint16_t clock_len = 0U;
  std::uint16_t input_len = 0U;
  std::uint16_t output_len = 0U;
  std::uint16_t snapshot_len = 0U;
  std::uint8_t dep_count = 0U;
  std::uint8_t kind = 0U;
  std::uint8_t event_flags = 0U;
  std::uint8_t clock_tag = 0U;
  std::uint8_t gap_reason = 0U;
  std::uint8_t has_gap = 0U;
  std::array<std::uint8_t, kRecorderMaxInlineBytes> inline_bytes{};
  std::array<std::uint8_t, 8U> reserved_pad{};
};

static_assert(sizeof(RingSlot) == 512U, "RingSlot must be exactly 512 bytes");

struct WakeState {
  std::mutex mutex;
  std::condition_variable cv;
  bool wake_flag = false;
  std::atomic<bool> consumer_sleeping{false};
};

void SignalWake(WakeState& wake) {
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (wake.consumer_sleeping.load(std::memory_order_relaxed)) {
    std::lock_guard<std::mutex> lock(wake.mutex);
    wake.wake_flag = true;
    wake.cv.notify_one();
  }
}

void ForceSignalWake(WakeState& wake) {
  std::lock_guard<std::mutex> lock(wake.mutex);
  wake.wake_flag = true;
  wake.cv.notify_one();
}

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct alignas(64) ProducerRing {
  // Immutable configuration cache line.
  const ActorId actor_id;
  const std::size_t capacity;
  const std::size_t mask;
  const std::size_t high_watermark;
  const std::unique_ptr<RingSlot[]> slots;

  // Producer hot cache line.
  alignas(64) std::atomic<std::uint64_t> head{0ULL};
  std::atomic<std::uint64_t> producer_in_flight{0ULL};
  std::atomic<std::uint64_t> produced{0ULL};
  std::atomic<std::uint64_t> dropped_ring_full{0ULL};
  std::atomic<std::uint64_t> dropped_oversize{0ULL};

  // Boehm C++20 UB-free atomic seqlock gap mailbox cache line.
  alignas(64) std::atomic<std::uint64_t> gap_ver{0ULL};
  std::atomic<std::uint64_t> gap_snap_head{0ULL};
  std::atomic<std::uint64_t> gap_first_seq{0ULL};
  std::atomic<std::uint64_t> gap_last_seq{0ULL};
  std::atomic<std::uint64_t> gap_count{0ULL};
  std::atomic<std::uint8_t> gap_reason{0U};

  // Consumer / lifecycle cache line.
  alignas(64) std::atomic<std::uint64_t> tail{0ULL};
  std::atomic<std::uint64_t> emitted_up_to_seq{0ULL};
  std::atomic<std::uint64_t> block_epoch{0ULL};
  std::atomic<bool> retired{false};
  std::atomic<bool> accepting{true};

  ProducerRing(ActorId id, std::size_t cap, std::size_t hw)
      : actor_id(id),
        capacity(cap),
        mask(cap - 1U),
        high_watermark(hw),
        slots(std::make_unique<RingSlot[]>(cap)) {}

  ProducerRing(const ProducerRing&) = delete;
  ProducerRing& operator=(const ProducerRing&) = delete;
};

#ifdef _MSC_VER
#pragma warning(pop)
#endif

struct ThreadRingHandle {
  std::shared_ptr<ProducerRing> ring;
  std::shared_ptr<WakeState> wake;
  std::uint64_t next_id = 0ULL;
  std::uint64_t id_block_end = 0ULL;
  std::uint64_t next_seq = 1ULL;
  std::uint64_t local_gap_first_seq = 0ULL;
  std::uint64_t local_gap_last_seq = 0ULL;
  std::uint64_t local_gap_count = 0ULL;
  DropReason local_gap_reason = DropReason::kNone;

  ThreadRingHandle() = default;
  ThreadRingHandle(ThreadRingHandle&&) noexcept = default;
  ThreadRingHandle& operator=(ThreadRingHandle&&) noexcept = default;
  ThreadRingHandle(const ThreadRingHandle&) = delete;
  ThreadRingHandle& operator=(const ThreadRingHandle&) = delete;

  ~ThreadRingHandle() {
    if (ring) {
      ring->retired.store(true, std::memory_order_release);
    }
    if (wake) {
      SignalWake(*wake);
    }
  }
};

struct ThreadLocalCache {
  std::vector<std::pair<std::uint64_t, ThreadRingHandle>> handles;

  ThreadRingHandle* Find(std::uint64_t recorder_id) noexcept {
    for (auto& [id, handle] : handles) {
      if (id == recorder_id) {
        return &handle;
      }
    }
    return nullptr;
  }

  void PruneStopped() {
    auto it = handles.begin();
    while (it != handles.end()) {
      if (!it->second.ring || !it->second.ring->accepting.load(std::memory_order_acquire)) {
        it = handles.erase(it);
      } else {
        ++it;
      }
    }
  }
};

ThreadLocalCache& GetTlsCache() {
  thread_local ThreadLocalCache cache;
  return cache;
}

class InFlightGuard {
public:
  explicit InFlightGuard(std::atomic<std::uint64_t>& flag) noexcept : flag_(flag) {
    flag_.store(1ULL, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
  }
  ~InFlightGuard() {
    flag_.store(0ULL, std::memory_order_release);
  }

  InFlightGuard(const InFlightGuard&) = delete;
  InFlightGuard& operator=(const InFlightGuard&) = delete;

private:
  std::atomic<std::uint64_t>& flag_;
};

void PublishGapSeqlock(ProducerRing& ring, std::uint64_t snap_head, std::uint64_t first_seq,
                       std::uint64_t last_seq, std::uint64_t count, DropReason reason) noexcept {
  const std::uint64_t ver = ring.gap_ver.load(std::memory_order_relaxed);
  ring.gap_ver.store(ver + 1ULL, std::memory_order_relaxed);  // odd
  std::atomic_thread_fence(std::memory_order_release);
  ring.gap_snap_head.store(snap_head, std::memory_order_relaxed);
  ring.gap_first_seq.store(first_seq, std::memory_order_relaxed);
  ring.gap_last_seq.store(last_seq, std::memory_order_relaxed);
  ring.gap_count.store(count, std::memory_order_relaxed);
  ring.gap_reason.store(static_cast<std::uint8_t>(reason), std::memory_order_relaxed);
  ring.gap_ver.store(ver + 2ULL, std::memory_order_release);  // even
}

struct GapSnapshot {
  bool valid = false;
  std::uint64_t first_seq = 0ULL;
  std::uint64_t last_seq = 0ULL;
  std::uint8_t reason = 0U;
};

GapSnapshot TryReadGapSeqlock(const ProducerRing& ring, std::uint64_t expected_head,
                              bool wait_if_torn) noexcept {
  GapSnapshot out;
  for (int attempt = 0;; ++attempt) {
    const std::uint64_t v1 = ring.gap_ver.load(std::memory_order_acquire);
    if ((v1 & 1ULL) == 0ULL) {
      const std::uint64_t snap_head = ring.gap_snap_head.load(std::memory_order_relaxed);
      const std::uint64_t first = ring.gap_first_seq.load(std::memory_order_relaxed);
      const std::uint64_t last = ring.gap_last_seq.load(std::memory_order_relaxed);
      const std::uint64_t count = ring.gap_count.load(std::memory_order_relaxed);
      const std::uint8_t reason = ring.gap_reason.load(std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_acquire);
      const std::uint64_t v2 = ring.gap_ver.load(std::memory_order_relaxed);
      if (v1 == v2) {
        if (v1 != 0ULL && count > 0ULL && snap_head == expected_head &&
            last > ring.emitted_up_to_seq.load(std::memory_order_relaxed) &&
            IsValidDropReasonByte(reason)) {
          out.valid = true;
          out.first_seq = first;
          out.last_seq = last;
          out.reason = reason;
        }
        return out;
      }
    }
    if (attempt >= kSeqlockSpinIters) {
      if (!wait_if_torn) {
        return out;
      }
      std::this_thread::yield();
    }
  }
}

void RecordLocalDrop(ThreadRingHandle& handle, DropReason reason,
                     std::uint64_t snap_head) noexcept {
  const std::uint64_t emitted = handle.ring->emitted_up_to_seq.load(std::memory_order_acquire);
  if (handle.local_gap_count > 0ULL && emitted >= handle.local_gap_last_seq) {
    handle.local_gap_first_seq = 0ULL;
    handle.local_gap_last_seq = 0ULL;
    handle.local_gap_count = 0ULL;
    handle.local_gap_reason = DropReason::kNone;
  }

  const std::uint64_t seq = handle.next_seq++;
  if (handle.local_gap_count == 0ULL) {
    handle.local_gap_first_seq = seq;
    handle.local_gap_reason = reason;
  } else {
    handle.local_gap_reason = MergeDropReason(handle.local_gap_reason, reason);
  }
  handle.local_gap_last_seq = seq;
  ++handle.local_gap_count;

  handle.ring->produced.fetch_add(1ULL, std::memory_order_relaxed);
  if (reason == DropReason::kRingFull) {
    handle.ring->dropped_ring_full.fetch_add(1ULL, std::memory_order_relaxed);
  } else {
    handle.ring->dropped_oversize.fetch_add(1ULL, std::memory_order_relaxed);
  }

  PublishGapSeqlock(*handle.ring, snap_head, handle.local_gap_first_seq, handle.local_gap_last_seq,
                    handle.local_gap_count, handle.local_gap_reason);
}

Verdict ValidateRecorderConfig(const RecorderConfig& config, Diagnostic& error) {
  constexpr std::uint64_t kMaxIdBlockSize = 1ULL << 20U;
  constexpr std::uint32_t kMaxFlushIntervalMs = 60000U;
  constexpr std::size_t kMinGapRecordBody = kRftbEventFixedBodyBytes + kRftbGapBlockBytes;
  constexpr std::size_t kMinGapFramedRecord = kRftbEventLenPrefixBytes + kMinGapRecordBody;
  constexpr std::size_t kMinGapChunkBytes =
      kRftbChunkHeaderBytes + kRftbChunkCrcBytes + kMinGapFramedRecord;

  if (!IsPowerOfTwo(config.ring_capacity) || config.ring_capacity < kMinRingCapacity ||
      config.ring_capacity > kMaxRingCapacity) {
    return SetError(Verdict::kMalformedInput, error, "invalid_ring_capacity",
                    "ring_capacity must be a power of 2 in [2, 1048576]");
  }
  if (config.high_watermark_percent == 0U || config.high_watermark_percent > 100U) {
    return SetError(Verdict::kMalformedInput, error, "invalid_high_watermark",
                    "high_watermark_percent must be in [1, 100]");
  }
  if (config.id_block_size == 0ULL || config.id_block_size > kMaxIdBlockSize) {
    return SetError(Verdict::kMalformedInput, error, "invalid_id_block_size",
                    "id_block_size must be in [1, 1048576]");
  }
  if (config.flush_interval_ms > kMaxFlushIntervalMs) {
    return SetError(Verdict::kMalformedInput, error, "invalid_flush_interval",
                    "flush_interval_ms must be <= 60000");
  }
  if (config.drain_batch_size == 0U) {
    return SetError(Verdict::kMalformedInput, error, "invalid_drain_batch_size",
                    "drain_batch_size must be >= 1");
  }
  if (config.max_chunk_events == 0U) {
    return SetError(Verdict::kMalformedInput, error, "invalid_max_chunk_events",
                    "max_chunk_events must be >= 1");
  }
  if (config.max_chunk_bytes < kMinGapFramedRecord) {
    return SetError(Verdict::kMalformedInput, error, "invalid_max_chunk_bytes",
                    "max_chunk_bytes must be >= 84 to fit a discontinuity gap record");
  }
  if (config.cpg_limits.max_record_bytes < kMinGapRecordBody ||
      config.cpg_limits.max_payload_bytes < kMinGapFramedRecord ||
      config.cpg_limits.max_chunk_bytes < kMinGapChunkBytes) {
    return SetError(Verdict::kMalformedInput, error, "invalid_cpg_limits",
                    "cpg_limits must fit at least one discontinuity gap record (80/84/104 bytes)");
  }
  const std::uint32_t unknown_mandatory =
      config.feature_flags & kRftbMandatoryFeatureMask & ~kRftbKnownMandatoryFeatures;
  if (unknown_mandatory != 0U) {
    return SetError(Verdict::kMalformedInput, error, "unknown_mandatory_feature",
                    "feature_flags contains unknown mandatory bits");
  }
  return Verdict::kClean;
}

}  // namespace

std::string_view ToString(BackpressurePolicy policy) noexcept {
  switch (policy) {
    case BackpressurePolicy::kBlock:
      return "block";
    case BackpressurePolicy::kDropWithMarker:
      return "drop_with_marker";
    case BackpressurePolicy::kFlushAsync:
      return "flush_async";
  }
  return "unknown";
}

std::string_view ToString(OversizePolicy policy) noexcept {
  switch (policy) {
    case OversizePolicy::kDropWithMarker:
      return "drop_with_marker";
    case OversizePolicy::kTruncateWithFlag:
      return "truncate_with_flag";
  }
  return "unknown";
}

std::string_view ToString(RecordStatus status) noexcept {
  switch (status) {
    case RecordStatus::kOk:
      return "ok";
    case RecordStatus::kDroppedRingFull:
      return "dropped_ring_full";
    case RecordStatus::kDroppedOversize:
      return "dropped_oversize";
    case RecordStatus::kStopped:
      return "stopped";
    case RecordStatus::kConsumerError:
      return "consumer_error";
    case RecordStatus::kInvalidInput:
      return "invalid_input";
  }
  return "unknown";
}

struct Recorder::Impl {
  const std::uint64_t recorder_id;
  const RecorderConfig config;
  const std::size_t high_watermark_slots;
  std::shared_ptr<CpgSink> sink;
  std::shared_ptr<WakeState> wake;
  CpgStreamWriter writer;

  std::atomic<std::uint64_t> next_id_block{1ULL};
  std::atomic<bool> stop_requested{false};
  std::atomic<bool> consumer_failed{false};
  std::atomic<bool> running{false};
  std::atomic<std::uint64_t> consumer_io_errors{0ULL};
  std::atomic<std::uint64_t> delivered_events_atomic{0ULL};
  std::atomic<std::uint64_t> delivered_gap_events_atomic{0ULL};
  std::atomic<std::uint64_t> chunks_written_atomic{0ULL};

  // Lock ordering (strict DAG):
  //   stop_mutex -> wake->mutex
  //   stop_mutex -> reg_mutex -> stats_mutex
  //   wake->mutex -> reg_mutex -> stats_mutex
  //   wake->mutex -> flush_mutex
  //   error_mutex, init_mutex, stats_mutex, flush_mutex are leaf locks.
  // Never call ForceSignalWake/SignalWake while holding flush_mutex or reg_mutex.
  mutable std::mutex stop_mutex;
  bool stop_done = false;
  Verdict stop_verdict = Verdict::kClean;
  Diagnostic stop_error;

  mutable std::mutex reg_mutex;
  ActorId next_actor_id = 1ULL;
  std::vector<std::shared_ptr<ProducerRing>> pending_rings;
  std::vector<std::shared_ptr<ProducerRing>> all_rings;

  mutable std::mutex stats_mutex;
  std::uint64_t reclaimed_produced = 0ULL;
  std::uint64_t reclaimed_dropped_ring_full = 0ULL;
  std::uint64_t reclaimed_dropped_oversize = 0ULL;
  std::uint64_t reclaimed_threads = 0ULL;

  std::mutex flush_mutex;
  std::condition_variable flush_cv;
  std::uint64_t flush_requested_seq = 0ULL;
  std::uint64_t flush_completed_seq = 0ULL;
  bool flush_sync_requested = false;
  bool consumer_exited = false;

  mutable std::mutex error_mutex;
  bool has_first_error = false;
  Verdict first_error_verdict = Verdict::kClean;
  Diagnostic first_error_diag;

  std::mutex init_mutex;
  std::condition_variable init_cv;
  bool init_done = false;
  Verdict init_verdict = Verdict::kClean;
  Diagnostic init_error;
  CpgWriterOptions writer_options{};

  // Consumer-only state.
  std::vector<std::shared_ptr<ProducerRing>> live_rings;
  std::uint64_t consumer_next_id = 0ULL;
  std::uint64_t consumer_id_block_end = 0ULL;
  CpgEvent event_scratch;

  struct OptionalChunkItem {
    std::uint16_t chunk_type = 0U;
    std::uint32_t record_count = 0U;
    std::vector<std::uint8_t> payload;
  };
  std::mutex optional_chunks_mutex;  // strict leaf lock
  std::vector<OptionalChunkItem> optional_chunks;
  std::thread consumer_thread;

  Impl(RecorderConfig cfg, std::shared_ptr<CpgSink> out_sink)
      : recorder_id(g_next_recorder_id.fetch_add(1ULL, std::memory_order_relaxed)),
        config(std::move(cfg)),
        high_watermark_slots(std::max<std::size_t>(
            1U,
            static_cast<std::size_t>((static_cast<std::uint64_t>(config.ring_capacity) *
                                      static_cast<std::uint64_t>(config.high_watermark_percent)) /
                                     100ULL))),
        sink(std::move(out_sink)),
        wake(std::make_shared<WakeState>()) {}

  void RecordFatalError(Verdict verdict, const Diagnostic& diag) {
    bool wake_producers = false;
    {
      std::lock_guard<std::mutex> lock(error_mutex);
      if (!has_first_error) {
        has_first_error = true;
        first_error_verdict = verdict;
        first_error_diag = diag;
        wake_producers = true;
      }
    }
    consumer_io_errors.fetch_add(1ULL, std::memory_order_relaxed);
    consumer_failed.store(true, std::memory_order_release);
    if (wake_producers) {
      std::lock_guard<std::mutex> rlock(reg_mutex);
      for (const auto& ring : all_rings) {
        ring->block_epoch.fetch_add(1ULL, std::memory_order_acq_rel);
        ring->block_epoch.notify_all();
      }
    }
  }

  Verdict GetLastError(Diagnostic& out_err) const {
    std::lock_guard<std::mutex> lock(error_mutex);
    if (has_first_error) {
      out_err = first_error_diag;
      return first_error_verdict;
    }
    out_err = Diagnostic{};
    return Verdict::kClean;
  }

  bool AllocateIdBlock(std::uint64_t& next_id, std::uint64_t& block_end) noexcept {
    const std::uint64_t block = config.id_block_size;
    std::uint64_t base = next_id_block.load(std::memory_order_relaxed);
    while (true) {
      if (base == 0ULL || base == std::numeric_limits<std::uint64_t>::max()) {
        return false;
      }
      const std::uint64_t avail = std::numeric_limits<std::uint64_t>::max() - base;
      const std::uint64_t grant = std::min(avail, block);
      if (grant == 0ULL) {
        return false;
      }
      const std::uint64_t desired = base + grant;
      if (next_id_block.compare_exchange_weak(base, desired, std::memory_order_relaxed,
                                              std::memory_order_relaxed)) {
        next_id = base;
        block_end = desired;
        return true;
      }
    }
  }

  EventId NextConsumerEventId() noexcept {
    if (consumer_next_id >= consumer_id_block_end) {
      if (!AllocateIdBlock(consumer_next_id, consumer_id_block_end)) {
        return 0ULL;
      }
    }
    return consumer_next_id++;
  }

  ThreadRingHandle* GetOrRegisterHandle() {
    ThreadLocalCache& cache = GetTlsCache();
    if (ThreadRingHandle* existing = cache.Find(recorder_id); existing != nullptr) {
      return existing;
    }
    cache.PruneStopped();

    std::shared_ptr<ProducerRing> ring;
    {
      std::lock_guard<std::mutex> lock(reg_mutex);
      if (stop_requested.load(std::memory_order_acquire)) {
        return nullptr;
      }
      const ActorId actor_id = next_actor_id++;
      ring = std::make_shared<ProducerRing>(actor_id, config.ring_capacity, high_watermark_slots);
      pending_rings.push_back(ring);
      all_rings.push_back(ring);
    }

    ThreadRingHandle handle;
    handle.ring = std::move(ring);
    handle.wake = wake;
    if (!AllocateIdBlock(handle.next_id, handle.id_block_end)) {
      handle.ring->retired.store(true, std::memory_order_release);
      return nullptr;
    }
    cache.handles.emplace_back(recorder_id, std::move(handle));
    return &cache.handles.back().second;
  }

  void UpdateWriterCounters() noexcept {
    delivered_events_atomic.store(writer.TotalEvents(), std::memory_order_relaxed);
    delivered_gap_events_atomic.store(writer.TotalGapEvents(), std::memory_order_relaxed);
    chunks_written_atomic.store(writer.TotalChunks(), std::memory_order_relaxed);
  }

  bool EmitTrimmedGap(ProducerRing& ring, std::uint64_t first_seq, std::uint64_t last_seq,
                      std::uint8_t raw_reason) {
    const std::uint64_t emitted = ring.emitted_up_to_seq.load(std::memory_order_relaxed);
    if (emitted == std::numeric_limits<std::uint64_t>::max()) {
      return true;
    }
    const std::uint64_t trimmed_first =
        std::max<std::uint64_t>(first_seq, emitted + std::uint64_t{1});
    if (trimmed_first > last_seq) {
      return true;
    }
    if (!IsValidDropReasonByte(raw_reason)) {
      Diagnostic diag{"invalid_gap_reason", "internal invalid gap drop reason", 0U, 0U, 0U};
      RecordFatalError(Verdict::kInternalError, diag);
      return false;
    }
    const EventId gap_id = NextConsumerEventId();
    if (gap_id == 0ULL) {
      Diagnostic diag{"event_id_exhausted", "exhausted uint64 event_id space", 0U, 0U, 0U};
      RecordFatalError(Verdict::kResourceExhaustion, diag);
      return false;
    }

    CpgEvent& ev = event_scratch;
    ev.event_id = gap_id;
    ev.actor_id = ring.actor_id;
    ev.seq_in_actor = last_seq;
    ev.kind = CpgEventKind::kDiscontinuityGap;
    ev.event_flags = 0U;
    ev.clock_tag = ClockTag::kNone;
    ev.gap = CpgGapMetadata{last_seq - trimmed_first + 1ULL, trimmed_first, last_seq,
                            static_cast<DropReason>(raw_reason)};
    ev.causal_deps.clear();
    ev.clock_bytes.clear();
    ev.op_descriptor.clear();
    ev.input_bytes.clear();
    ev.output_bytes.clear();
    ev.state_snapshot_bytes.clear();

    Diagnostic err;
    const Verdict v = writer.WriteEvent(ev, err);
    if (v != Verdict::kClean) {
      RecordFatalError(v, err);
      return false;
    }
    ring.emitted_up_to_seq.store(last_seq, std::memory_order_release);
    UpdateWriterCounters();
    return true;
  }

  bool EmitSlot(ProducerRing& ring, const RingSlot& slot) {
    if (slot.has_gap != 0U) {
      if (!EmitTrimmedGap(ring, slot.gap_first_seq, slot.gap_last_seq, slot.gap_reason)) {
        return false;
      }
    }

    CpgEvent& ev = event_scratch;
    ev.event_id = slot.event_id;
    ev.actor_id = ring.actor_id;
    ev.seq_in_actor = slot.seq_in_actor;
    ev.kind = static_cast<CpgEventKind>(slot.kind);
    ev.event_flags = slot.event_flags;
    ev.clock_tag = static_cast<ClockTag>(slot.clock_tag);
    ev.gap.reset();

    ev.causal_deps.assign(slot.deps.begin(), slot.deps.begin() + slot.dep_count);

    std::size_t off = 0U;
    ev.op_descriptor.assign(reinterpret_cast<const char*>(slot.inline_bytes.data() + off),
                            slot.op_len);
    off += slot.op_len;
    ev.clock_bytes.assign(slot.inline_bytes.data() + off,
                          slot.inline_bytes.data() + off + slot.clock_len);
    off += slot.clock_len;
    ev.input_bytes.assign(slot.inline_bytes.data() + off,
                          slot.inline_bytes.data() + off + slot.input_len);
    off += slot.input_len;
    ev.output_bytes.assign(slot.inline_bytes.data() + off,
                           slot.inline_bytes.data() + off + slot.output_len);
    off += slot.output_len;
    ev.state_snapshot_bytes.assign(slot.inline_bytes.data() + off,
                                   slot.inline_bytes.data() + off + slot.snapshot_len);

    Diagnostic err;
    const Verdict v = writer.WriteEvent(ev, err);
    if (v != Verdict::kClean) {
      RecordFatalError(v, err);
      return false;
    }
    ring.emitted_up_to_seq.store(slot.seq_in_actor, std::memory_order_release);
    UpdateWriterCounters();
    return true;
  }

  void IngestPendingRings() {
    std::lock_guard<std::mutex> lock(reg_mutex);
    if (pending_rings.empty()) {
      return;
    }
    for (auto& ring : pending_rings) {
      live_rings.push_back(std::move(ring));
    }
    pending_rings.clear();
  }

  bool HasPendingWork() const noexcept {
    for (const auto& ring : live_rings) {
      const std::uint64_t tail = ring->tail.load(std::memory_order_relaxed);
      const std::uint64_t head = ring->head.load(std::memory_order_acquire);
      if (tail != head) {
        return true;
      }
      if (ring->retired.load(std::memory_order_acquire)) {
        return true;
      }
      const std::uint64_t gv = ring->gap_ver.load(std::memory_order_acquire);
      if ((gv & 1ULL) != 0ULL) {
        return true;
      }
      if (gv != 0ULL && ring->gap_snap_head.load(std::memory_order_relaxed) == head &&
          ring->gap_last_seq.load(std::memory_order_relaxed) >
              ring->emitted_up_to_seq.load(std::memory_order_relaxed)) {
        return true;
      }
    }
    return false;
  }

  bool DrainRing(ProducerRing& ring, std::uint64_t target_head, std::size_t max_items,
                 bool drain_gap, bool wait_if_torn) {
    std::uint64_t tail = ring.tail.load(std::memory_order_relaxed);
    std::size_t drained = 0U;
    while (tail != target_head && drained < max_items) {
      const RingSlot& slot = ring.slots[static_cast<std::size_t>(tail) & ring.mask];
      if (!EmitSlot(ring, slot)) {
        return false;
      }
      ++tail;
      ++drained;
    }
    if (drained > 0U) {
      ring.tail.store(tail, std::memory_order_release);
      if (config.backpressure == BackpressurePolicy::kBlock) {
        ring.block_epoch.fetch_add(1ULL, std::memory_order_acq_rel);
        ring.block_epoch.notify_all();
      }
    }
    if (drain_gap) {
      const std::uint64_t head_now = ring.head.load(std::memory_order_acquire);
      if (tail == head_now) {
        const GapSnapshot snap = TryReadGapSeqlock(ring, head_now, wait_if_torn);
        if (snap.valid) {
          if (!EmitTrimmedGap(ring, snap.first_seq, snap.last_seq, snap.reason)) {
            return false;
          }
        }
      }
    }
    return true;
  }

  void ReclaimRingLocked(std::shared_ptr<ProducerRing>& ring) {
    // Caller must NOT hold reg_mutex or stats_mutex.
    std::lock_guard<std::mutex> rlock(reg_mutex);
    {
      std::lock_guard<std::mutex> slock(stats_mutex);
      reclaimed_produced += ring->produced.load(std::memory_order_relaxed);
      reclaimed_dropped_ring_full += ring->dropped_ring_full.load(std::memory_order_relaxed);
      reclaimed_dropped_oversize += ring->dropped_oversize.load(std::memory_order_relaxed);
      ++reclaimed_threads;
    }
    const auto it = std::find(all_rings.begin(), all_rings.end(), ring);
    if (it != all_rings.end()) {
      all_rings.erase(it);
    }
  }

  void WaitForProducerIdle(ProducerRing& ring) noexcept {
    // Pair with InFlightGuard's seq_cst fence before reading accepting=false (C++20 Dekker).
    std::atomic_thread_fence(std::memory_order_seq_cst);
    for (int spin = 0; spin < kSeqlockSpinIters; ++spin) {
      if (ring.producer_in_flight.load(std::memory_order_acquire) == 0ULL) {
        return;
      }
    }
    while (ring.producer_in_flight.load(std::memory_order_acquire) != 0ULL) {
      std::this_thread::yield();
    }
  }

  void ConsumerLoop() {
    {
      std::shared_ptr<CpgSink> sink_ref = sink;
      Diagnostic open_err;
      const Verdict open_v = writer.OpenCallback(
          [sink_ref](std::span<const std::uint8_t> bytes, Diagnostic& cb_err) {
            return sink_ref->Write(bytes, cb_err);
          },
          [sink_ref](bool sync_storage, Diagnostic& cb_err) {
            return sink_ref->Flush(sync_storage, cb_err);
          },
          writer_options, open_err);
      if (open_v != Verdict::kClean) {
        if (sink) {
          Diagnostic close_ignored;
          (void)sink->Close(close_ignored);
        }
        {
          std::lock_guard<std::mutex> ilock(init_mutex);
          init_verdict = open_v;
          init_error = open_err;
          init_done = true;
        }
        init_cv.notify_all();
        return;
      }
      UpdateWriterCounters();
      running.store(true, std::memory_order_release);
      {
        std::lock_guard<std::mutex> ilock(init_mutex);
        init_verdict = Verdict::kClean;
        init_done = true;
      }
      init_cv.notify_all();
    }

    const auto flush_interval =
        std::chrono::milliseconds(config.flush_interval_ms == 0U ? 1U : config.flush_interval_ms);

    while (true) {
      IngestPendingRings();

      std::uint64_t req_flush = 0ULL;
      bool want_sync = false;
      {
        std::lock_guard<std::mutex> flock(flush_mutex);
        if (flush_requested_seq > flush_completed_seq) {
          req_flush = flush_requested_seq;
          want_sync = flush_sync_requested;
          flush_sync_requested = false;
        }
      }
      const bool stopping = stop_requested.load(std::memory_order_acquire);
      const bool failed = consumer_failed.load(std::memory_order_acquire);

      if (!failed) {
        if (req_flush > 0ULL && !stopping) {
          for (auto& ring : live_rings) {
            const std::uint64_t head_snap = ring->head.load(std::memory_order_acquire);
            if (!DrainRing(*ring, head_snap, std::numeric_limits<std::size_t>::max(),
                           /*drain_gap=*/true, /*wait_if_torn=*/true)) {
              break;
            }
          }
          if (!consumer_failed.load(std::memory_order_acquire)) {
            Diagnostic ferr;
            const Verdict fv = writer.FlushPending(want_sync, ferr);
            if (fv != Verdict::kClean) {
              RecordFatalError(fv, ferr);
            } else {
              UpdateWriterCounters();
            }
          }
          {
            std::lock_guard<std::mutex> flock(flush_mutex);
            flush_completed_seq = req_flush;
          }
          flush_cv.notify_all();
        } else if (!stopping) {
          // Round-robin bounded drain per ring.
          for (std::size_t i = 0U; i < live_rings.size();) {
            std::shared_ptr<ProducerRing>& ring = live_rings[i];
            const bool retired = ring->retired.load(std::memory_order_acquire);
            const std::uint64_t head_now = ring->head.load(std::memory_order_acquire);
            const std::size_t batch =
                retired ? std::numeric_limits<std::size_t>::max() : config.drain_batch_size;
            if (!DrainRing(*ring, head_now, batch, /*drain_gap=*/true,
                           /*wait_if_torn=*/retired)) {
              break;
            }
            if (retired && ring->tail.load(std::memory_order_relaxed) ==
                               ring->head.load(std::memory_order_acquire)) {
              WaitForProducerIdle(*ring);
              const std::uint64_t final_head = ring->head.load(std::memory_order_acquire);
              if (!DrainRing(*ring, final_head, std::numeric_limits<std::size_t>::max(),
                             /*drain_gap=*/true, /*wait_if_torn=*/true)) {
                break;
              }
              ReclaimRingLocked(ring);
              live_rings.erase(live_rings.begin() + static_cast<std::ptrdiff_t>(i));
              continue;
            }
            ++i;
          }
        }
      } else if (req_flush > 0ULL) {
        {
          std::lock_guard<std::mutex> flock(flush_mutex);
          flush_completed_seq = req_flush;
        }
        flush_cv.notify_all();
      }

      if (stop_requested.load(std::memory_order_acquire)) {
        break;
      }

      // Sleep until wake signal or flush interval.
      std::unique_lock<std::mutex> wlock(wake->mutex);
      wake->wake_flag = false;
      wake->consumer_sleeping.store(true, std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_seq_cst);
      bool has_work = stop_requested.load(std::memory_order_acquire);
      if (!has_work && !consumer_failed.load(std::memory_order_acquire)) {
        has_work = HasPendingWork();
      }
      if (!has_work) {
        std::lock_guard<std::mutex> rlock(reg_mutex);
        has_work = !pending_rings.empty();
      }
      if (!has_work) {
        std::lock_guard<std::mutex> flock(flush_mutex);
        has_work = (flush_requested_seq > flush_completed_seq);
      }
      if (!has_work) {
        wake->cv.wait_for(wlock, flush_interval, [&] { return wake->wake_flag; });
      }
      wake->consumer_sleeping.store(false, std::memory_order_relaxed);
    }

    // Final graceful shutdown drain.
    IngestPendingRings();
    if (!consumer_failed.load(std::memory_order_acquire)) {
      for (auto& ring : live_rings) {
        WaitForProducerIdle(*ring);
        const std::uint64_t final_head = ring->head.load(std::memory_order_acquire);
        if (!DrainRing(*ring, final_head, std::numeric_limits<std::size_t>::max(),
                       /*drain_gap=*/true, /*wait_if_torn=*/true)) {
          break;
        }
        ReclaimRingLocked(ring);
      }
      live_rings.clear();
    }

    if (!consumer_failed.load(std::memory_order_acquire)) {
      std::vector<OptionalChunkItem> opt_pending;
      {
        std::lock_guard<std::mutex> olock(optional_chunks_mutex);
        opt_pending = std::move(optional_chunks);
        optional_chunks.clear();
      }
      for (const auto& item : opt_pending) {
        Diagnostic opt_err;
        const Verdict opt_v = writer.WriteRawChunk(item.chunk_type, kRftbChunkFlagOptional,
                                                   item.record_count, item.payload, opt_err);
        if (opt_v != Verdict::kClean) {
          RecordFatalError(opt_v, opt_err);
          break;
        }
      }
    }

    if (!consumer_failed.load(std::memory_order_acquire)) {
      Diagnostic fin_err;
      const Verdict fin_v = writer.Finalize(/*sync_storage=*/true, fin_err);
      if (fin_v != Verdict::kClean) {
        RecordFatalError(fin_v, fin_err);
      } else {
        UpdateWriterCounters();
      }
    }
    if (sink) {
      Diagnostic close_err;
      const Verdict close_v = sink->Close(close_err);
      if (close_v != Verdict::kClean && !consumer_failed.load(std::memory_order_acquire)) {
        RecordFatalError(close_v, close_err);
      }
    }

    running.store(false, std::memory_order_release);
    {
      std::lock_guard<std::mutex> flock(flush_mutex);
      consumer_exited = true;
      flush_completed_seq = flush_requested_seq;
    }
    flush_cv.notify_all();
  }

  Verdict Stop(Diagnostic& error) {
    std::lock_guard<std::mutex> slock(stop_mutex);
    if (stop_done) {
      error = stop_error;
      return stop_verdict;
    }

    {
      std::lock_guard<std::mutex> rlock(reg_mutex);
      stop_requested.store(true, std::memory_order_seq_cst);
      for (const auto& ring : all_rings) {
        ring->accepting.store(false, std::memory_order_seq_cst);
        ring->block_epoch.fetch_add(1ULL, std::memory_order_acq_rel);
        ring->block_epoch.notify_all();
      }
    }
    ForceSignalWake(*wake);

    if (consumer_thread.joinable()) {
      consumer_thread.join();
    }

    stop_verdict = GetLastError(stop_error);
    stop_done = true;
    error = stop_error;
    return stop_verdict;
  }
};

Verdict Recorder::OpenFile(const std::filesystem::path& path, const RecorderConfig& config,
                           std::unique_ptr<Recorder>& out, Diagnostic& error) {
  const Verdict cfg_v = ValidateRecorderConfig(config, error);
  if (cfg_v != Verdict::kClean) {
    return cfg_v;
  }
  CpgFileHeader hdr;
  hdr.format_major = kRftbFormatMajor;
  hdr.format_minor = kRftbFormatMinor;
  hdr.schema_major = kRftbSchemaMajor;
  hdr.schema_minor = kRftbSchemaMinor;
  hdr.header_len = static_cast<std::uint16_t>(kRftbHeaderBytes);
  hdr.feature_flags = config.feature_flags;
  hdr.checksum_algo = kRftbChecksumCrc32c;
  hdr.compression_algo = kRftbCompressionNone;
  hdr.trace_id = config.trace_id;
  hdr.seed = config.seed;
  hdr.created_unix_ns = 0ULL;
  hdr.max_chunk_hint = static_cast<std::uint32_t>(
      std::min<std::size_t>(config.max_chunk_bytes, std::numeric_limits<std::uint32_t>::max()));
  std::array<std::uint8_t, 64U> encoded_hdr{};
  const Verdict hdr_v = EncodeCpgFileHeader(hdr, encoded_hdr, error);
  if (hdr_v != Verdict::kClean) {
    return hdr_v;
  }
  auto file_sink = std::make_shared<FileCpgSink>();
  const Verdict open_v = file_sink->Open(path, config.force_overwrite, error);
  if (open_v != Verdict::kClean) {
    return open_v;
  }
  return OpenSink(std::move(file_sink), config, out, error);
}

Verdict Recorder::OpenSink(std::shared_ptr<CpgSink> sink, const RecorderConfig& config,
                           std::unique_ptr<Recorder>& out, Diagnostic& error) {
  if (!sink) {
    return SetError(Verdict::kMalformedInput, error, "null_sink", "sink must not be null");
  }
  const Verdict cfg_v = ValidateRecorderConfig(config, error);
  if (cfg_v != Verdict::kClean) {
    return cfg_v;
  }

  auto impl = std::make_unique<Impl>(config, std::move(sink));
  CpgWriterOptions wopts;
  wopts.header.format_major = kRftbFormatMajor;
  wopts.header.format_minor = kRftbFormatMinor;
  wopts.header.schema_major = kRftbSchemaMajor;
  wopts.header.schema_minor = kRftbSchemaMinor;
  wopts.header.header_len = static_cast<std::uint16_t>(kRftbHeaderBytes);
  wopts.header.feature_flags = config.feature_flags;
  wopts.header.checksum_algo = kRftbChecksumCrc32c;
  wopts.header.compression_algo = kRftbCompressionNone;
  wopts.header.trace_id = config.trace_id;
  wopts.header.seed = config.seed;
  wopts.header.created_unix_ns = 0ULL;
  wopts.header.max_chunk_hint = static_cast<std::uint32_t>(
      std::min<std::size_t>(config.max_chunk_bytes, std::numeric_limits<std::uint32_t>::max()));
  wopts.limits = config.cpg_limits;
  wopts.max_chunk_events = config.max_chunk_events;
  wopts.max_chunk_bytes = config.max_chunk_bytes;
  wopts.write_index = config.write_index;
  wopts.force_overwrite = config.force_overwrite;

  // Validate header synchronously before launching consumer thread.
  std::array<std::uint8_t, 64U> dummy_header{};
  const Verdict hdr_v = EncodeCpgFileHeader(wopts.header, dummy_header, error);
  if (hdr_v != Verdict::kClean) {
    return hdr_v;
  }

  impl->writer_options = std::move(wopts);
  impl->consumer_thread = std::thread([raw_impl = impl.get()] { raw_impl->ConsumerLoop(); });
  {
    std::unique_lock<std::mutex> ilock(impl->init_mutex);
    impl->init_cv.wait(ilock, [&] { return impl->init_done; });
    if (impl->init_verdict != Verdict::kClean) {
      error = impl->init_error;
      const Verdict fail_v = impl->init_verdict;
      ilock.unlock();
      if (impl->consumer_thread.joinable()) {
        impl->consumer_thread.join();
      }
      return fail_v;
    }
  }
  out.reset(new Recorder(std::move(impl)));
  return Verdict::kClean;
}

Recorder::Recorder(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Recorder::~Recorder() {
  if (impl_) {
    Diagnostic ignored;
    (void)impl_->Stop(ignored);
  }
}

RecordStatus Recorder::Record(const EventInput& input, EventId* out_event_id) {
  if (out_event_id != nullptr) {
    *out_event_id = 0ULL;
  }
  if (!impl_) {
    return RecordStatus::kStopped;
  }
  if (impl_->consumer_failed.load(std::memory_order_acquire)) {
    return RecordStatus::kConsumerError;
  }
  if (impl_->stop_requested.load(std::memory_order_acquire)) {
    return RecordStatus::kStopped;
  }

  // Validate input invariants (zero heap allocations).
  if (!IsValidEventKind(input.kind) || input.kind == CpgEventKind::kDiscontinuityGap) {
    return RecordStatus::kInvalidInput;
  }
  if (!IsValidClockTag(input.clock_tag)) {
    return RecordStatus::kInvalidInput;
  }
  if (!input.has_state_snapshot && !input.state_snapshot_bytes.empty()) {
    return RecordStatus::kInvalidInput;
  }
  if (input.clock_tag == ClockTag::kNone) {
    if (!input.clock_bytes.empty()) {
      return RecordStatus::kInvalidInput;
    }
  } else if (input.clock_tag == ClockTag::kVectorClock) {
    if ((impl_->config.feature_flags & kRftbFeatVectorClock) == 0U) {
      return RecordStatus::kInvalidInput;
    }
  } else {
    if ((impl_->config.feature_flags & kRftbFeatIntervalTreeClock) == 0U) {
      return RecordStatus::kInvalidInput;
    }
  }
  if (!IsValidDescriptorNoAlloc(input.op_descriptor)) {
    return RecordStatus::kInvalidInput;
  }

  ThreadRingHandle* handle = impl_->GetOrRegisterHandle();
  if (handle == nullptr) {
    return RecordStatus::kStopped;
  }
  ProducerRing& ring = *handle->ring;
  InFlightGuard in_flight(ring.producer_in_flight);

  if (!ring.accepting.load(std::memory_order_relaxed)) {
    return RecordStatus::kStopped;
  }
  if (impl_->consumer_failed.load(std::memory_order_acquire)) {
    return RecordStatus::kConsumerError;
  }

  const CpgLimits& limits = impl_->config.cpg_limits;
  const std::size_t max_deps_eff = std::min(kRecorderMaxInlineDeps, limits.max_deps);
  const std::size_t max_op_eff = std::min(kRecorderMaxInlineBytes, limits.max_op_bytes);
  const std::size_t max_clock_eff = std::min(kRecorderMaxInlineBytes, limits.max_clock_bytes);

  const std::uint64_t head = ring.head.load(std::memory_order_relaxed);

  // Never truncate causal_deps, clock_bytes, or op_descriptor.
  if (input.causal_deps.size() > max_deps_eff || input.op_descriptor.size() > max_op_eff ||
      input.clock_bytes.size() > max_clock_eff) {
    RecordLocalDrop(*handle, DropReason::kPayloadOversize, head);
    return RecordStatus::kDroppedOversize;
  }

  // Validate non-zero and unique causal_deps (bounded <= 8, zero alloc).
  for (std::size_t i = 0U; i < input.causal_deps.size(); ++i) {
    const EventId dep = input.causal_deps[i];
    if (dep == 0ULL) {
      return RecordStatus::kInvalidInput;
    }
    for (std::size_t j = i + 1U; j < input.causal_deps.size(); ++j) {
      if (input.causal_deps[j] == dep) {
        return RecordStatus::kInvalidInput;
      }
    }
  }

  const std::size_t fixed_meta = input.op_descriptor.size() + input.clock_bytes.size();
  const std::size_t rec_fixed =
      kRftbEventFixedBodyBytes + input.causal_deps.size() * 8U + fixed_meta;
  if (fixed_meta > kRecorderMaxInlineBytes || rec_fixed > limits.max_record_bytes) {
    RecordLocalDrop(*handle, DropReason::kPayloadOversize, head);
    return RecordStatus::kDroppedOversize;
  }

  std::size_t in_len = input.input_bytes.size();
  std::size_t out_len = input.output_bytes.size();
  std::size_t snap_len = input.state_snapshot_bytes.size();
  std::uint8_t event_flags = input.has_state_snapshot ? kCpgFlagHasStateSnapshot : 0U;

  const std::size_t inline_budget = kRecorderMaxInlineBytes - fixed_meta;
  const std::size_t rec_budget = limits.max_record_bytes - rec_fixed;
  const std::size_t total_var_budget = std::min(inline_budget, rec_budget);

  const bool exceeds_field_limit = (in_len > limits.max_input_bytes) ||
                                   (out_len > limits.max_output_bytes) ||
                                   (snap_len > limits.max_snapshot_bytes);
  const bool exceeds_total = (in_len > total_var_budget) || (out_len > total_var_budget - in_len) ||
                             (snap_len > total_var_budget - in_len - out_len);

  if (exceeds_field_limit || exceeds_total) {
    if (impl_->config.oversize == OversizePolicy::kDropWithMarker) {
      RecordLocalDrop(*handle, DropReason::kPayloadOversize, head);
      return RecordStatus::kDroppedOversize;
    }
    std::size_t budget = total_var_budget;
    const std::size_t new_in = std::min({in_len, limits.max_input_bytes, budget});
    if (new_in < in_len) {
      event_flags = static_cast<std::uint8_t>(event_flags | kCpgFlagInputTruncated);
    }
    in_len = new_in;
    budget -= new_in;

    const std::size_t new_out = std::min({out_len, limits.max_output_bytes, budget});
    if (new_out < out_len) {
      event_flags = static_cast<std::uint8_t>(event_flags | kCpgFlagOutputTruncated);
    }
    out_len = new_out;
    budget -= new_out;

    const std::size_t new_snap = std::min({snap_len, limits.max_snapshot_bytes, budget});
    if (new_snap < snap_len) {
      event_flags = static_cast<std::uint8_t>(event_flags | kCpgFlagSnapshotTruncated);
    }
    snap_len = new_snap;
  }

  // Reserve space in SPSC ring according to backpressure policy.
  std::uint64_t tail = ring.tail.load(std::memory_order_acquire);
  if (head - tail >= ring.capacity) {
    if (impl_->config.backpressure != BackpressurePolicy::kBlock) {
      RecordLocalDrop(*handle, DropReason::kRingFull, head);
      if (impl_->config.backpressure == BackpressurePolicy::kFlushAsync) {
        SignalWake(*impl_->wake);
      }
      return RecordStatus::kDroppedRingFull;
    }

    bool have_space = false;
    for (int spin = 0; spin < kBlockSpinIters; ++spin) {
      tail = ring.tail.load(std::memory_order_acquire);
      if (head - tail < ring.capacity) {
        have_space = true;
        break;
      }
      if (!ring.accepting.load(std::memory_order_acquire)) {
        return RecordStatus::kStopped;
      }
      if (impl_->consumer_failed.load(std::memory_order_acquire)) {
        return RecordStatus::kConsumerError;
      }
    }
    while (!have_space) {
      const std::uint64_t epoch = ring.block_epoch.load(std::memory_order_acquire);
      tail = ring.tail.load(std::memory_order_acquire);
      if (head - tail < ring.capacity) {
        have_space = true;
        break;
      }
      if (!ring.accepting.load(std::memory_order_acquire)) {
        return RecordStatus::kStopped;
      }
      if (impl_->consumer_failed.load(std::memory_order_acquire)) {
        return RecordStatus::kConsumerError;
      }
      SignalWake(*impl_->wake);
      ring.block_epoch.wait(epoch, std::memory_order_acquire);
    }
  }

  if (handle->next_id >= handle->id_block_end) {
    if (!impl_->AllocateIdBlock(handle->next_id, handle->id_block_end)) {
      return RecordStatus::kConsumerError;
    }
  }
  const EventId event_id = handle->next_id++;
  const std::uint64_t seq = handle->next_seq++;

  RingSlot& slot = ring.slots[static_cast<std::size_t>(head) & ring.mask];
  slot.event_id = event_id;
  slot.seq_in_actor = seq;
  if (handle->local_gap_count > 0ULL) {
    slot.has_gap = 1U;
    slot.gap_first_seq = handle->local_gap_first_seq;
    slot.gap_last_seq = handle->local_gap_last_seq;
    slot.gap_count = handle->local_gap_count;
    slot.gap_reason = static_cast<std::uint8_t>(handle->local_gap_reason);
    handle->local_gap_first_seq = 0ULL;
    handle->local_gap_last_seq = 0ULL;
    handle->local_gap_count = 0ULL;
    handle->local_gap_reason = DropReason::kNone;
  } else {
    slot.has_gap = 0U;
    slot.gap_first_seq = 0ULL;
    slot.gap_last_seq = 0ULL;
    slot.gap_count = 0ULL;
    slot.gap_reason = 0U;
  }

  slot.dep_count = static_cast<std::uint8_t>(input.causal_deps.size());
  for (std::size_t i = 0U; i < input.causal_deps.size(); ++i) {
    slot.deps[i] = input.causal_deps[i];
  }
  slot.kind = static_cast<std::uint8_t>(input.kind);
  slot.event_flags = event_flags;
  slot.clock_tag = static_cast<std::uint8_t>(input.clock_tag);
  slot.op_len = static_cast<std::uint16_t>(input.op_descriptor.size());
  slot.clock_len = static_cast<std::uint16_t>(input.clock_bytes.size());
  slot.input_len = static_cast<std::uint16_t>(in_len);
  slot.output_len = static_cast<std::uint16_t>(out_len);
  slot.snapshot_len = static_cast<std::uint16_t>(snap_len);

  std::size_t off = 0U;
  CopyToInline(slot.inline_bytes.data(), off,
               reinterpret_cast<const std::uint8_t*>(input.op_descriptor.data()),
               input.op_descriptor.size());
  CopyToInline(slot.inline_bytes.data(), off, input.clock_bytes.data(), input.clock_bytes.size());
  CopyToInline(slot.inline_bytes.data(), off, input.input_bytes.data(), in_len);
  CopyToInline(slot.inline_bytes.data(), off, input.output_bytes.data(), out_len);
  CopyToInline(slot.inline_bytes.data(), off, input.state_snapshot_bytes.data(), snap_len);

  const std::uint64_t prev_depth = head - tail;
  ring.produced.fetch_add(1ULL, std::memory_order_relaxed);
  ring.head.store(head + 1ULL, std::memory_order_release);

  if (impl_->config.backpressure == BackpressurePolicy::kFlushAsync &&
      prev_depth < ring.high_watermark && (prev_depth + 1ULL) >= ring.high_watermark) {
    SignalWake(*impl_->wake);
  }

  if (out_event_id != nullptr) {
    *out_event_id = event_id;
  }
  return RecordStatus::kOk;
}

RecordStatus Recorder::RecordOp(std::string_view op_descriptor, std::span<const std::uint8_t> input,
                                std::span<const std::uint8_t> output, EventId* out_event_id) {
  EventInput ev;
  ev.kind = CpgEventKind::kOp;
  ev.op_descriptor = op_descriptor;
  ev.input_bytes = input;
  ev.output_bytes = output;
  return Record(ev, out_event_id);
}

ActorId Recorder::CurrentActorId() const {
  if (!impl_ || impl_->stop_requested.load(std::memory_order_acquire)) {
    return 0ULL;
  }
  ThreadRingHandle* handle = impl_->GetOrRegisterHandle();
  return handle != nullptr ? handle->ring->actor_id : 0ULL;
}

Verdict Recorder::Flush(bool sync_storage, Diagnostic& error) {
  if (!impl_) {
    return SetError(Verdict::kMalformedInput, error, "recorder_not_open", "recorder is not open");
  }
  std::uint64_t req = 0ULL;
  {
    std::lock_guard<std::mutex> lock(impl_->flush_mutex);
    if (impl_->consumer_exited) {
      return impl_->GetLastError(error);
    }
    req = ++impl_->flush_requested_seq;
    impl_->flush_sync_requested = impl_->flush_sync_requested || sync_storage;
  }
  // Signal outside flush_mutex to avoid AB-BA inversion with ConsumerLoop
  // (wake->mutex -> flush_mutex).
  ForceSignalWake(*impl_->wake);
  {
    std::unique_lock<std::mutex> lock(impl_->flush_mutex);
    impl_->flush_cv.wait(
        lock, [&] { return impl_->flush_completed_seq >= req || impl_->consumer_exited; });
  }
  return impl_->GetLastError(error);
}

Verdict Recorder::QueueOptionalChunk(std::uint16_t chunk_type, std::uint32_t record_count,
                                     std::vector<std::uint8_t> payload, Diagnostic& error) {
  if (!impl_ || !impl_->running.load(std::memory_order_acquire)) {
    error = Diagnostic{"recorder_stopped", "recorder is not running", 0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }
  std::lock_guard<std::mutex> lock(impl_->optional_chunks_mutex);
  impl_->optional_chunks.push_back(
      Impl::OptionalChunkItem{chunk_type, record_count, std::move(payload)});
  return Verdict::kClean;
}

Verdict Recorder::Stop(Diagnostic& error) {
  if (!impl_) {
    error = Diagnostic{};
    return Verdict::kClean;
  }
  return impl_->Stop(error);
}

RecorderStats Recorder::Stats() const noexcept {
  RecorderStats stats;
  if (!impl_) {
    return stats;
  }
  stats.delivered_events = impl_->delivered_events_atomic.load(std::memory_order_relaxed);
  stats.delivered_gap_events = impl_->delivered_gap_events_atomic.load(std::memory_order_relaxed);
  stats.consumer_io_errors = impl_->consumer_io_errors.load(std::memory_order_relaxed);
  stats.chunks_written = impl_->chunks_written_atomic.load(std::memory_order_relaxed);

  std::lock_guard<std::mutex> rlock(impl_->reg_mutex);
  {
    std::lock_guard<std::mutex> slock(impl_->stats_mutex);
    stats.produced = impl_->reclaimed_produced;
    stats.dropped_ring_full = impl_->reclaimed_dropped_ring_full;
    stats.dropped_oversize = impl_->reclaimed_dropped_oversize;
    stats.registered_threads =
        impl_->reclaimed_threads + static_cast<std::uint64_t>(impl_->all_rings.size());
  }
  for (const auto& ring : impl_->all_rings) {
    stats.produced += ring->produced.load(std::memory_order_relaxed);
    stats.dropped_ring_full += ring->dropped_ring_full.load(std::memory_order_relaxed);
    stats.dropped_oversize += ring->dropped_oversize.load(std::memory_order_relaxed);
    if (!ring->retired.load(std::memory_order_acquire)) {
      ++stats.active_threads;
    }
  }
  stats.dropped_events = stats.dropped_ring_full + stats.dropped_oversize;
  return stats;
}

Verdict Recorder::LastError(Diagnostic& out_error) const {
  if (!impl_) {
    out_error = Diagnostic{};
    return Verdict::kClean;
  }
  return impl_->GetLastError(out_error);
}

bool Recorder::IsRunning() const noexcept {
  return impl_ != nullptr && impl_->running.load(std::memory_order_acquire);
}

}  // namespace replayfold
