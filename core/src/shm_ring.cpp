#include "replayfold/shm_ring.hpp"

#include "crc32c.hpp"
#include "pal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <limits>
#include <type_traits>

#if RF_PAL_WINDOWS
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <csignal>
#endif

namespace replayfold {
namespace {

static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
              "SHM ring requires lock-free 64-bit atomics");
static_assert(sizeof(std::atomic<std::uint64_t>) == 8U,
              "SHM ring requires ABI-identical 64-bit atomics");
static_assert(std::atomic<std::uint32_t>::is_always_lock_free,
              "SHM ring requires lock-free 32-bit atomics");
static_assert(sizeof(std::atomic<std::uint32_t>) == 4U,
              "SHM ring requires ABI-identical 32-bit atomics");

constexpr std::size_t kSlotFixedHeaderBytes = 104U;
constexpr std::size_t kHeaderStaticBytes = 128U;

constexpr std::size_t AlignUp64(std::size_t n) noexcept {
  return (n + 63U) & ~static_cast<std::size_t>(63U);
}

constexpr bool IsPowerOfTwo(std::size_t n) noexcept {
  return n >= 2U && (n & (n - 1U)) == 0U;
}

struct ShmStaticHeader {
  // Bytes [0..127]: immutable geometry covered by header_crc32c (at [124..127]).
  std::uint32_t magic;
  std::uint32_t version;
  std::uint32_t flags;
  std::uint32_t reserved0;
  std::uint64_t slot_count;
  std::uint64_t slot_stride;
  std::uint64_t payload_cap;
  std::uint64_t node_id;
  char service_name[kShmServiceNameCap];
  std::uint8_t pad_geom[12];
  std::uint32_t header_crc32c;
};

static_assert(std::is_trivially_copyable_v<ShmStaticHeader>,
              "ShmStaticHeader must be trivially copyable for safe memcpy");
static_assert(sizeof(ShmStaticHeader) == kHeaderStaticBytes, "ShmStaticHeader size mismatch");
static_assert(offsetof(ShmStaticHeader, header_crc32c) == kHeaderStaticBytes - 4U,
              "ShmStaticHeader CRC offset mismatch");

struct ShmControlHeader {
  ShmStaticHeader geom;

  // Dynamic cache-line-isolated atomics (explicit padding avoids MSVC C4324).
  std::atomic<std::uint64_t> write_ticket;  // [128..135]
  std::uint8_t pad_write[56];
  std::atomic<std::uint64_t> read_ticket;  // [192..199]
  std::uint8_t pad_read[56];
  std::atomic<std::uint64_t> event_id_counter;  // [256..263]
  std::uint8_t pad_eid[56];
  std::atomic<std::uint64_t> published_count;  // [320..383]
  std::atomic<std::uint64_t> consumed_count;
  std::atomic<std::uint64_t> dropped_full;
  std::atomic<std::uint64_t> dropped_oversize;
  std::atomic<std::uint64_t> torn_skipped;
  std::uint8_t pad_stats[24];
  std::atomic<std::uint32_t> producer_state;  // [384..447]
  std::uint32_t reserved1;
  std::atomic<std::uint64_t> producer_pid;
  std::atomic<std::uint64_t> actor_id_counter;
  std::atomic<std::uint64_t> trigger_epoch;
  std::atomic<std::uint32_t> trigger_reason;
  std::uint8_t pad_tail[28];
};

static_assert(offsetof(ShmControlHeader, write_ticket) == kHeaderStaticBytes,
              "ShmControlHeader dynamic section offset mismatch");
static_assert((sizeof(ShmControlHeader) % 64U) == 0U,
              "ShmControlHeader must be 64-byte aligned size");

constexpr std::size_t kHeaderSize = sizeof(ShmControlHeader);

std::uint32_t ComputeHeaderCrc(const ShmStaticHeader& geom) noexcept {
  const auto* raw = reinterpret_cast<const std::uint8_t*>(&geom);
  return cpg_detail::Crc32cComputeConstexpr(
      std::span<const std::uint8_t>(raw, kHeaderStaticBytes - 4U));
}

std::uint32_t ComputeSlotCrc(const std::uint8_t* slot_base, std::size_t used_payload) noexcept {
  // Cover [8..35] and [40..104+used_payload), skipping seq [0..7] and slot_crc32c [36..39].
  std::uint32_t crc =
      cpg_detail::Crc32cUpdateConstexpr(0U, std::span<const std::uint8_t>(slot_base + 8U, 28U));
  crc = cpg_detail::Crc32cUpdateConstexpr(
      crc,
      std::span<const std::uint8_t>(slot_base + 40U, (kSlotFixedHeaderBytes - 40U) + used_payload));
  return crc;
}

bool CheckPidAlive(std::uint64_t pid) noexcept {
  if (pid == 0ULL) {
    return false;
  }
#if RF_PAL_WINDOWS
  if (pid > static_cast<std::uint64_t>(std::numeric_limits<DWORD>::max())) {
    return false;
  }
  const DWORD dw_pid = static_cast<DWORD>(pid);
  if (dw_pid == ::GetCurrentProcessId()) {
    return true;
  }
  HANDLE h = ::OpenProcess(SYNCHRONIZE, FALSE, dw_pid);
  if (h == nullptr) {
    // Access denied implies the process exists; ERROR_INVALID_PARAMETER means gone.
    return ::GetLastError() == ERROR_ACCESS_DENIED;
  }
  const DWORD wait_rc = ::WaitForSingleObject(h, 0U);
  ::CloseHandle(h);
  return wait_rc == WAIT_TIMEOUT;
#else
  if (pid > static_cast<std::uint64_t>(std::numeric_limits<pid_t>::max())) {
    return false;
  }
  const pid_t p = static_cast<pid_t>(pid);
  if (p == ::getpid()) {
    return true;
  }
  if (::kill(p, 0) == 0) {
    return true;
  }
  return errno == EPERM;
#endif
}

std::string MakeOsShmNameUtf8(std::string_view name) {
#if RF_PAL_WINDOWS
  return std::string("Local\\rf_") + std::string(name);
#else
  return std::string("/rf_") + std::string(name);
#endif
}

std::atomic<std::uint64_t>& GlobalInstanceCounter() noexcept {
  static std::atomic<std::uint64_t> g_counter{1ULL};
  return g_counter;
}

Verdict SetErr(Verdict v, Diagnostic& err, std::string_view code, std::string_view msg) {
  err = Diagnostic{std::string(code), std::string(msg), 0U, 0U, 0U};
  return v;
}

bool ValidateAndComputeUsed(const ShmPublishInput& input, std::size_t payload_cap,
                            std::size_t& out_used) noexcept {
  if (input.causal_deps.size() > kShmMaxDepsPerSlot) {
    return false;
  }
  const std::size_t dep_bytes = input.causal_deps.size() * 8U;
  if (input.op_descriptor.size() > payload_cap || input.input_bytes.size() > payload_cap ||
      input.output_bytes.size() > payload_cap || input.state_snapshot_bytes.size() > payload_cap ||
      dep_bytes > payload_cap) {
    return false;
  }
  std::size_t sum = dep_bytes;
  if (payload_cap - sum < input.op_descriptor.size()) {
    return false;
  }
  sum += input.op_descriptor.size();
  if (payload_cap - sum < input.input_bytes.size()) {
    return false;
  }
  sum += input.input_bytes.size();
  if (payload_cap - sum < input.output_bytes.size()) {
    return false;
  }
  sum += input.output_bytes.size();
  if (payload_cap - sum < input.state_snapshot_bytes.size()) {
    return false;
  }
  sum += input.state_snapshot_bytes.size();
  out_used = sum;
  return true;
}

bool IsValidShmEventKind(CpgEventKind kind) noexcept {
  const auto raw = static_cast<std::uint8_t>(kind);
  return raw >= static_cast<std::uint8_t>(CpgEventKind::kOp) &&
         raw <= static_cast<std::uint8_t>(CpgEventKind::kTrigger) &&
         kind != CpgEventKind::kDiscontinuityGap;
}

struct ThreadLocalSlotState {
  std::uint64_t ring_instance = 0ULL;
  std::uint64_t actor_id = 0ULL;
  std::uint64_t next_seq = 1ULL;
};

ThreadLocalSlotState& GetTlsState() noexcept {
  thread_local ThreadLocalSlotState s{};
  return s;
}

}  // namespace

