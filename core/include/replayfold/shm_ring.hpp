/**
 * @file shm_ring.hpp
 * @brief PAL-backed shared-memory ring buffer for zero-stall out-of-process trace collection.
 *
 * Host processes publish strictly to RAM with zero disk I/O, zero mutex contention, and zero heap
 * allocation on the hot path. Uses Vyukov bounded sequence guards with acquire/release ordering,
 * per-slot CRC32C verification, and explicit drop/crash counters so no event loss is ever silent.
 *
 * OS backends:
 *   - Windows: `CreateFileMappingW` / `MapViewOfFile` under `Local\rf_<name>` (no admin required).
 *   - POSIX:   `shm_open` + `mmap(MAP_SHARED)` under `/rf_<name>` (CI-configured; unverified on
 * Win).
 */
#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/distributed.hpp"
#include "replayfold/recorder.hpp"
#include "replayfold/types.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace replayfold {

inline constexpr std::uint32_t kShmMagic = 0x4D534652U;  // "RFSM" little-endian
inline constexpr std::uint32_t kShmVersion = 1U;
inline constexpr std::uint32_t kShmFlagMpsc = 0x0001U;

inline constexpr std::size_t kShmMinSlots = 16U;
inline constexpr std::size_t kShmMaxSlots = 65536U;
inline constexpr std::size_t kShmMinPayloadBytes = 64U;
inline constexpr std::size_t kShmMaxPayloadBytes = 4096U;
inline constexpr std::size_t kShmMaxDepsPerSlot = 16U;
inline constexpr std::size_t kShmServiceNameCap = 64U;

enum class ShmProducerState : std::uint32_t {
  kInit = 0U,
  kActive = 1U,
  kCleanExit = 2U,
};

enum class ShmTriggerReason : std::uint32_t {
  kNone = 0U,
  kMonitorViolated = 1U,
  kLatencySpike = 2U,
  kHostApi = 3U,
  kOperator = 4U,
};

struct ShmTriggerSignal {
  std::uint64_t epoch = 0ULL;
  std::uint32_t reason = 0U;
};

struct ShmRingConfig {
  std::size_t slot_count = 4096U;         // Power of 2 in [16, 65536]
  std::size_t slot_payload_bytes = 512U;  // In [64, 4096]
  std::uint64_t node_id = 1ULL;
  std::uint32_t flags = 0U;  // 0 = SPSC, kShmFlagMpsc = MPSC
  std::string service_name;
};

struct ShmRingStats {
  std::uint64_t published = 0ULL;
  std::uint64_t consumed = 0ULL;
  std::uint64_t dropped_full = 0ULL;
  std::uint64_t dropped_oversize = 0ULL;
  std::uint64_t torn_skipped = 0ULL;
  std::uint64_t node_id = 0ULL;
  std::uint64_t producer_pid = 0ULL;
  ShmProducerState producer_state = ShmProducerState::kInit;
  bool producer_alive = false;
  std::uint64_t trigger_epoch = 0ULL;
  std::uint32_t trigger_reason = 0U;
  std::string service_name;
};

/** @brief Input payload for a zero-alloc SHM publish (borrowed for call duration only). */
struct ShmPublishInput {
  std::uint64_t actor_id = 0ULL;      // 0 => auto-assigned monotonic per-thread ID
  std::uint64_t seq_in_actor = 0ULL;  // 0 => auto-assigned monotonic per-thread seq
  CpgEventKind kind = CpgEventKind::kOp;
  std::uint8_t event_flags = 0U;
  std::string_view op_descriptor{};
  std::span<const EventId> causal_deps{};
  std::span<const std::uint8_t> input_bytes{};
  std::span<const std::uint8_t> output_bytes{};
  std::span<const std::uint8_t> state_snapshot_bytes{};
  const TraceContext* trace_ctx = nullptr;
};

/** @brief Decoded slot returned by the single SHM consumer. */
struct ShmConsumedEvent {
  CpgEvent event;
  std::optional<TraceContext> trace_ctx;
  bool crc_corrupt = false;
};