struct ShmRing::Impl {
  std::string name;
  std::string os_name;
  std::uint8_t* base = nullptr;
  std::size_t mapping_bytes = 0U;
  std::uint64_t instance_id = 0ULL;
  bool creator = false;
  std::string cached_service_name;

#if RF_PAL_WINDOWS
  HANDLE mapping = nullptr;
#else
  int fd = -1;
#endif

  ~Impl() {
    Unmap();
  }

  void Unmap() noexcept {
#if RF_PAL_WINDOWS
    if (base != nullptr) {
      ::UnmapViewOfFile(base);
      base = nullptr;
    }
    if (mapping != nullptr) {
      ::CloseHandle(mapping);
      mapping = nullptr;
    }
#else
    if (base != nullptr && mapping_bytes > 0U) {
      ::munmap(base, mapping_bytes);
      base = nullptr;
    }
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
#endif
  }

  ShmControlHeader* Header() noexcept {
    return reinterpret_cast<ShmControlHeader*>(base);
  }
  const ShmControlHeader* Header() const noexcept {
    return reinterpret_cast<const ShmControlHeader*>(base);
  }

  std::uint8_t* SlotPtr(std::uint64_t ticket) noexcept {
    const auto* h = Header();
    const std::size_t idx = static_cast<std::size_t>(ticket & (h->geom.slot_count - 1ULL));
    return base + kHeaderSize + idx * static_cast<std::size_t>(h->geom.slot_stride);
  }

  const std::uint8_t* SlotPtr(std::uint64_t ticket) const noexcept {
    const auto* h = Header();
    const std::size_t idx = static_cast<std::size_t>(ticket & (h->geom.slot_count - 1ULL));
    return base + kHeaderSize + idx * static_cast<std::size_t>(h->geom.slot_stride);
  }

  bool DecodeSlot(const std::uint8_t* slot_base, std::size_t payload_cap,
                  ShmConsumedEvent& out) const {
    const std::uint32_t op_len = pal::ReadLe32(slot_base + 84U);
    const std::uint32_t in_len = pal::ReadLe32(slot_base + 88U);
    const std::uint32_t out_len = pal::ReadLe32(slot_base + 92U);
    const std::uint32_t snap_len = pal::ReadLe32(slot_base + 96U);
    const std::uint32_t dep_count = pal::ReadLe32(slot_base + 100U);

    if (dep_count > kShmMaxDepsPerSlot) {
      return false;
    }
    const std::size_t dep_bytes = static_cast<std::size_t>(dep_count) * 8U;
    std::size_t used = dep_bytes;
    if (op_len > payload_cap - used) {
      return false;
    }
    used += op_len;
    if (in_len > payload_cap - used) {
      return false;
    }
    used += in_len;
    if (out_len > payload_cap - used) {
      return false;
    }
    used += out_len;
    if (snap_len > payload_cap - used) {
      return false;
    }
    used += snap_len;

    const std::uint32_t stored_crc = pal::ReadLe32(slot_base + 36U);
    const std::uint32_t calc_crc = ComputeSlotCrc(slot_base, used);
    if (stored_crc != calc_crc) {
      return false;
    }

    const std::uint8_t raw_kind = slot_base[32];
    if (!IsValidShmEventKind(static_cast<CpgEventKind>(raw_kind))) {
      return false;
    }

    CpgEvent ev;
    ev.event_id = pal::ReadLe64(slot_base + 8U);
    ev.actor_id = pal::ReadLe64(slot_base + 16U);
    ev.seq_in_actor = pal::ReadLe64(slot_base + 24U);
    ev.kind = static_cast<CpgEventKind>(raw_kind);
    ev.event_flags = slot_base[33];
    const std::uint8_t has_ctx = slot_base[34];

    const std::uint8_t* p = slot_base + kSlotFixedHeaderBytes;
    ev.causal_deps.reserve(dep_count);
    for (std::uint32_t i = 0U; i < dep_count; ++i) {
      ev.causal_deps.push_back(pal::ReadLe64(p));
      p += 8U;
    }
    ev.op_descriptor.assign(reinterpret_cast<const char*>(p), op_len);
    p += op_len;
    if (in_len > 0U) {
      ev.input_bytes.assign(p, p + in_len);
      p += in_len;
    }
    if (out_len > 0U) {
      ev.output_bytes.assign(p, p + out_len);
      p += out_len;
    }
    if (snap_len > 0U) {
      ev.state_snapshot_bytes.assign(p, p + snap_len);
      ev.event_flags = static_cast<std::uint8_t>(ev.event_flags | kCpgFlagHasStateSnapshot);
    }

    out.event = std::move(ev);
    out.crc_corrupt = false;
    if (has_ctx != 0U) {
      TraceContext tc;
      tc.trace_id_hi = pal::ReadLe64(slot_base + 40U);
      tc.trace_id_lo = pal::ReadLe64(slot_base + 48U);
      tc.origin_node_id = pal::ReadLe64(slot_base + 56U);
      tc.origin_event_id = pal::ReadLe64(slot_base + 64U);
      const std::uint64_t hlc_packed = pal::ReadLe64(slot_base + 72U);
      UnpackHlc64(hlc_packed, tc.hlc_ns, tc.hlc_logical);
      tc.flags = pal::ReadLe32(slot_base + 80U);
      out.trace_ctx = tc;
    } else {
      out.trace_ctx.reset();
    }
    return true;
  }
};

ShmRing::ShmRing(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ShmRing::~ShmRing() = default;
ShmRing::ShmRing(ShmRing&&) noexcept = default;
ShmRing& ShmRing::operator=(ShmRing&&) noexcept = default;

bool ShmRing::IsValidName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 64U) {
    return false;
  }
  if (name.find("..") != std::string_view::npos) {
    return false;
  }
  for (char ch : name) {
    const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                    (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-';
    if (!ok) {
      return false;
    }
  }
  return true;
}

Verdict ShmRing::Create(std::string_view name, const ShmRingConfig& config,
                        std::unique_ptr<ShmRing>& out, Diagnostic& error) {
  out.reset();
  if (!IsValidName(name)) {
    return SetErr(Verdict::kMalformedInput, error, "invalid_shm_name",
                  "SHM ring name must match [A-Za-z0-9._-]{1,64} without '..'");
  }
  if (!IsPowerOfTwo(config.slot_count) || config.slot_count < kShmMinSlots ||
      config.slot_count > kShmMaxSlots) {
    return SetErr(Verdict::kMalformedInput, error, "invalid_shm_slot_count",
                  "SHM slot_count must be a power of 2 in [16, 65536]");
  }
  if (config.slot_payload_bytes < kShmMinPayloadBytes ||
      config.slot_payload_bytes > kShmMaxPayloadBytes) {
    return SetErr(Verdict::kMalformedInput, error, "invalid_shm_payload_cap",
                  "SHM slot_payload_bytes must be in [64, 4096]");
  }
  if ((config.flags & ~kShmFlagMpsc) != 0U) {
    return SetErr(Verdict::kMalformedInput, error, "invalid_shm_flags",
                  "unsupported SHM ring flag bits");
  }
  if (config.service_name.size() >= kShmServiceNameCap) {
    return SetErr(Verdict::kMalformedInput, error, "invalid_shm_service_name",
                  "SHM service_name must be < 64 bytes");
  }

  const std::size_t slot_stride = AlignUp64(kSlotFixedHeaderBytes + config.slot_payload_bytes);
  if (config.slot_count > (std::numeric_limits<std::size_t>::max() - kHeaderSize) / slot_stride) {
    return SetErr(Verdict::kResourceExhaustion, error, "shm_size_overflow",
                  "SHM mapping size overflow");
  }
  const std::size_t total_bytes = kHeaderSize + config.slot_count * slot_stride;

  auto impl = std::make_unique<Impl>();
  impl->name = std::string(name);
  impl->os_name = MakeOsShmNameUtf8(name);
  impl->mapping_bytes = total_bytes;
  impl->instance_id = GlobalInstanceCounter().fetch_add(1ULL, std::memory_order_relaxed);
  impl->creator = true;
  impl->cached_service_name = config.service_name;

#if RF_PAL_WINDOWS
  const std::filesystem::path wp = pal::Utf8ToPath(impl->os_name);
  const DWORD hi = static_cast<DWORD>((static_cast<std::uint64_t>(total_bytes) >> 32U));
  const DWORD lo = static_cast<DWORD>(static_cast<std::uint64_t>(total_bytes) & 0xFFFFFFFFULL);
  impl->mapping =
      ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, hi, lo, wp.c_str());
  if (impl->mapping == nullptr) {
    return SetErr(Verdict::kInternalError, error, "shm_create_failed",
                  "CreateFileMappingW failed for SHM ring");
  }
  void* view = ::MapViewOfFile(impl->mapping, FILE_MAP_ALL_ACCESS, 0U, 0U, total_bytes);
  if (view == nullptr) {
    return SetErr(Verdict::kInternalError, error, "shm_map_failed",
                  "MapViewOfFile failed for SHM ring");
  }
  impl->base = static_cast<std::uint8_t*>(view);