enum class ShmPollStatus : std::uint8_t {
  kEvent,
  kEmpty,
  kCorruptSlot,
};

/**
 * @brief Cross-process shared-memory ring handle (move-only).
 *
 * Producer thread safety: `TryPublish()` is wait-free for SPSC and lock-free for MPSC (safe from
 * multiple threads/processes when `kShmFlagMpsc` is set). Only ONE consumer may call
 * `TryConsume()` / `DrainAfterCrash()` concurrently.
 */
class ShmRing {
public:
  ~ShmRing();
  ShmRing(ShmRing&&) noexcept;
  ShmRing& operator=(ShmRing&&) noexcept;
  ShmRing(const ShmRing&) = delete;
  ShmRing& operator=(const ShmRing&) = delete;

  /** @brief Validates `name` (`[A-Za-z0-9._-]`, 1..64 bytes, no `..` or separators). */
  static bool IsValidName(std::string_view name) noexcept;

  /** @brief Creates (or replaces) a named shared-memory ring owned until all handles close. */
  static Verdict Create(std::string_view name, const ShmRingConfig& config,
                        std::unique_ptr<ShmRing>& out, Diagnostic& error);

  /** @brief Opens an existing named shared-memory ring and validates magic/version/header CRC. */
  static Verdict Open(std::string_view name, std::unique_ptr<ShmRing>& out, Diagnostic& error);

  /** @brief Marks the current process as the active producer (records PID for crash detection). */
  void AttachProducer() noexcept;

  /** @brief Marks graceful producer exit so the collector emits clean EOF instead of crash gap. */
  void MarkProducerExit() noexcept;

  /** @brief Best-effort OS liveness check of the recorded `producer_pid`. */
  bool IsProducerAlive() const noexcept;

  /**
   * @brief Hot-path publish strictly to shared RAM (zero disk I/O, zero mutex, zero heap alloc).
   * @return `kOk`, `kDroppedRingFull`, `kDroppedOversize`, or `kInvalidInput`.
   */
  RecordStatus TryPublish(const ShmPublishInput& input, EventId* out_event_id = nullptr) noexcept;

  /**
   * @brief Single-consumer non-blocking poll verifying acquire/release seq guard and slot CRC32C.
   */
  ShmPollStatus TryConsume(ShmConsumedEvent& out);

  /**
   * @brief Crash-recovery scan draining any committed slots past a stalled/uncommitted slot.
   *
   * Call ONLY after confirming the producer exited abruptly (`!IsProducerAlive()`).
   * Returns committed valid events in `out_events` and the count of lost/uncommitted/corrupt slots.
   */
  std::uint64_t RecoverAfterCrash(std::vector<ShmConsumedEvent>& out_events);

  /** @brief Returns current counters and producer state (wait-free reads). */
  ShmRingStats Stats() const noexcept;

  /**
   * @brief Wait-free out-of-band dump trigger signal stored in the SHM control header.
   *
   * Never stalls producers, never allocates, and never takes a mutex. Preserves v1 header size.
   */
  void RequestDumpTrigger(std::uint32_t reason_code) noexcept;

  /** @brief Reads the current monotonic trigger epoch and most recent reason code (wait-free). */
  ShmTriggerSignal PollDumpTrigger() const noexcept;

  std::uint64_t NodeId() const noexcept;
  std::string_view ServiceName() const noexcept;
  std::size_t SlotCount() const noexcept;
  std::size_t PayloadCapacity() const noexcept;
  std::uint32_t Flags() const noexcept;

  /** @brief Unlinks a POSIX shm name (`shm_unlink`); no-op on Windows (kernel ref-counted). */
  static void UnlinkIfPosix(std::string_view name) noexcept;

  /**
   * @brief Test-only fault injection: reserves a slot ticket without setting `seq = pos + 1`
   *        to simulate an abrupt mid-write producer crash (never call in production).
   */
  bool DebugSimulateTornSlotWrite() noexcept;

private:
  struct Impl;
  explicit ShmRing(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace replayfold