#else
  impl->fd = ::shm_open(impl->os_name.c_str(), O_CREAT | O_RDWR, 0600);
  if (impl->fd < 0) {
    return SetErr(Verdict::kInternalError, error, "shm_open_failed",
                  "shm_open failed for SHM ring");
  }
  if (::ftruncate(impl->fd, static_cast<off_t>(total_bytes)) != 0) {
    (void)::shm_unlink(impl->os_name.c_str());
    return SetErr(Verdict::kInternalError, error, "shm_truncate_failed",
                  "ftruncate failed for SHM ring");
  }
  void* view = ::mmap(nullptr, total_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, impl->fd, 0);
  if (view == MAP_FAILED) {
    (void)::shm_unlink(impl->os_name.c_str());
    return SetErr(Verdict::kInternalError, error, "shm_mmap_failed", "mmap failed for SHM ring");
  }
  impl->base = static_cast<std::uint8_t*>(view);
#endif

  std::memset(impl->base, 0, total_bytes);
  auto* hdr = impl->Header();
  hdr->geom.magic = kShmMagic;
  hdr->geom.version = kShmVersion;
  hdr->geom.flags = config.flags;
  hdr->geom.reserved0 = 0U;
  hdr->geom.slot_count = static_cast<std::uint64_t>(config.slot_count);
  hdr->geom.slot_stride = static_cast<std::uint64_t>(slot_stride);
  hdr->geom.payload_cap = static_cast<std::uint64_t>(config.slot_payload_bytes);
  hdr->geom.node_id = config.node_id;
  if (!config.service_name.empty()) {
    std::memcpy(hdr->geom.service_name, config.service_name.data(), config.service_name.size());
  }
  hdr->geom.header_crc32c = ComputeHeaderCrc(hdr->geom);

  hdr->write_ticket.store(0ULL, std::memory_order_relaxed);
  hdr->read_ticket.store(0ULL, std::memory_order_relaxed);
  hdr->event_id_counter.store(1ULL, std::memory_order_relaxed);
  hdr->published_count.store(0ULL, std::memory_order_relaxed);
  hdr->consumed_count.store(0ULL, std::memory_order_relaxed);
  hdr->dropped_full.store(0ULL, std::memory_order_relaxed);
  hdr->dropped_oversize.store(0ULL, std::memory_order_relaxed);
  hdr->torn_skipped.store(0ULL, std::memory_order_relaxed);
  hdr->producer_pid.store(0ULL, std::memory_order_relaxed);
  hdr->actor_id_counter.store(1ULL, std::memory_order_relaxed);

  for (std::size_t i = 0U; i < config.slot_count; ++i) {
    auto* seq =
        reinterpret_cast<std::atomic<std::uint64_t>*>(impl->base + kHeaderSize + i * slot_stride);
    seq->store(static_cast<std::uint64_t>(i), std::memory_order_relaxed);
  }
  hdr->producer_state.store(static_cast<std::uint32_t>(ShmProducerState::kInit),
                            std::memory_order_release);

  out.reset(new ShmRing(std::move(impl)));
  return Verdict::kClean;
}

Verdict ShmRing::Open(std::string_view name, std::unique_ptr<ShmRing>& out, Diagnostic& error) {
  out.reset();
  if (!IsValidName(name)) {
    return SetErr(Verdict::kMalformedInput, error, "invalid_shm_name",
                  "SHM ring name must match [A-Za-z0-9._-]{1,64} without '..'");
  }
  auto impl = std::make_unique<Impl>();
  impl->name = std::string(name);
  impl->os_name = MakeOsShmNameUtf8(name);
  impl->instance_id = GlobalInstanceCounter().fetch_add(1ULL, std::memory_order_relaxed);
  impl->creator = false;

#if RF_PAL_WINDOWS
  const std::filesystem::path wp = pal::Utf8ToPath(impl->os_name);
  impl->mapping = ::OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, wp.c_str());
  if (impl->mapping == nullptr) {
    return SetErr(Verdict::kMalformedInput, error, "shm_not_found", "SHM ring not found");
  }
  void* hdr_view = ::MapViewOfFile(impl->mapping, FILE_MAP_ALL_ACCESS, 0U, 0U, kHeaderSize);
  if (hdr_view == nullptr) {
    return SetErr(Verdict::kInternalError, error, "shm_map_failed", "MapViewOfFile header failed");
  }
  ShmStaticHeader snap{};
  std::memcpy(&snap, hdr_view, sizeof(ShmStaticHeader));
  ::UnmapViewOfFile(hdr_view);
#else
  impl->fd = ::shm_open(impl->os_name.c_str(), O_RDWR, 0600);
  if (impl->fd < 0) {
    return SetErr(Verdict::kMalformedInput, error, "shm_not_found", "SHM ring not found");
  }
  struct stat st = {};
  if (::fstat(impl->fd, &st) != 0 || st.st_size < 0 ||
      static_cast<std::uint64_t>(st.st_size) < static_cast<std::uint64_t>(kHeaderSize)) {
    return SetErr(Verdict::kMalformedInput, error, "shm_truncated", "SHM segment smaller than hdr");
  }
  void* hdr_view = ::mmap(nullptr, kHeaderSize, PROT_READ | PROT_WRITE, MAP_SHARED, impl->fd, 0);
  if (hdr_view == MAP_FAILED) {
    return SetErr(Verdict::kInternalError, error, "shm_mmap_failed", "mmap header failed");
  }
  ShmStaticHeader snap{};
  std::memcpy(&snap, hdr_view, sizeof(ShmStaticHeader));
  ::munmap(hdr_view, kHeaderSize);
#endif

  if (snap.magic != kShmMagic || snap.version != kShmVersion || snap.reserved0 != 0U) {
    return SetErr(Verdict::kMalformedInput, error, "shm_bad_header", "SHM magic/version mismatch");
  }
  if ((snap.flags & ~kShmFlagMpsc) != 0U) {
    return SetErr(Verdict::kMalformedInput, error, "shm_invalid_flags",
                  "unsupported SHM ring flag bits");
  }
  if (snap.header_crc32c != ComputeHeaderCrc(snap)) {
    return SetErr(Verdict::kMalformedInput, error, "shm_header_crc_mismatch",
                  "SHM control header CRC32C mismatch");
  }
  if (!IsPowerOfTwo(static_cast<std::size_t>(snap.slot_count)) || snap.slot_count < kShmMinSlots ||
      snap.slot_count > kShmMaxSlots || snap.payload_cap < kShmMinPayloadBytes ||
      snap.payload_cap > kShmMaxPayloadBytes ||
      snap.slot_stride !=
          AlignUp64(kSlotFixedHeaderBytes + static_cast<std::size_t>(snap.payload_cap))) {
    return SetErr(Verdict::kMalformedInput, error, "shm_invalid_geometry",
                  "SHM header geometry out of bounds");
  }
  if (snap.slot_count > (std::numeric_limits<std::size_t>::max() - kHeaderSize) /
                            static_cast<std::size_t>(snap.slot_stride)) {
    return SetErr(Verdict::kResourceExhaustion, error, "shm_size_overflow",
                  "SHM mapping size overflow");
  }
  const std::size_t total_bytes = kHeaderSize + static_cast<std::size_t>(snap.slot_count) *
                                                    static_cast<std::size_t>(snap.slot_stride);
  impl->mapping_bytes = total_bytes;

#if RF_PAL_WINDOWS
  void* full_view = ::MapViewOfFile(impl->mapping, FILE_MAP_ALL_ACCESS, 0U, 0U, total_bytes);
  if (full_view == nullptr) {
    return SetErr(Verdict::kInternalError, error, "shm_map_failed",
                  "MapViewOfFile full mapping failed");
  }
  impl->base = static_cast<std::uint8_t*>(full_view);
#else
  if (static_cast<std::uint64_t>(st.st_size) < static_cast<std::uint64_t>(total_bytes)) {
    return SetErr(Verdict::kMalformedInput, error, "shm_truncated",
                  "SHM segment smaller than declared geometry");
  }
  void* full_view = ::mmap(nullptr, total_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, impl->fd, 0);
  if (full_view == MAP_FAILED) {
    return SetErr(Verdict::kInternalError, error, "shm_mmap_failed", "mmap full mapping failed");
  }
  impl->base = static_cast<std::uint8_t*>(full_view);
#endif

  const std::size_t sn_len = ::strnlen(snap.service_name, kShmServiceNameCap);
  impl->cached_service_name.assign(snap.service_name, sn_len);
  out.reset(new ShmRing(std::move(impl)));
  return Verdict::kClean;
}

void ShmRing::AttachProducer() noexcept {
  if (!impl_ || impl_->base == nullptr) {
    return;
  }
  auto* hdr = impl_->Header();
  hdr->producer_pid.store(pal::CurrentProcessId(), std::memory_order_release);
  hdr->producer_state.store(static_cast<std::uint32_t>(ShmProducerState::kActive),
                            std::memory_order_release);
}

void ShmRing::MarkProducerExit() noexcept {
  if (!impl_ || impl_->base == nullptr) {
    return;
  }
  auto* hdr = impl_->Header();
  hdr->producer_state.store(static_cast<std::uint32_t>(ShmProducerState::kCleanExit),
                            std::memory_order_release);
}

bool ShmRing::IsProducerAlive() const noexcept {
  if (!impl_ || impl_->base == nullptr) {
    return false;
  }
  const auto* hdr = impl_->Header();
  const auto st =
      static_cast<ShmProducerState>(hdr->producer_state.load(std::memory_order_acquire));
  if (st == ShmProducerState::kCleanExit) {
    return false;
  }
  const std::uint64_t pid = hdr->producer_pid.load(std::memory_order_acquire);
  if (pid == 0ULL) {
    return st == ShmProducerState::kInit;
  }
  if (CheckPidAlive(pid)) {
    return true;
  }
  return false;
}

RecordStatus ShmRing::TryPublish(const ShmPublishInput& input, EventId* out_event_id) noexcept {
  if (!impl_ || impl_->base == nullptr) {
    return RecordStatus::kInvalidInput;
  }
  if (!IsValidShmEventKind(input.kind)) {
    return RecordStatus::kInvalidInput;
  }
  if ((input.op_descriptor.size() > 0U && input.op_descriptor.data() == nullptr) ||
      (input.causal_deps.size() > 0U && input.causal_deps.data() == nullptr) ||
      (input.input_bytes.size() > 0U && input.input_bytes.data() == nullptr) ||
      (input.output_bytes.size() > 0U && input.output_bytes.data() == nullptr) ||
      (input.state_snapshot_bytes.size() > 0U && input.state_snapshot_bytes.data() == nullptr)) {
    return RecordStatus::kInvalidInput;
  }

  auto* hdr = impl_->Header();
  const std::size_t payload_cap = static_cast<std::size_t>(hdr->geom.payload_cap);
  std::size_t used_payload = 0U;
  if (!ValidateAndComputeUsed(input, payload_cap, used_payload)) {
    hdr->dropped_oversize.fetch_add(1ULL, std::memory_order_relaxed);
    return RecordStatus::kDroppedOversize;
  }

  std::uint64_t hlc_packed = 0ULL;
  if (input.trace_ctx != nullptr) {
    if (!PackHlc64(input.trace_ctx->hlc_ns, input.trace_ctx->hlc_logical, hlc_packed)) {
      return RecordStatus::kInvalidInput;
    }
  }

  std::uint64_t pos = 0ULL;
  const bool mpsc = (hdr->geom.flags & kShmFlagMpsc) != 0U;
  if (!mpsc) {
    pos = hdr->write_ticket.load(std::memory_order_relaxed);
    auto* slot_seq = reinterpret_cast<std::atomic<std::uint64_t>*>(impl_->SlotPtr(pos));
    const std::uint64_t seq = slot_seq->load(std::memory_order_acquire);
    const std::int64_t diff = static_cast<std::int64_t>(seq - pos);
    if (diff != 0) {
      hdr->dropped_full.fetch_add(1ULL, std::memory_order_relaxed);
      return RecordStatus::kDroppedRingFull;
    }
    hdr->write_ticket.store(pos + 1ULL, std::memory_order_relaxed);
  } else {
    const std::size_t max_tries = static_cast<std::size_t>(hdr->geom.slot_count) * 4U + 64U;
    bool claimed = false;
    pos = hdr->write_ticket.load(std::memory_order_relaxed);
    for (std::size_t attempt = 0U; attempt < max_tries; ++attempt) {
      auto* slot_seq = reinterpret_cast<std::atomic<std::uint64_t>*>(impl_->SlotPtr(pos));
      const std::uint64_t seq = slot_seq->load(std::memory_order_acquire);
      const std::int64_t diff = static_cast<std::int64_t>(seq - pos);
      if (diff == 0) {
        if (hdr->write_ticket.compare_exchange_weak(pos, pos + 1ULL, std::memory_order_relaxed,
                                                    std::memory_order_relaxed)) {
          claimed = true;
          break;
        }
      } else if (diff < 0) {
        hdr->dropped_full.fetch_add(1ULL, std::memory_order_relaxed);
        return RecordStatus::kDroppedRingFull;
      } else {
        pos = hdr->write_ticket.load(std::memory_order_relaxed);
      }
    }
    if (!claimed) {
      hdr->dropped_full.fetch_add(1ULL, std::memory_order_relaxed);
      return RecordStatus::kDroppedRingFull;
    }
  }

  // Zero-alloc per-thread actor/sequence fallback when caller passes 0.
  std::uint64_t actor_id = input.actor_id;
  std::uint64_t seq_in_actor = input.seq_in_actor;
  if (actor_id == 0ULL || seq_in_actor == 0ULL) {
    ThreadLocalSlotState& tls = GetTlsState();
    if (tls.ring_instance != impl_->instance_id) {
      tls.ring_instance = impl_->instance_id;
      tls.actor_id = hdr->actor_id_counter.fetch_add(1ULL, std::memory_order_relaxed);
      tls.next_seq = 1ULL;
    }
    if (actor_id == 0ULL) {
      actor_id = tls.actor_id;
    }
    if (seq_in_actor == 0ULL) {
      seq_in_actor = tls.next_seq++;
    }
  }

  const std::uint64_t event_id = hdr->event_id_counter.fetch_add(1ULL, std::memory_order_relaxed);
  std::uint8_t* slot_base = impl_->SlotPtr(pos);
  pal::WriteLe64(slot_base + 8U, event_id);
  pal::WriteLe64(slot_base + 16U, actor_id);
  pal::WriteLe64(slot_base + 24U, seq_in_actor);
  slot_base[32] = static_cast<std::uint8_t>(input.kind);
  slot_base[33] = static_cast<std::uint8_t>(
      input.event_flags | (input.state_snapshot_bytes.empty() ? 0U : kCpgFlagHasStateSnapshot));
  slot_base[34] = input.trace_ctx != nullptr ? 1U : 0U;
  slot_base[35] = 0U;
  if (input.trace_ctx != nullptr) {
    pal::WriteLe64(slot_base + 40U, input.trace_ctx->trace_id_hi);
    pal::WriteLe64(slot_base + 48U, input.trace_ctx->trace_id_lo);
    pal::WriteLe64(slot_base + 56U, input.trace_ctx->origin_node_id);
    pal::WriteLe64(slot_base + 64U, input.trace_ctx->origin_event_id);
    pal::WriteLe64(slot_base + 72U, hlc_packed);
    pal::WriteLe32(slot_base + 80U, input.trace_ctx->flags);
  } else {
    std::memset(slot_base + 40U, 0, 44U);
  }
  pal::WriteLe32(slot_base + 84U, static_cast<std::uint32_t>(input.op_descriptor.size()));
  pal::WriteLe32(slot_base + 88U, static_cast<std::uint32_t>(input.input_bytes.size()));
  pal::WriteLe32(slot_base + 92U, static_cast<std::uint32_t>(input.output_bytes.size()));
  pal::WriteLe32(slot_base + 96U, static_cast<std::uint32_t>(input.state_snapshot_bytes.size()));
  pal::WriteLe32(slot_base + 100U, static_cast<std::uint32_t>(input.causal_deps.size()));

  std::uint8_t* dst = slot_base + kSlotFixedHeaderBytes;
  for (EventId dep : input.causal_deps) {
    pal::WriteLe64(dst, dep);
    dst += 8U;
  }
  if (!input.op_descriptor.empty()) {
    std::memcpy(dst, input.op_descriptor.data(), input.op_descriptor.size());
    dst += input.op_descriptor.size();
  }
  if (!input.input_bytes.empty()) {
    std::memcpy(dst, input.input_bytes.data(), input.input_bytes.size());
    dst += input.input_bytes.size();
  }
  if (!input.output_bytes.empty()) {
    std::memcpy(dst, input.output_bytes.data(), input.output_bytes.size());
    dst += input.output_bytes.size();
  }
  if (!input.state_snapshot_bytes.empty()) {
    std::memcpy(dst, input.state_snapshot_bytes.data(), input.state_snapshot_bytes.size());
  }

  pal::WriteLe32(slot_base + 36U, ComputeSlotCrc(slot_base, used_payload));
  auto* slot_seq = reinterpret_cast<std::atomic<std::uint64_t>*>(slot_base);
  slot_seq->store(pos + 1ULL, std::memory_order_release);
  hdr->published_count.fetch_add(1ULL, std::memory_order_relaxed);
  if (out_event_id != nullptr) {
    *out_event_id = event_id;
  }
  return RecordStatus::kOk;
}

ShmPollStatus ShmRing::TryConsume(ShmConsumedEvent& out) {
  if (!impl_ || impl_->base == nullptr) {
    return ShmPollStatus::kEmpty;
  }
  auto* hdr = impl_->Header();
  const std::uint64_t pos = hdr->read_ticket.load(std::memory_order_relaxed);
  std::uint8_t* slot_base = impl_->SlotPtr(pos);
  auto* slot_seq = reinterpret_cast<std::atomic<std::uint64_t>*>(slot_base);
  const std::uint64_t seq = slot_seq->load(std::memory_order_acquire);
  if (seq != pos + 1ULL) {
    return ShmPollStatus::kEmpty;
  }
  const bool ok =
      impl_->DecodeSlot(slot_base, static_cast<std::size_t>(hdr->geom.payload_cap), out);
  slot_seq->store(pos + hdr->geom.slot_count, std::memory_order_release);
  hdr->read_ticket.store(pos + 1ULL, std::memory_order_release);
  if (!ok) {
    out.crc_corrupt = true;
    hdr->torn_skipped.fetch_add(1ULL, std::memory_order_relaxed);
    return ShmPollStatus::kCorruptSlot;
  }
  hdr->consumed_count.fetch_add(1ULL, std::memory_order_relaxed);
  return ShmPollStatus::kEvent;
}

std::uint64_t ShmRing::RecoverAfterCrash(std::vector<ShmConsumedEvent>& out_events) {
  if (!impl_ || impl_->base == nullptr) {
    return 0ULL;
  }
  auto* hdr = impl_->Header();
  const std::uint64_t start = hdr->read_ticket.load(std::memory_order_relaxed);
  const std::uint64_t end = hdr->write_ticket.load(std::memory_order_acquire);
  if (end <= start) {
    return 0ULL;
  }
  const std::uint64_t span = std::min<std::uint64_t>(end - start, hdr->geom.slot_count);
  std::uint64_t lost = 0ULL;
  const std::size_t payload_cap = static_cast<std::size_t>(hdr->geom.payload_cap);
  for (std::uint64_t i = 0ULL; i < span; ++i) {
    const std::uint64_t pos = start + i;
    std::uint8_t* slot_base = impl_->SlotPtr(pos);
    auto* slot_seq = reinterpret_cast<std::atomic<std::uint64_t>*>(slot_base);
    const std::uint64_t seq = slot_seq->load(std::memory_order_acquire);
    if (seq == pos + 1ULL) {
      ShmConsumedEvent ev;
      if (impl_->DecodeSlot(slot_base, payload_cap, ev)) {
        out_events.push_back(std::move(ev));
        hdr->consumed_count.fetch_add(1ULL, std::memory_order_relaxed);
      } else {
        ++lost;
        hdr->torn_skipped.fetch_add(1ULL, std::memory_order_relaxed);
      }
    } else {
      ++lost;
      hdr->torn_skipped.fetch_add(1ULL, std::memory_order_relaxed);
    }
    slot_seq->store(pos + hdr->geom.slot_count, std::memory_order_release);
    hdr->read_ticket.store(pos + 1ULL, std::memory_order_release);
  }
  if (end - start > hdr->geom.slot_count) {
    lost += (end - start) - hdr->geom.slot_count;
  }
  return lost;
}

ShmRingStats ShmRing::Stats() const noexcept {
  ShmRingStats s;
  if (!impl_ || impl_->base == nullptr) {
    return s;
  }
  const auto* hdr = impl_->Header();
  s.published = hdr->published_count.load(std::memory_order_acquire);
  s.consumed = hdr->consumed_count.load(std::memory_order_acquire);
  s.dropped_full = hdr->dropped_full.load(std::memory_order_acquire);
  s.dropped_oversize = hdr->dropped_oversize.load(std::memory_order_acquire);
  s.torn_skipped = hdr->torn_skipped.load(std::memory_order_acquire);
  s.node_id = hdr->geom.node_id;
  // Snapshot state & pid once, and re-check state if PID looks dead to prevent
  // a false crash report when the producer exits cleanly mid-poll.
  s.producer_state =
      static_cast<ShmProducerState>(hdr->producer_state.load(std::memory_order_acquire));
  s.producer_pid = hdr->producer_pid.load(std::memory_order_acquire);
  if (s.producer_state == ShmProducerState::kCleanExit) {
    s.producer_alive = false;
  } else if (s.producer_pid == 0ULL) {
    s.producer_alive = (s.producer_state == ShmProducerState::kInit);
  } else {
    s.producer_alive = CheckPidAlive(s.producer_pid);
    if (!s.producer_alive) {
      const auto st_after =
          static_cast<ShmProducerState>(hdr->producer_state.load(std::memory_order_acquire));
      if (st_after == ShmProducerState::kCleanExit) {
        s.producer_state = st_after;
      }
    }
  }
  s.trigger_epoch = hdr->trigger_epoch.load(std::memory_order_acquire);
  s.trigger_reason = hdr->trigger_reason.load(std::memory_order_acquire);
  s.service_name = impl_->cached_service_name;
  return s;
}

void ShmRing::RequestDumpTrigger(std::uint32_t reason_code) noexcept {
  if (!impl_ || impl_->base == nullptr) {
    return;
  }
  auto* hdr = impl_->Header();
  const std::uint32_t clamped = (reason_code >= 1U && reason_code <= 4U)
                                    ? reason_code
                                    : static_cast<std::uint32_t>(ShmTriggerReason::kHostApi);
  hdr->trigger_reason.store(clamped, std::memory_order_release);
  (void)hdr->trigger_epoch.fetch_add(1ULL, std::memory_order_acq_rel);
}

ShmTriggerSignal ShmRing::PollDumpTrigger() const noexcept {
  ShmTriggerSignal sig;
  if (!impl_ || impl_->base == nullptr) {
    return sig;
  }
  const auto* hdr = impl_->Header();
  sig.epoch = hdr->trigger_epoch.load(std::memory_order_acquire);
  if (sig.epoch > 0ULL) {
    sig.reason = hdr->trigger_reason.load(std::memory_order_acquire);
  }
  return sig;
}

std::uint64_t ShmRing::NodeId() const noexcept {
  return (impl_ && impl_->base != nullptr) ? impl_->Header()->geom.node_id : 0ULL;
}

std::string_view ShmRing::ServiceName() const noexcept {
  return impl_ ? std::string_view(impl_->cached_service_name) : std::string_view{};
}

std::size_t ShmRing::SlotCount() const noexcept {
  return (impl_ && impl_->base != nullptr)
             ? static_cast<std::size_t>(impl_->Header()->geom.slot_count)
             : 0U;
}

std::size_t ShmRing::PayloadCapacity() const noexcept {
  return (impl_ && impl_->base != nullptr)
             ? static_cast<std::size_t>(impl_->Header()->geom.payload_cap)
             : 0U;
}

std::uint32_t ShmRing::Flags() const noexcept {
  return (impl_ && impl_->base != nullptr) ? impl_->Header()->geom.flags : 0U;
}

void ShmRing::UnlinkIfPosix(std::string_view name) noexcept {
#if !RF_PAL_WINDOWS
  if (IsValidName(name)) {
    const std::string os_name = MakeOsShmNameUtf8(name);
    (void)::shm_unlink(os_name.c_str());
  }
#else
  (void)name;
#endif
}

bool ShmRing::DebugSimulateTornSlotWrite() noexcept {
  if (!impl_ || impl_->base == nullptr) {
    return false;
  }
  auto* hdr = impl_->Header();
  const std::uint64_t pos = hdr->write_ticket.load(std::memory_order_relaxed);
  auto* slot_seq = reinterpret_cast<std::atomic<std::uint64_t>*>(impl_->SlotPtr(pos));
  if (slot_seq->load(std::memory_order_acquire) != pos) {
    return false;
  }
  // Claim ticket without storing seq = pos + 1 (exact mid-write crash state).
  hdr->write_ticket.store(pos + 1ULL, std::memory_order_release);
  std::memset(impl_->SlotPtr(pos) + 8U, 0xA5, 32U);
  return true;
}

}  // namespace replayfold
