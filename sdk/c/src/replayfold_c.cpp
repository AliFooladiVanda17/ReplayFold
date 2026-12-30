#include "replayfold/replayfold_c.h"
#include "pal.hpp"

#include "replayfold/cpg_format.hpp"
#include "replayfold/distributed.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/proof_bundle.hpp"
#include "replayfold/recorder.hpp"
#include "replayfold/shm_ring.hpp"
#include "replayfold/types.hpp"
#include "safe_io.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <istream>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <streambuf>
#include <string>
#include <string_view>
#include <vector>

namespace {

// Compile-time guarantees that C99 ABI constants stay locked to core enums.
static_assert(RF_EVENT_OP == static_cast<std::uint32_t>(replayfold::CpgEventKind::kOp));
static_assert(RF_EVENT_SPAWN == static_cast<std::uint32_t>(replayfold::CpgEventKind::kSpawn));
static_assert(RF_EVENT_JOIN == static_cast<std::uint32_t>(replayfold::CpgEventKind::kJoin));
static_assert(RF_EVENT_SYNC_SEND ==
              static_cast<std::uint32_t>(replayfold::CpgEventKind::kSyncSend));
static_assert(RF_EVENT_SYNC_RECV ==
              static_cast<std::uint32_t>(replayfold::CpgEventKind::kSyncRecv));
static_assert(RF_EVENT_CHECKPOINT ==
              static_cast<std::uint32_t>(replayfold::CpgEventKind::kCheckpoint));
static_assert(RF_EVENT_DISCONTINUITY_GAP ==
              static_cast<std::uint32_t>(replayfold::CpgEventKind::kDiscontinuityGap));
static_assert(RF_EVENT_THREAD_EXIT ==
              static_cast<std::uint32_t>(replayfold::CpgEventKind::kThreadExit));
static_assert(RF_EVENT_METADATA == static_cast<std::uint32_t>(replayfold::CpgEventKind::kMetadata));
static_assert(RF_EVENT_SEND == static_cast<std::uint32_t>(replayfold::CpgEventKind::kSend));
static_assert(RF_EVENT_RECV == static_cast<std::uint32_t>(replayfold::CpgEventKind::kRecv));
static_assert(RF_EVENT_TRIGGER == static_cast<std::uint32_t>(replayfold::CpgEventKind::kTrigger));

static_assert(RF_BACKPRESSURE_BLOCK ==
              static_cast<std::uint32_t>(replayfold::BackpressurePolicy::kBlock));
static_assert(RF_BACKPRESSURE_DROP_WITH_MARKER ==
              static_cast<std::uint32_t>(replayfold::BackpressurePolicy::kDropWithMarker));
static_assert(RF_BACKPRESSURE_FLUSH_ASYNC ==
              static_cast<std::uint32_t>(replayfold::BackpressurePolicy::kFlushAsync));

static_assert(RF_OVERSIZE_DROP_WITH_MARKER ==
              static_cast<std::uint32_t>(replayfold::OversizePolicy::kDropWithMarker));
static_assert(RF_OVERSIZE_TRUNCATE_WITH_FLAG ==
              static_cast<std::uint32_t>(replayfold::OversizePolicy::kTruncateWithFlag));

static_assert(RF_MONITOR_SATISFIED ==
              static_cast<std::uint32_t>(replayfold::MonitorStatus::kSatisfied));
static_assert(RF_MONITOR_VIOLATED ==
              static_cast<std::uint32_t>(replayfold::MonitorStatus::kViolated));
static_assert(RF_MONITOR_INCONCLUSIVE_GAP ==
              static_cast<std::uint32_t>(replayfold::MonitorStatus::kInconclusiveDueToGap));

static_assert(RF_TRACE_FORMAT_RFTB ==
              static_cast<std::uint32_t>(replayfold::RfbdTraceFormat::kRftb));
static_assert(RF_TRACE_FORMAT_RFTF ==
              static_cast<std::uint32_t>(replayfold::RfbdTraceFormat::kRftf));

// Zero non-trivial namespace-scope globals exist in this translation unit so
// probes invoked during global C++ constructors, destructors, or atexit handlers
// never hit SIOF / SDOF hazards.
std::atomic<std::uint32_t>& GlobalActiveFlag() noexcept {
  static std::atomic<std::uint32_t> g_active{0U};
  return g_active;
}

using ErrnoGuard = replayfold::pal::ErrnoGleGuard;

bool IsValidAbiStruct(std::uint32_t struct_size, std::uint32_t abi_version,
                      std::size_t expected_size, std::uint32_t min_minor = 0U) noexcept {
  const std::uint32_t major = abi_version >> 16U;
  const std::uint32_t minor = abi_version & 0xFFFFU;
  if (major != RF_ABI_VERSION_MAJOR || minor < min_minor) {
    return false;
  }
  if (struct_size < expected_size) {
    return false;
  }
  if (minor <= RF_ABI_VERSION_MINOR && struct_size != expected_size) {
    return false;
  }
  return true;
}

template <typename T>
bool CheckStructHeader(const T* ptr, rf_status_t& out_err) noexcept {
  if (ptr == nullptr) {
    out_err = RF_ERR_INVALID_ARG;
    return false;
  }
  if (!IsValidAbiStruct(ptr->struct_size, ptr->abi_version, sizeof(T), 0U)) {
    out_err = RF_ERR_ABI_MISMATCH;
    return false;
  }
  return true;
}

template <typename T>
bool CheckV11StructHeader(const T* ptr, rf_status_t& out_err) noexcept {
  if (ptr == nullptr) {
    out_err = RF_ERR_INVALID_ARG;
    return false;
  }
  if (!IsValidAbiStruct(ptr->struct_size, ptr->abi_version, sizeof(T), 1U)) {
    out_err = RF_ERR_ABI_MISMATCH;
    return false;
  }
  return true;
}

bool ValidateAllocator(const rf_allocator_t& alloc, rf_status_t& out_err) noexcept {
  if (alloc.alloc_fn == nullptr && alloc.free_fn == nullptr) {
    // Allow zero-initialized optional allocator inside rf_context_options_t.
    if (alloc.struct_size == 0U && alloc.abi_version == 0U) {
      return true;
    }
    if (!IsValidAbiStruct(alloc.struct_size, alloc.abi_version, sizeof(rf_allocator_t))) {
      out_err = RF_ERR_ABI_MISMATCH;
      return false;
    }
    return true;
  }
  if (alloc.alloc_fn == nullptr || alloc.free_fn == nullptr) {
    out_err = RF_ERR_INVALID_ARG;
    return false;
  }
  if (!IsValidAbiStruct(alloc.struct_size, alloc.abi_version, sizeof(rf_allocator_t))) {
    out_err = RF_ERR_ABI_MISMATCH;
    return false;
  }
  return true;
}

void* DefaultAlloc(std::size_t size, std::size_t align) noexcept {
  if (align > alignof(std::max_align_t)) {
    return ::operator new(size, std::align_val_t{align}, std::nothrow);
  }
  return ::operator new(size, std::nothrow);
}

void DefaultFree(void* ptr, std::size_t align) noexcept {
  if (ptr == nullptr) {
    return;
  }
  if (align > alignof(std::max_align_t)) {
    ::operator delete(ptr, std::align_val_t{align});
  } else {
    ::operator delete(ptr);
  }
}

template <typename T, typename... Args>
T* AllocObject(const rf_allocator_t& alloc, Args&&... args) {
  void* mem = nullptr;
  if (alloc.alloc_fn != nullptr) {
    mem = alloc.alloc_fn(alloc.user_data, sizeof(T), alignof(T));
  } else {
    mem = DefaultAlloc(sizeof(T), alignof(T));
  }
  if (mem == nullptr) {
    return nullptr;
  }
  try {
    return ::new (mem) T(std::forward<Args>(args)...);
  } catch (...) {
    if (alloc.free_fn != nullptr) {
      alloc.free_fn(alloc.user_data, mem, sizeof(T), alignof(T));
    } else {
      DefaultFree(mem, alignof(T));
    }
    throw;
  }
}

template <typename T>
void FreeObject(const rf_allocator_t& alloc, T* ptr) noexcept {
  if (ptr == nullptr) {
    return;
  }
  ptr->~T();
  if (alloc.free_fn != nullptr) {
    alloc.free_fn(alloc.user_data, ptr, sizeof(T), alignof(T));
  } else {
    DefaultFree(ptr, alignof(T));
  }
}

void CopyCStringTrunc(char* dst, std::size_t cap, std::string_view src) noexcept {
  if (dst == nullptr || cap == 0U) {
    return;
  }
  const std::size_t n = (src.size() < cap - 1U) ? src.size() : (cap - 1U);
  if (n > 0U) {
    std::memcpy(dst, src.data(), n);
  }
  dst[n] = '\0';
}

rf_status_t CopyStringToCaller(std::string_view src, char* out_buf, std::size_t buf_cap,
                               std::size_t* out_len) noexcept {
  const std::size_t needed = src.size() + 1U;
  if (out_len != nullptr) {
    *out_len = needed;
  }
  if (out_buf == nullptr || buf_cap < needed) {
    return RF_ERR_BUFFER_TOO_SMALL;
  }
  if (!src.empty()) {
    std::memcpy(out_buf, src.data(), src.size());
  }
  out_buf[src.size()] = '\0';
  return RF_OK;
}

std::filesystem::path Utf8PathFromC(const char* utf8) {
  return replayfold::pal::Utf8ToPath(utf8);
}

class MemorySpanStreambuf final : public std::streambuf {
public:
  explicit MemorySpanStreambuf(std::vector<std::uint8_t>& bytes) noexcept {
    char* begin = reinterpret_cast<char*>(bytes.data());
    char* end = begin + static_cast<std::ptrdiff_t>(bytes.size());
    setg(begin, begin, end);
  }

protected:
  pos_type seekoff(off_type off, std::ios_base::seekdir dir,
                   std::ios_base::openmode which) override {
    if ((which & std::ios_base::in) == 0) {
      return pos_type(off_type(-1));
    }
    const off_type size = static_cast<off_type>(egptr() - eback());
    off_type base = 0;
    if (dir == std::ios_base::beg) {
      base = 0;
    } else if (dir == std::ios_base::cur) {
      base = static_cast<off_type>(gptr() - eback());
    } else if (dir == std::ios_base::end) {
      base = size;
    } else {
      return pos_type(off_type(-1));
    }
    if (off < -base || off > size - base) {
      return pos_type(off_type(-1));
    }
    const off_type target = base + off;
    setg(eback(), eback() + target, egptr());
    return pos_type(target);
  }

  pos_type seekpos(pos_type pos, std::ios_base::openmode which) override {
    return seekoff(off_type(pos), std::ios_base::beg, which);
  }
};

rf_status_t VerdictToRfStatus(replayfold::Verdict v) noexcept {
  switch (v) {
    case replayfold::Verdict::kClean:
      return RF_OK;
    case replayfold::Verdict::kMalformedInput:
      return RF_ERR_MALFORMED;
    case replayfold::Verdict::kResourceExhaustion:
      return RF_ERR_RESOURCE_LIMIT;
    case replayfold::Verdict::kTargetReproduced:
    case replayfold::Verdict::kDifferentFailure:
    case replayfold::Verdict::kInvalidHistory:
      return RF_ERR_VIOLATION;
    case replayfold::Verdict::kBudgetExhausted:
      return RF_ERR_RESOURCE_LIMIT;
    case replayfold::Verdict::kCancelled:
      return RF_ERR_STOPPED;
    case replayfold::Verdict::kInternalError:
      return RF_ERR_INTERNAL;
  }
  return RF_ERR_INTERNAL;
}

rf_status_t RecordStatusToRfStatus(replayfold::RecordStatus s) noexcept {
  switch (s) {
    case replayfold::RecordStatus::kOk:
      return RF_OK;
    case replayfold::RecordStatus::kDroppedRingFull:
      return RF_ERR_DROPPED_RING_FULL;
    case replayfold::RecordStatus::kDroppedOversize:
      return RF_ERR_DROPPED_OVERSIZE;
    case replayfold::RecordStatus::kStopped:
      return RF_ERR_STOPPED;
    case replayfold::RecordStatus::kConsumerError:
      return RF_ERR_IO;
    case replayfold::RecordStatus::kInvalidInput:
      return RF_ERR_INVALID_ARG;
  }
  return RF_ERR_INTERNAL;
}

void TranslateEventDesc(const rf_event_desc_t& d, replayfold::EventInput& out) noexcept {
  out = replayfold::EventInput{};
  const std::uint32_t kind = (d.kind == 0U) ? static_cast<std::uint32_t>(RF_EVENT_OP) : d.kind;
  out.kind = static_cast<replayfold::CpgEventKind>(kind);
  if (d.op_descriptor != nullptr && d.op_descriptor_len > 0U) {
    out.op_descriptor = std::string_view(d.op_descriptor, d.op_descriptor_len);
  }
  if (d.causal_deps != nullptr && d.causal_dep_count > 0U) {
    out.causal_deps = std::span<const replayfold::EventId>(d.causal_deps, d.causal_dep_count);
  }
  if (d.input_bytes != nullptr && d.input_len > 0U) {
    out.input_bytes = std::span<const std::uint8_t>(d.input_bytes, d.input_len);
  }
  if (d.output_bytes != nullptr && d.output_len > 0U) {
    out.output_bytes = std::span<const std::uint8_t>(d.output_bytes, d.output_len);
  }
  if (d.has_state_snapshot != 0U && d.state_snapshot_bytes != nullptr &&
      d.state_snapshot_len > 0U) {
    out.state_snapshot_bytes =
        std::span<const std::uint8_t>(d.state_snapshot_bytes, d.state_snapshot_len);
    out.has_state_snapshot = true;
  }
}

bool ValidateEventDesc(const rf_event_desc_t* desc, rf_status_t& err) noexcept {
  if (!CheckStructHeader(desc, err)) {
    return false;
  }
  if ((desc->op_descriptor_len > 0U && desc->op_descriptor == nullptr) ||
      (desc->causal_dep_count > 0U && desc->causal_deps == nullptr) ||
      (desc->input_len > 0U && desc->input_bytes == nullptr) ||
      (desc->output_len > 0U && desc->output_bytes == nullptr) ||
      (desc->state_snapshot_len > 0U && desc->state_snapshot_bytes == nullptr)) {
    err = RF_ERR_INVALID_ARG;
    return false;
  }
  if (desc->kind != 0U && (desc->kind < RF_EVENT_OP || desc->kind > RF_EVENT_TRIGGER)) {
    err = RF_ERR_INVALID_ARG;
    return false;
  }
  return true;
}

replayfold::Verdict LoadEventsAuto(const std::filesystem::path& path,
                                   std::vector<replayfold::CpgEvent>& out_events,
                                   replayfold::RfbdTraceFormat& out_fmt,
                                   std::vector<std::uint8_t>& out_raw, std::uint64_t& out_trace_id,
                                   bool validate_unique_ids, bool decode_events,
                                   replayfold::Diagnostic& diag) {
  out_events.clear();
  out_trace_id = 0ULL;
  const replayfold::Verdict rv =
      replayfold::ReadRegularFileSafe(path, 512ULL * 1024ULL * 1024ULL, out_raw, diag);
  if (rv != replayfold::Verdict::kClean) {
    return rv;
  }
  if (out_raw.size() < 4U) {
    diag = {"truncated_header", "trace shorter than 4-byte magic header", 0U, 0U, 0U};
    return replayfold::Verdict::kMalformedInput;
  }
  if (out_raw.size() > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max())) {
    diag = {"trace_too_large", "trace exceeds addressable stream buffer size", 0U, 0U, 0U};
    return replayfold::Verdict::kResourceExhaustion;
  }
  if (out_raw[0] == 'R' && out_raw[1] == 'F' && out_raw[2] == 'T' && out_raw[3] == 'B') {
    out_fmt = replayfold::RfbdTraceFormat::kRftb;
    MemorySpanStreambuf sbuf(out_raw);
    std::istream is(&sbuf);
    replayfold::CpgStreamReader reader;
    const replayfold::Verdict ov = reader.OpenStream(is, {}, validate_unique_ids, &diag);
    if (ov != replayfold::Verdict::kClean) {
      return ov;
    }
    out_trace_id = reader.Header().trace_id;
    if (!decode_events) {
      return replayfold::Verdict::kClean;
    }
    replayfold::CpgEvent ev;
    for (;;) {
      replayfold::CpgReadStatus st = replayfold::CpgReadStatus::kEvent;
      const replayfold::Verdict nv = reader.NextEvent(ev, st, diag);
      if (nv != replayfold::Verdict::kClean) {
        return nv;
      }
      if (st == replayfold::CpgReadStatus::kEndOfFile) {
        break;
      }
      out_events.push_back(std::move(ev));
    }
    if (reader.EofStatus() != replayfold::CpgEofStatus::kEofComplete) {
      diag = {"incomplete_rftb_trace", "RFTB trace truncated or missing EOF trailer", 0U, 0U, 0U};
      return replayfold::Verdict::kMalformedInput;
    }
    return replayfold::Verdict::kClean;
  }
  if (out_raw[0] == 'R' && out_raw[1] == 'F' && out_raw[2] == 'T' && out_raw[3] == 'F') {
    out_fmt = replayfold::RfbdTraceFormat::kRftf;
    replayfold::FoldedTrace folded;
    const replayfold::Verdict dv =
        replayfold::FoldedTrace::DecodeBytes(out_raw, replayfold::FoldLimits{}, true, folded, diag);
    if (dv != replayfold::Verdict::kClean) {
      return dv;
    }
    constexpr std::uint32_t kLossyFlags = replayfold::kFoldFlagLossyCanonicalized |
                                          replayfold::kFoldFlagDropMetadata |
                                          replayfold::kFoldFlagDropSnapshots;
    if ((folded.FeatureFlags() & kLossyFlags) != 0U ||
        folded.Mode() != replayfold::FoldMode::kBitIdentical) {
      diag = {"lossy_folded_trace", "cannot validate lossy RFTF trace", 0U, 0U, 0U};
      return replayfold::Verdict::kMalformedInput;
    }
    out_trace_id = folded.TraceId();
    if (!decode_events) {
      return replayfold::Verdict::kClean;
    }
    return folded.Unfold(out_events, diag);
  }
  diag = {"unknown_magic", "expected RFTB or RFTF magic header", 0U, 0U, 0U};
  return replayfold::Verdict::kMalformedInput;
}

void FillMonitorReport(const replayfold::MonitorReport& src, rf_monitor_report_t& dst) noexcept {
  dst.status = static_cast<std::uint32_t>(src.status);
  dst.saw_gap = src.saw_gap ? 1U : 0U;
  dst.saw_truncation = src.saw_truncation ? 1U : 0U;
  dst.causal_order_valid = src.causal_order_valid ? 1U : 0U;
  dst.total_events = src.total_events;
  dst.gap_events = src.gap_events;
  dst.dropped_events = src.dropped_events;
  dst.truncated_events = src.truncated_events;
  dst.first_violating_event_id = src.first_violating_event_id;
  dst.first_violating_step = src.first_violating_step;
  std::memcpy(dst.spec_hash, src.spec_hash.data(), 32U);
  CopyCStringTrunc(dst.first_violating_rule_id, sizeof(dst.first_violating_rule_id),
                   src.first_violating_rule_id);
}

void FillBundleSummary(const replayfold::ProofBundleSummary& src,
                       rf_bundle_summary_t& dst) noexcept {
  dst.trace_format = static_cast<std::uint32_t>(src.trace_format);
  dst.verdict = static_cast<std::uint32_t>(src.verdict);
  dst.saw_gap = src.saw_gap ? 1U : 0U;
  dst.saw_truncation = src.saw_truncation ? 1U : 0U;
  dst.causal_order_checked = src.causal_order_checked ? 1U : 0U;
  dst.minimized = src.minimized ? 1U : 0U;
  dst.has_tla = src.has_tla ? 1U : 0U;
  dst.has_smt = src.has_smt ? 1U : 0U;
  dst.monitor_rechecked = src.monitor_rechecked ? 1U : 0U;
  dst.reserved0 = 0U;
  dst.trace_id = src.trace_id;
  dst.trace_event_count = src.trace_event_count;
  dst.first_violating_event_id = src.first_violating_event_id;
  std::memcpy(dst.trace_merkle_root, src.trace_merkle_root.data(), 32U);
  std::memcpy(dst.spec_hash, src.spec_hash.data(), 32U);
  std::memcpy(dst.binding_hash, src.binding_hash.data(), 32U);
  CopyCStringTrunc(dst.first_violating_rule_id, sizeof(dst.first_violating_rule_id),
                   src.first_violating_rule_id);
}

}  // namespace

struct rf_context {
  rf_allocator_t alloc{};
  std::atomic<std::uint32_t> active{0U};
  mutable std::mutex mu;
  rf_seams_t seams{};
  mutable std::string last_error;

  void SetError(std::string_view msg) const {
    std::lock_guard<std::mutex> lk(mu);
    last_error.assign(msg.data(), msg.size());
  }

  void ClearError() const {
    std::lock_guard<std::mutex> lk(mu);
    last_error.clear();
  }

  rf_seams_t SnapshotSeams() const {
    std::lock_guard<std::mutex> lk(mu);
    return seams;
  }
};

struct rf_recorder {
  rf_allocator_t alloc{};
  rf_context_t* ctx = nullptr;
  std::unique_ptr<replayfold::Recorder> inner;
  std::mutex trace_ctx_mu;
  std::vector<replayfold::CpgTraceContextEntry> trace_contexts;
};

struct rf_shm_ring {
  rf_allocator_t alloc{};
  rf_context_t* ctx = nullptr;
  std::unique_ptr<replayfold::ShmRing> inner;
};

struct rf_monitor {
  rf_allocator_t alloc{};
  rf_context_t* ctx = nullptr;
  replayfold::MonitorEngine engine;
};

struct rf_replay {
  rf_allocator_t alloc{};
  rf_context_t* ctx = nullptr;
  std::vector<replayfold::CpgEvent> events;
  std::size_t cursor = 0U;
};

extern "C" {

RF_API uint32_t RF_CALL rf_abi_version(void) {
  return RF_ABI_VERSION;
}

RF_API const char* RF_CALL rf_version_string(void) {
  return "1.0.0";
}

RF_API const char* RF_CALL rf_status_string(rf_status_t status) {
  switch (status) {
    case RF_OK:
      return "ok";
    case RF_ERR_INVALID_ARG:
      return "invalid_arg";
    case RF_ERR_ABI_MISMATCH:
      return "abi_mismatch";
    case RF_ERR_OOM:
      return "out_of_memory";
    case RF_ERR_BUFFER_TOO_SMALL:
      return "buffer_too_small";
    case RF_ERR_IO:
      return "io_error";
    case RF_ERR_MALFORMED:
      return "malformed_input";
    case RF_ERR_VIOLATION:
      return "violation";
    case RF_ERR_INCONCLUSIVE_GAP:
      return "inconclusive_due_to_gap";
    case RF_ERR_RESOURCE_LIMIT:
      return "resource_limit";
    case RF_ERR_STOPPED:
      return "stopped";
    case RF_ERR_DROPPED_RING_FULL:
      return "dropped_ring_full";
    case RF_ERR_DROPPED_OVERSIZE:
      return "dropped_oversize";
    case RF_ERR_NOT_FOUND:
      return "not_found";
    case RF_ERR_INTERNAL:
      return "internal_error";
    default:
      return "unknown_status";
  }
}

RF_API rf_status_t RF_CALL rf_last_error_message(const rf_context_t* ctx, char* out_buf,
                                                 size_t buf_cap, size_t* out_len) {
  ErrnoGuard eg;
  if (ctx == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  try {
    std::string copy;
    {
      std::lock_guard<std::mutex> lk(ctx->mu);
      copy = ctx->last_error;
    }
    return CopyStringToCaller(copy, out_buf, buf_cap, out_len);
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_context_create(const rf_context_options_t* opts,
                                             rf_context_t** out_ctx) {
  ErrnoGuard eg;
  if (out_ctx == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  *out_ctx = nullptr;
  rf_allocator_t alloc{};
  std::uint32_t start_active = 0U;
  if (opts != nullptr) {
    rf_status_t err = RF_OK;
    if (!CheckStructHeader(opts, err)) {
      return err;
    }
    if (!ValidateAllocator(opts->allocator, err)) {
      return err;
    }
    if (opts->reserved0 != 0U) {
      return RF_ERR_INVALID_ARG;
    }
    alloc = opts->allocator;
    start_active = (opts->start_active != 0U) ? 1U : 0U;
  }
  try {
    rf_context_t* ctx = AllocObject<rf_context_t>(alloc);
    if (ctx == nullptr) {
      return RF_ERR_OOM;
    }
    ctx->alloc = alloc;
    ctx->active.store(start_active, std::memory_order_relaxed);
    ctx->seams.struct_size = static_cast<std::uint32_t>(sizeof(rf_seams_t));
    ctx->seams.abi_version = RF_ABI_VERSION;
    *out_ctx = ctx;
    return RF_OK;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API void RF_CALL rf_context_destroy(rf_context_t* ctx) {
  ErrnoGuard eg;
  if (ctx == nullptr) {
    return;
  }
  const rf_allocator_t alloc = ctx->alloc;
  FreeObject(alloc, ctx);
}

RF_API rf_status_t RF_CALL rf_context_set_active(rf_context_t* ctx, int32_t active) {
  if (ctx == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  ctx->active.store(active != 0 ? 1U : 0U, std::memory_order_relaxed);
  return RF_OK;
}

RF_API int32_t RF_CALL rf_context_is_active(const rf_context_t* ctx) {
  if (ctx == nullptr) {
    return 0;
  }
  return ctx->active.load(std::memory_order_relaxed) != 0U ? 1 : 0;
}

RF_API void RF_CALL rf_global_set_active(int32_t active) {
  GlobalActiveFlag().store(active != 0 ? 1U : 0U, std::memory_order_relaxed);
}

RF_API int32_t RF_CALL rf_global_is_active(void) {
  return GlobalActiveFlag().load(std::memory_order_relaxed) != 0U ? 1 : 0;
}

RF_API rf_status_t RF_CALL rf_context_set_seams(rf_context_t* ctx, const rf_seams_t* seams) {
  ErrnoGuard eg;
  if (ctx == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  rf_status_t err = RF_OK;
  if (!CheckStructHeader(seams, err)) {
    return err;
  }
  try {
    std::lock_guard<std::mutex> lk(ctx->mu);
    ctx->seams.struct_size = static_cast<std::uint32_t>(sizeof(rf_seams_t));
    ctx->seams.abi_version = RF_ABI_VERSION;
    ctx->seams.user_data = seams->user_data;
    ctx->seams.clock_now_ns = seams->clock_now_ns;
    ctx->seams.entropy_next_u64 = seams->entropy_next_u64;
    ctx->seams.schedule_yield = seams->schedule_yield;
    ctx->seams.io_hook = seams->io_hook;
    ctx->seams.env_get = seams->env_get;
    return RF_OK;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_context_get_seams(const rf_context_t* ctx, rf_seams_t* out_seams) {
  ErrnoGuard eg;
  if (ctx == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  rf_status_t err = RF_OK;
  if (!CheckStructHeader(out_seams, err)) {
    return err;
  }
  try {
    std::lock_guard<std::mutex> lk(ctx->mu);
    // Preserve caller's struct_size / abi_version for forward-compatible callers.
    out_seams->user_data = ctx->seams.user_data;
    out_seams->clock_now_ns = ctx->seams.clock_now_ns;
    out_seams->entropy_next_u64 = ctx->seams.entropy_next_u64;
    out_seams->schedule_yield = ctx->seams.schedule_yield;
    out_seams->io_hook = ctx->seams.io_hook;
    out_seams->env_get = ctx->seams.env_get;
    return RF_OK;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API uint64_t RF_CALL rf_seam_now_ns(const rf_context_t* ctx) {
  ErrnoGuard eg;
  if (ctx == nullptr) {
    return 0ULL;
  }
  try {
    const rf_seams_t s = ctx->SnapshotSeams();
    if (s.clock_now_ns != nullptr) {
      return s.clock_now_ns(s.user_data);
    }
    return 0ULL;
  } catch (...) {
    return 0ULL;
  }
}

RF_API uint64_t RF_CALL rf_seam_next_u64(const rf_context_t* ctx) {
  ErrnoGuard eg;
  if (ctx == nullptr) {
    return 0ULL;
  }
  try {
    const rf_seams_t s = ctx->SnapshotSeams();
    if (s.entropy_next_u64 != nullptr) {
      return s.entropy_next_u64(s.user_data);
    }
    return 0ULL;
  } catch (...) {
    return 0ULL;
  }
}

RF_API void RF_CALL rf_seam_yield(const rf_context_t* ctx, uint32_t site_id) {
  ErrnoGuard eg;
  if (ctx == nullptr) {
    return;
  }
  try {
    const rf_seams_t s = ctx->SnapshotSeams();
    if (s.schedule_yield != nullptr) {
      s.schedule_yield(s.user_data, site_id);
    }
  } catch (...) {
  }
}

RF_API void RF_CALL rf_seam_io(const rf_context_t* ctx, const char* op_name, uint64_t handle_id,
                               const uint8_t* data, size_t len, int32_t result_code) {
  ErrnoGuard eg;
  if (ctx == nullptr) {
    return;
  }
  try {
    const rf_seams_t s = ctx->SnapshotSeams();
    if (s.io_hook != nullptr) {
      s.io_hook(s.user_data, op_name != nullptr ? op_name : "", handle_id, data, len, result_code);
    }
  } catch (...) {
  }
}

RF_API rf_status_t RF_CALL rf_seam_get_env(const rf_context_t* ctx, const char* key, char* out_buf,
                                           size_t buf_cap, size_t* out_len) {
  ErrnoGuard eg;
  if (ctx == nullptr || key == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  try {
    const rf_seams_t s = ctx->SnapshotSeams();
    if (s.env_get == nullptr) {
      return RF_ERR_NOT_FOUND;
    }
    return s.env_get(s.user_data, key, out_buf, buf_cap, out_len);
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_recorder_open_file(rf_context_t* ctx, const char* path_utf8,
                                                 const rf_recorder_config_t* config,
                                                 rf_recorder_t** out_rec) {
  ErrnoGuard eg;
  if (ctx == nullptr || path_utf8 == nullptr || out_rec == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  *out_rec = nullptr;
  replayfold::RecorderConfig cfg;
  if (config != nullptr) {
    rf_status_t err = RF_OK;
    if (!CheckStructHeader(config, err)) {
      return err;
    }
    if (config->ring_capacity != 0U) {
      cfg.ring_capacity = config->ring_capacity;
    }
    if (config->high_watermark_percent != 0U) {
      cfg.high_watermark_percent = config->high_watermark_percent;
    }
    if (config->reserved0 != 0U) {
      return RF_ERR_INVALID_ARG;
    }
    if (config->backpressure_policy > RF_BACKPRESSURE_FLUSH_ASYNC ||
        config->oversize_policy > RF_OVERSIZE_TRUNCATE_WITH_FLAG) {
      return RF_ERR_INVALID_ARG;
    }
    cfg.backpressure = static_cast<replayfold::BackpressurePolicy>(config->backpressure_policy);
    cfg.oversize = static_cast<replayfold::OversizePolicy>(config->oversize_policy);
    if (config->flush_interval_ms != 0U) {
      cfg.flush_interval_ms = config->flush_interval_ms;
    }
    cfg.write_index = (config->write_index != 0U);
    cfg.force_overwrite = (config->force_overwrite != 0U);
    if (config->trace_id != 0ULL) {
      cfg.trace_id = config->trace_id;
    }
    cfg.seed = config->seed;
    cfg.feature_flags = config->feature_flags;
    if (config->max_chunk_events != 0U) {
      cfg.max_chunk_events = config->max_chunk_events;
    }
    if (config->max_chunk_bytes != 0ULL) {
      if (config->max_chunk_bytes >
          static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
        return RF_ERR_INVALID_ARG;
      }
      cfg.max_chunk_bytes = static_cast<std::size_t>(config->max_chunk_bytes);
    }
  }
  try {
    std::unique_ptr<replayfold::Recorder> inner;
    replayfold::Diagnostic diag;
    const replayfold::Verdict v =
        replayfold::Recorder::OpenFile(Utf8PathFromC(path_utf8), cfg, inner, diag);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      return VerdictToRfStatus(v);
    }
    rf_recorder_t* rec = AllocObject<rf_recorder_t>(ctx->alloc);
    if (rec == nullptr) {
      replayfold::Diagnostic stop_d;
      (void)inner->Stop(stop_d);
      return RF_ERR_OOM;
    }
    rec->alloc = ctx->alloc;
    rec->ctx = ctx;
    rec->inner = std::move(inner);
    ctx->ClearError();
    *out_rec = rec;
    return RF_OK;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (const std::exception& ex) {
    ctx->SetError(ex.what());
    return RF_ERR_INTERNAL;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_recorder_close(rf_recorder_t* rec) {
  ErrnoGuard eg;
  if (rec == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  rf_status_t status = RF_OK;
  const rf_allocator_t alloc = rec->alloc;
  try {
    if (rec->inner != nullptr) {
      std::vector<replayfold::CpgTraceContextEntry> ctx_entries;
      {
        std::lock_guard<std::mutex> lk(rec->trace_ctx_mu);
        ctx_entries = std::move(rec->trace_contexts);
        rec->trace_contexts.clear();
      }
      if (!ctx_entries.empty()) {
        constexpr std::size_t kMaxTraceCtxChunkEntries = 200000U;
        for (std::size_t off = 0U; off < ctx_entries.size(); off += kMaxTraceCtxChunkEntries) {
          const std::size_t cnt =
              std::min<std::size_t>(kMaxTraceCtxChunkEntries, ctx_entries.size() - off);
          replayfold::Diagnostic tc_diag;
          std::vector<std::uint8_t> tc_bytes;
          const replayfold::Verdict enc_v = replayfold::EncodeTraceContextTable(
              std::span<const replayfold::CpgTraceContextEntry>(ctx_entries.data() + off, cnt),
              tc_bytes, tc_diag);
          if (enc_v != replayfold::Verdict::kClean) {
            if (rec->ctx != nullptr) {
              rec->ctx->SetError(tc_diag.message);
            }
            status = VerdictToRfStatus(enc_v);
            break;
          }
          const replayfold::Verdict q_v = rec->inner->QueueOptionalChunk(
              static_cast<std::uint16_t>(replayfold::CpgChunkType::kTraceContextTable),
              static_cast<std::uint32_t>(cnt), std::move(tc_bytes), tc_diag);
          if (q_v != replayfold::Verdict::kClean) {
            if (rec->ctx != nullptr) {
              rec->ctx->SetError(tc_diag.message);
            }
            status = VerdictToRfStatus(q_v);
            break;
          }
        }
      }
      replayfold::Diagnostic diag;
      const replayfold::Verdict v = rec->inner->Stop(diag);
      if (v != replayfold::Verdict::kClean && status == RF_OK) {
        if (rec->ctx != nullptr) {
          rec->ctx->SetError(diag.message);
        }
        status = VerdictToRfStatus(v);
      }
    }
  } catch (const std::bad_alloc&) {
    status = RF_ERR_OOM;
  } catch (...) {
    status = RF_ERR_INTERNAL;
  }
  FreeObject(alloc, rec);
  return status;
}

RF_API uint64_t RF_CALL rf_recorder_actor_id(rf_recorder_t* rec) {
  ErrnoGuard eg;
  if (rec == nullptr || rec->inner == nullptr) {
    return 0ULL;
  }
  try {
    return rec->inner->CurrentActorId();
  } catch (...) {
    return 0ULL;
  }
}

RF_API rf_status_t RF_CALL rf_recorder_record_event(rf_recorder_t* rec, const rf_event_desc_t* desc,
                                                    uint64_t* out_event_id) {
  ErrnoGuard eg;
  if (rec == nullptr || rec->inner == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  rf_status_t err = RF_OK;
  if (!ValidateEventDesc(desc, err)) {
    return err;
  }
  try {
    replayfold::EventInput in;
    TranslateEventDesc(*desc, in);
    const replayfold::RecordStatus rs = rec->inner->Record(in, out_event_id);
    return RecordStatusToRfStatus(rs);
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_recorder_record_op(rf_recorder_t* rec, const char* op_utf8,
                                                 const uint8_t* input_bytes, size_t input_len,
                                                 const uint8_t* output_bytes, size_t output_len,
                                                 uint64_t* out_event_id) {
  ErrnoGuard eg;
  if (rec == nullptr || rec->inner == nullptr || op_utf8 == nullptr ||
      (input_len > 0U && input_bytes == nullptr) || (output_len > 0U && output_bytes == nullptr)) {
    return RF_ERR_INVALID_ARG;
  }
  try {
    const std::span<const std::uint8_t> in_sp =
        (input_len > 0U) ? std::span<const std::uint8_t>(input_bytes, input_len)
                         : std::span<const std::uint8_t>{};
    const std::span<const std::uint8_t> out_sp =
        (output_len > 0U) ? std::span<const std::uint8_t>(output_bytes, output_len)
                          : std::span<const std::uint8_t>{};
    return RecordStatusToRfStatus(rec->inner->RecordOp(op_utf8, in_sp, out_sp, out_event_id));
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_recorder_record_checkpoint(rf_recorder_t* rec, const char* op_utf8,
                                                         const uint8_t* state_json,
                                                         size_t state_json_len,
                                                         const uint64_t* causal_deps,
                                                         size_t dep_count, uint64_t* out_event_id) {
  ErrnoGuard eg;
  if (rec == nullptr || rec->inner == nullptr || op_utf8 == nullptr ||
      (state_json_len > 0U && state_json == nullptr) ||
      (dep_count > 0U && causal_deps == nullptr)) {
    return RF_ERR_INVALID_ARG;
  }
  try {
    replayfold::EventInput in;
    in.kind = replayfold::CpgEventKind::kCheckpoint;
    in.op_descriptor = op_utf8;
    in.has_state_snapshot = (state_json_len > 0U);
    if (state_json_len > 0U) {
      in.state_snapshot_bytes = std::span<const std::uint8_t>(state_json, state_json_len);
    }
    if (dep_count > 0U) {
      in.causal_deps = std::span<const replayfold::EventId>(causal_deps, dep_count);
    }
    return RecordStatusToRfStatus(rec->inner->Record(in, out_event_id));
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_recorder_flush(rf_recorder_t* rec, int32_t sync_storage) {
  ErrnoGuard eg;
  if (rec == nullptr || rec->inner == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  try {
    replayfold::Diagnostic diag;
    const replayfold::Verdict v = rec->inner->Flush(sync_storage != 0, diag);
    if (v != replayfold::Verdict::kClean && rec->ctx != nullptr) {
      rec->ctx->SetError(diag.message);
    }
    return VerdictToRfStatus(v);
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_recorder_get_stats(const rf_recorder_t* rec,
                                                 rf_recorder_stats_t* out_stats) {
  ErrnoGuard eg;
  if (rec == nullptr || rec->inner == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  rf_status_t err = RF_OK;
  if (!CheckStructHeader(out_stats, err)) {
    return err;
  }
  try {
    const replayfold::RecorderStats s = rec->inner->Stats();
    out_stats->produced = s.produced;
    out_stats->delivered_events = s.delivered_events;
    out_stats->delivered_gap_events = s.delivered_gap_events;
    out_stats->dropped_events = s.dropped_events;
    out_stats->dropped_ring_full = s.dropped_ring_full;
    out_stats->dropped_oversize = s.dropped_oversize;
    out_stats->consumer_io_errors = s.consumer_io_errors;
    out_stats->chunks_written = s.chunks_written;
    out_stats->registered_threads = s.registered_threads;
    out_stats->active_threads = s.active_threads;
    return RF_OK;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_monitor_create_from_json(rf_context_t* ctx, const char* spec_json,
                                                       size_t spec_json_len,
                                                       const rf_monitor_options_t* opts,
                                                       rf_monitor_t** out_mon) {
  ErrnoGuard eg;
  if (ctx == nullptr || spec_json == nullptr || out_mon == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  *out_mon = nullptr;
  replayfold::MonitorOptions mopts;
  if (opts != nullptr) {
    rf_status_t err = RF_OK;
    if (!CheckStructHeader(opts, err)) {
      return err;
    }
    if (opts->reserved0 != 0U) {
      return RF_ERR_INVALID_ARG;
    }
    mopts.enforce_causal_order = (opts->enforce_causal_order != 0U);
  }
  try {
    replayfold::MonitorSpec spec;
    replayfold::Diagnostic diag;
    replayfold::Verdict v = replayfold::ParseMonitorSpecJson(
        std::string_view(spec_json, spec_json_len), spec, diag, mopts.limits);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      return VerdictToRfStatus(v);
    }
    rf_monitor_t* mon = AllocObject<rf_monitor_t>(ctx->alloc);
    if (mon == nullptr) {
      return RF_ERR_OOM;
    }
    mon->alloc = ctx->alloc;
    mon->ctx = ctx;
    v = mon->engine.Init(spec, mopts, diag);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      FreeObject(ctx->alloc, mon);
      return VerdictToRfStatus(v);
    }
    *out_mon = mon;
    return RF_OK;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API void RF_CALL rf_monitor_destroy(rf_monitor_t* mon) {
  ErrnoGuard eg;
  if (mon == nullptr) {
    return;
  }
  const rf_allocator_t alloc = mon->alloc;
  FreeObject(alloc, mon);
}

RF_API rf_status_t RF_CALL rf_monitor_feed_event(rf_monitor_t* mon, uint64_t event_id,
                                                 uint64_t actor_id, uint64_t seq_in_actor,
                                                 const rf_event_desc_t* desc) {
  ErrnoGuard eg;
  if (mon == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  rf_status_t err = RF_OK;
  if (!ValidateEventDesc(desc, err)) {
    return err;
  }
  try {
    replayfold::CpgEvent ev;
    ev.event_id = event_id;
    ev.actor_id = actor_id;
    ev.seq_in_actor = seq_in_actor;
    ev.kind = static_cast<replayfold::CpgEventKind>(
        (desc->kind == 0U) ? static_cast<std::uint32_t>(RF_EVENT_OP) : desc->kind);
    if (desc->op_descriptor != nullptr && desc->op_descriptor_len > 0U) {
      ev.op_descriptor.assign(desc->op_descriptor, desc->op_descriptor_len);
    }
    if (desc->causal_deps != nullptr && desc->causal_dep_count > 0U) {
      ev.causal_deps.assign(desc->causal_deps, desc->causal_deps + desc->causal_dep_count);
    }
    if (desc->input_bytes != nullptr && desc->input_len > 0U) {
      ev.input_bytes.assign(desc->input_bytes, desc->input_bytes + desc->input_len);
    }
    if (desc->output_bytes != nullptr && desc->output_len > 0U) {
      ev.output_bytes.assign(desc->output_bytes, desc->output_bytes + desc->output_len);
    }
    if (desc->has_state_snapshot != 0U && desc->state_snapshot_bytes != nullptr &&
        desc->state_snapshot_len > 0U) {
      ev.state_snapshot_bytes.assign(desc->state_snapshot_bytes,
                                     desc->state_snapshot_bytes + desc->state_snapshot_len);
      ev.event_flags |= replayfold::kCpgFlagHasStateSnapshot;
    }
    replayfold::Diagnostic diag;
    const replayfold::Verdict v = mon->engine.FeedEvent(ev, diag);
    if (v != replayfold::Verdict::kClean && mon->ctx != nullptr) {
      mon->ctx->SetError(diag.message);
    }
    return VerdictToRfStatus(v);
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_monitor_finalize(rf_monitor_t* mon, rf_monitor_report_t* out_report) {
  ErrnoGuard eg;
  if (mon == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  rf_status_t err = RF_OK;
  if (!CheckStructHeader(out_report, err)) {
    return err;
  }
  try {
    replayfold::MonitorReport rep;
    replayfold::Diagnostic diag;
    const replayfold::Verdict v = mon->engine.Finalize(rep, diag);
    if (v != replayfold::Verdict::kClean) {
      if (mon->ctx != nullptr) {
        mon->ctx->SetError(diag.message);
      }
      return VerdictToRfStatus(v);
    }
    FillMonitorReport(rep, *out_report);
    if (rep.status == replayfold::MonitorStatus::kViolated) {
      return RF_ERR_VIOLATION;
    }
    if (rep.status == replayfold::MonitorStatus::kInconclusiveDueToGap) {
      return RF_ERR_INCONCLUSIVE_GAP;
    }
    return RF_OK;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_monitor_check_trace_file(rf_context_t* ctx, const char* trace_path,
                                                       const char* spec_path,
                                                       const rf_monitor_options_t* opts,
                                                       rf_monitor_report_t* out_report) {
  ErrnoGuard eg;
  if (ctx == nullptr || trace_path == nullptr || spec_path == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  rf_status_t err = RF_OK;
  if (!CheckStructHeader(out_report, err)) {
    return err;
  }
  replayfold::MonitorOptions mopts;
  if (opts != nullptr) {
    if (!CheckStructHeader(opts, err)) {
      return err;
    }
    if (opts->reserved0 != 0U) {
      return RF_ERR_INVALID_ARG;
    }
    mopts.enforce_causal_order = (opts->enforce_causal_order != 0U);
  }
  try {
    std::vector<std::uint8_t> spec_raw;
    replayfold::Diagnostic diag;
    replayfold::Verdict v = replayfold::ReadRegularFileSafe(
        Utf8PathFromC(spec_path), mopts.limits.max_spec_bytes, spec_raw, diag);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      return VerdictToRfStatus(v);
    }
    replayfold::MonitorSpec spec;
    v = replayfold::ParseMonitorSpecJson(
        std::string_view(reinterpret_cast<const char*>(spec_raw.data()), spec_raw.size()), spec,
        diag, mopts.limits);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      return VerdictToRfStatus(v);
    }
    std::vector<replayfold::CpgEvent> events;
    replayfold::RfbdTraceFormat fmt = replayfold::RfbdTraceFormat::kRftb;
    std::vector<std::uint8_t> raw_trace;
    std::uint64_t trace_id = 0ULL;
    v = LoadEventsAuto(Utf8PathFromC(trace_path), events, fmt, raw_trace, trace_id, false, true,
                       diag);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      return VerdictToRfStatus(v);
    }
    replayfold::MonitorReport rep;
    v = replayfold::CheckTraceWithMonitor(events, spec, mopts, rep, diag);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      return VerdictToRfStatus(v);
    }
    FillMonitorReport(rep, *out_report);
    if (rep.status == replayfold::MonitorStatus::kViolated) {
      return RF_ERR_VIOLATION;
    }
    if (rep.status == replayfold::MonitorStatus::kInconclusiveDueToGap) {
      return RF_ERR_INCONCLUSIVE_GAP;
    }
    return RF_OK;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_replay_open_file(rf_context_t* ctx, const char* trace_path,
                                               rf_replay_t** out_replay) {
  ErrnoGuard eg;
  if (ctx == nullptr || trace_path == nullptr || out_replay == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  *out_replay = nullptr;
  try {
    std::vector<replayfold::CpgEvent> events;
    replayfold::RfbdTraceFormat fmt = replayfold::RfbdTraceFormat::kRftb;
    std::vector<std::uint8_t> raw_trace;
    std::uint64_t trace_id = 0ULL;
    replayfold::Diagnostic diag;
    const replayfold::Verdict v = LoadEventsAuto(Utf8PathFromC(trace_path), events, fmt, raw_trace,
                                                 trace_id, true, true, diag);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      return VerdictToRfStatus(v);
    }
    rf_replay_t* rep = AllocObject<rf_replay_t>(ctx->alloc);
    if (rep == nullptr) {
      return RF_ERR_OOM;
    }
    rep->alloc = ctx->alloc;
    rep->ctx = ctx;
    rep->events = std::move(events);
    rep->cursor = 0U;
    *out_replay = rep;
    return RF_OK;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API void RF_CALL rf_replay_close(rf_replay_t* replay) {
  ErrnoGuard eg;
  if (replay == nullptr) {
    return;
  }
  const rf_allocator_t alloc = replay->alloc;
  FreeObject(alloc, replay);
}

RF_API rf_status_t RF_CALL rf_replay_event_count(const rf_replay_t* replay, uint64_t* out_count) {
  ErrnoGuard eg;
  if (replay == nullptr || out_count == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  *out_count = static_cast<std::uint64_t>(replay->events.size());
  return RF_OK;
}

RF_API rf_status_t RF_CALL rf_replay_reset(rf_replay_t* replay) {
  ErrnoGuard eg;
  if (replay == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  replay->cursor = 0U;
  return RF_OK;
}

RF_API rf_status_t RF_CALL rf_replay_seek(rf_replay_t* replay, uint64_t index) {
  ErrnoGuard eg;
  if (replay == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  if (index > replay->events.size()) {
    return RF_ERR_INVALID_ARG;
  }
  replay->cursor = static_cast<std::size_t>(index);
  return RF_OK;
}

RF_API rf_status_t RF_CALL rf_replay_next_event(rf_replay_t* replay, rf_decoded_event_t* out_event,
                                                char* op_buf, size_t op_cap, uint8_t* state_buf,
                                                size_t state_cap) {
  ErrnoGuard eg;
  if (replay == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  rf_status_t err = RF_OK;
  if (!CheckStructHeader(out_event, err)) {
    return err;
  }
  if (replay->cursor >= replay->events.size()) {
    return RF_ERR_STOPPED;
  }
  const replayfold::CpgEvent& ev = replay->events[replay->cursor];
  out_event->event_id = ev.event_id;
  out_event->actor_id = ev.actor_id;
  out_event->seq_in_actor = ev.seq_in_actor;
  out_event->kind = static_cast<std::uint32_t>(ev.kind);
  out_event->event_flags = ev.event_flags;
  out_event->op_len = ev.op_descriptor.size();
  out_event->dep_count = ev.causal_deps.size();
  out_event->input_len = ev.input_bytes.size();
  out_event->output_len = ev.output_bytes.size();
  out_event->state_snapshot_len = ev.state_snapshot_bytes.size();

  if (op_buf != nullptr) {
    if (ev.op_descriptor.size() >= std::numeric_limits<std::size_t>::max() ||
        op_cap < ev.op_descriptor.size() + 1U) {
      return RF_ERR_BUFFER_TOO_SMALL;
    }
  }
  if (state_buf != nullptr && !ev.state_snapshot_bytes.empty()) {
    if (state_cap < ev.state_snapshot_bytes.size()) {
      return RF_ERR_BUFFER_TOO_SMALL;
    }
  }
  if (op_buf != nullptr) {
    CopyCStringTrunc(op_buf, op_cap, ev.op_descriptor);
  }
  if (state_buf != nullptr && !ev.state_snapshot_bytes.empty()) {
    std::memcpy(state_buf, ev.state_snapshot_bytes.data(), ev.state_snapshot_bytes.size());
  }
  ++replay->cursor;
  return RF_OK;
}

RF_API rf_status_t RF_CALL rf_bundle_create_file(rf_context_t* ctx,
                                                 const rf_bundle_create_options_t* opts,
                                                 rf_bundle_summary_t* out_summary) {
  ErrnoGuard eg;
  if (ctx == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  rf_status_t err = RF_OK;
  if (!CheckStructHeader(opts, err)) {
    return err;
  }
  if (out_summary != nullptr && !CheckStructHeader(out_summary, err)) {
    return err;
  }
  if (opts->trace_path == nullptr || opts->spec_path == nullptr ||
      opts->out_bundle_path == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  try {
    replayfold::ProofBundleCreateOptions bopts;
    replayfold::Diagnostic diag;
    std::vector<std::uint8_t> spec_raw;
    replayfold::Verdict v = replayfold::ReadRegularFileSafe(
        Utf8PathFromC(opts->spec_path), bopts.limits.monitor_limits.max_spec_bytes, spec_raw, diag);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      return VerdictToRfStatus(v);
    }
    v = replayfold::ParseMonitorSpecJson(
        std::string_view(reinterpret_cast<const char*>(spec_raw.data()), spec_raw.size()),
        bopts.spec, diag, bopts.limits.monitor_limits);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      return VerdictToRfStatus(v);
    }
    std::vector<replayfold::CpgEvent> unused_events;
    std::vector<std::uint8_t> trace_raw;
    v = LoadEventsAuto(Utf8PathFromC(opts->trace_path), unused_events, bopts.trace_format,
                       trace_raw, bopts.trace_id, false, false, diag);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      return VerdictToRfStatus(v);
    }
    bopts.trace_bytes = trace_raw;
    bopts.include_tla = (opts->include_tla != 0U);
    bopts.include_smt = (opts->include_smt != 0U);
    bopts.minimized = (opts->minimized != 0U);
    bopts.monitor_options.enforce_causal_order = (opts->enforce_causal_order != 0U);
    if (opts->has_original_root != 0U) {
      replayfold::Digest256 d{};
      std::memcpy(d.data(), opts->original_merkle_root, 32U);
      bopts.original_merkle_root = d;
    }
    std::vector<std::uint8_t> bundle_bytes;
    replayfold::ProofBundleSummary sum;
    v = replayfold::CreateProofBundleBytes(bopts, bundle_bytes, sum, diag);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      return VerdictToRfStatus(v);
    }
    v = replayfold::WriteBytesFileSafe(Utf8PathFromC(opts->out_bundle_path), bundle_bytes,
                                       opts->force_overwrite != 0U, diag);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      return VerdictToRfStatus(v);
    }
    if (out_summary != nullptr) {
      FillBundleSummary(sum, *out_summary);
    }
    return RF_OK;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_bundle_verify_file(rf_context_t* ctx,
                                                 const rf_bundle_verify_options_t* opts,
                                                 rf_bundle_summary_t* out_summary) {
  ErrnoGuard eg;
  if (ctx == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  rf_status_t err = RF_OK;
  if (!CheckStructHeader(opts, err)) {
    return err;
  }
  if (out_summary != nullptr && !CheckStructHeader(out_summary, err)) {
    return err;
  }
  if (opts->bundle_path == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  try {
    replayfold::ProofBundleVerifyOptions vopts;
    vopts.recheck_monitor = (opts->recheck_monitor != 0U);
    vopts.require_causal_order_checked = (opts->require_causal_order_checked != 0U);
    if (opts->has_expected_spec_hash != 0U) {
      replayfold::Digest256 d{};
      std::memcpy(d.data(), opts->expected_spec_hash, 32U);
      vopts.expected_spec_hash = d;
    }
    if (opts->has_expected_trace_root != 0U) {
      replayfold::Digest256 d{};
      std::memcpy(d.data(), opts->expected_trace_root, 32U);
      vopts.expected_trace_root = d;
    }
    replayfold::ProofBundleSummary sum;
    replayfold::Diagnostic diag;
    const replayfold::Verdict v = replayfold::ReadAndVerifyProofBundleFile(
        Utf8PathFromC(opts->bundle_path), vopts, sum, diag);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      return VerdictToRfStatus(v);
    }
    if (out_summary != nullptr) {
      FillBundleSummary(sum, *out_summary);
    }
    return RF_OK;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

/* --- v1.1 Distributed Causal Context & Shared-Memory Ring --- */

RF_API rf_status_t RF_CALL rf_trace_ctx_init(rf_trace_ctx_t* out_ctx, uint64_t trace_id_hi,
                                             uint64_t trace_id_lo, uint64_t origin_node_id,
                                             uint64_t origin_event_id, uint64_t hlc_ns,
                                             uint16_t hlc_logical, uint32_t flags) {
  if (out_ctx == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  RF_INIT_STRUCT(out_ctx, rf_trace_ctx_t);
  out_ctx->trace_id_hi = trace_id_hi;
  out_ctx->trace_id_lo = trace_id_lo;
  out_ctx->origin_node_id = origin_node_id;
  out_ctx->origin_event_id = origin_event_id;
  out_ctx->hlc_ns = hlc_ns;
  out_ctx->hlc_logical = hlc_logical;
  out_ctx->reserved0 = 0u;
  out_ctx->flags = flags;
  return RF_OK;
}

static replayfold::TraceContext FromCTraceCtx(const rf_trace_ctx_t& c) noexcept {
  replayfold::TraceContext tc;
  tc.trace_id_hi = c.trace_id_hi;
  tc.trace_id_lo = c.trace_id_lo;
  tc.origin_node_id = c.origin_node_id;
  tc.origin_event_id = c.origin_event_id;
  tc.hlc_ns = c.hlc_ns;
  tc.hlc_logical = c.hlc_logical;
  tc.flags = c.flags;
  return tc;
}

static void ToCTraceCtx(const replayfold::TraceContext& tc, rf_trace_ctx_t& out) noexcept {
  RF_INIT_STRUCT(&out, rf_trace_ctx_t);
  out.trace_id_hi = tc.trace_id_hi;
  out.trace_id_lo = tc.trace_id_lo;
  out.origin_node_id = tc.origin_node_id;
  out.origin_event_id = tc.origin_event_id;
  out.hlc_ns = tc.hlc_ns;
  out.hlc_logical = tc.hlc_logical;
  out.reserved0 = 0u;
  out.flags = tc.flags;
}

RF_API rf_status_t RF_CALL rf_trace_ctx_encode_wire32(const rf_trace_ctx_t* ctx,
                                                      uint8_t out_buf[RF_WIRE_HEADER_BYTES]) {
  ErrnoGuard eg;
  rf_status_t err = RF_OK;
  if (!CheckV11StructHeader(ctx, err)) {
    return err;
  }
  if (out_buf == nullptr || ctx->reserved0 != 0U) {
    return RF_ERR_INVALID_ARG;
  }
  try {
    replayfold::Diagnostic diag;
    const replayfold::Verdict v = replayfold::EncodeWireHeader32(
        FromCTraceCtx(*ctx), std::span<std::uint8_t, 32>(out_buf, 32U), diag);
    return v == replayfold::Verdict::kClean ? RF_OK : RF_ERR_INVALID_ARG;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_trace_ctx_decode_wire32(const uint8_t in_buf[RF_WIRE_HEADER_BYTES],
                                                      rf_trace_ctx_t* out_ctx) {
  ErrnoGuard eg;
  if (in_buf == nullptr || out_ctx == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  try {
    replayfold::TraceContext tc;
    replayfold::Diagnostic diag;
    const replayfold::Verdict v =
        replayfold::DecodeWireHeader32(std::span<const std::uint8_t, 32>(in_buf, 32U), tc, diag);
    if (v != replayfold::Verdict::kClean) {
      return RF_ERR_MALFORMED;
    }
    ToCTraceCtx(tc, *out_ctx);
    return RF_OK;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_trace_ctx_format_w3c(const rf_trace_ctx_t* ctx, char* tp_buf,
                                                   size_t tp_cap, size_t* tp_len, char* ts_buf,
                                                   size_t ts_cap, size_t* ts_len) {
  ErrnoGuard eg;
  rf_status_t err = RF_OK;
  if (!CheckV11StructHeader(ctx, err)) {
    return err;
  }
  if (ctx->reserved0 != 0U) {
    return RF_ERR_INVALID_ARG;
  }
  try {
    replayfold::Diagnostic diag;
    const replayfold::Verdict v = replayfold::FormatW3cTraceHeaders(
        FromCTraceCtx(*ctx), tp_buf, tp_cap, tp_len, ts_buf, ts_cap, ts_len, diag);
    if (v == replayfold::Verdict::kResourceExhaustion) {
      return RF_ERR_BUFFER_TOO_SMALL;
    }
    return v == replayfold::Verdict::kClean ? RF_OK : RF_ERR_INVALID_ARG;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_trace_ctx_parse_w3c(const char* traceparent, size_t tp_len,
                                                  const char* tracestate, size_t ts_len,
                                                  rf_trace_ctx_t* out_ctx) {
  ErrnoGuard eg;
  if (traceparent == nullptr || out_ctx == nullptr || (ts_len > 0U && tracestate == nullptr)) {
    return RF_ERR_INVALID_ARG;
  }
  try {
    replayfold::TraceContext tc;
    replayfold::Diagnostic diag;
    const std::string_view tp(traceparent, tp_len);
    const std::string_view ts = (tracestate != nullptr && ts_len > 0U)
                                    ? std::string_view(tracestate, ts_len)
                                    : std::string_view{};
    const replayfold::Verdict v = replayfold::ParseW3cTraceHeaders(tp, ts, tc, diag);
    if (v != replayfold::Verdict::kClean) {
      return RF_ERR_MALFORMED;
    }
    ToCTraceCtx(tc, *out_ctx);
    return RF_OK;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_recorder_record_send(rf_recorder_t* rec, const char* op_utf8,
                                                   uint64_t node_id,
                                                   const rf_trace_ctx_t* parent_ctx,
                                                   const uint8_t* payload, size_t payload_len,
                                                   rf_trace_ctx_t* out_msg_ctx,
                                                   uint64_t* out_event_id) {
  ErrnoGuard eg;
  if (rec == nullptr || rec->inner == nullptr || op_utf8 == nullptr ||
      (payload_len > 0U && payload == nullptr)) {
    return RF_ERR_INVALID_ARG;
  }
  rf_status_t err = RF_OK;
  if (parent_ctx != nullptr) {
    if (!CheckV11StructHeader(parent_ctx, err)) {
      return err;
    }
    if (parent_ctx->reserved0 != 0U) {
      return RF_ERR_INVALID_ARG;
    }
  }
  try {
    const std::size_t max_ctx = replayfold::CpgLimits{}.max_events;
    {
      std::lock_guard<std::mutex> lk(rec->trace_ctx_mu);
      if (rec->trace_contexts.size() >= max_ctx) {
        return RF_ERR_RESOURCE_LIMIT;
      }
    }
    replayfold::EventInput in;
    in.kind = replayfold::CpgEventKind::kSend;
    in.op_descriptor = op_utf8;
    if (payload_len > 0U) {
      in.input_bytes = std::span<const std::uint8_t>(payload, payload_len);
    }
    replayfold::EventId ev_id = 0ULL;
    const replayfold::RecordStatus rs = rec->inner->Record(in, &ev_id);
    if (rs != replayfold::RecordStatus::kOk) {
      return RecordStatusToRfStatus(rs);
    }
    replayfold::TraceContext tc;
    if (parent_ctx != nullptr) {
      tc = FromCTraceCtx(*parent_ctx);
    } else {
      tc.trace_id_lo = ev_id;
      tc.flags = replayfold::kTraceCtxFlagSampled | replayfold::kTraceCtxFlagHasHlc;
    }
    tc.origin_node_id = node_id;
    tc.origin_event_id = ev_id;
    const std::uint64_t wall_ns = replayfold::pal::MonotonicTimeNs();
    replayfold::AdvanceHlc(wall_ns, tc.hlc_ns, tc.hlc_logical);
    {
      std::lock_guard<std::mutex> lk(rec->trace_ctx_mu);
      if (rec->trace_contexts.size() >= max_ctx) {
        return RF_ERR_RESOURCE_LIMIT;
      }
      rec->trace_contexts.push_back(replayfold::CpgTraceContextEntry{ev_id, tc});
    }
    if (out_msg_ctx != nullptr) {
      ToCTraceCtx(tc, *out_msg_ctx);
    }
    if (out_event_id != nullptr) {
      *out_event_id = ev_id;
    }
    return RF_OK;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_recorder_record_recv(rf_recorder_t* rec, const char* op_utf8,
                                                   const rf_trace_ctx_t* rx_ctx,
                                                   const uint8_t* payload, size_t payload_len,
                                                   uint64_t* out_event_id) {
  ErrnoGuard eg;
  if (rec == nullptr || rec->inner == nullptr || op_utf8 == nullptr ||
      (payload_len > 0U && payload == nullptr)) {
    return RF_ERR_INVALID_ARG;
  }
  rf_status_t err = RF_OK;
  if (!CheckV11StructHeader(rx_ctx, err)) {
    return err;
  }
  if (rx_ctx->reserved0 != 0U) {
    return RF_ERR_INVALID_ARG;
  }
  try {
    const std::size_t max_ctx = replayfold::CpgLimits{}.max_events;
    {
      std::lock_guard<std::mutex> lk(rec->trace_ctx_mu);
      if (rec->trace_contexts.size() >= max_ctx) {
        return RF_ERR_RESOURCE_LIMIT;
      }
    }
    replayfold::EventInput in;
    in.kind = replayfold::CpgEventKind::kRecv;
    in.op_descriptor = op_utf8;
    if (payload_len > 0U) {
      in.input_bytes = std::span<const std::uint8_t>(payload, payload_len);
    }
    replayfold::EventId ev_id = 0ULL;
    const replayfold::RecordStatus rs = rec->inner->Record(in, &ev_id);
    if (rs != replayfold::RecordStatus::kOk) {
      return RecordStatusToRfStatus(rs);
    }
    {
      std::lock_guard<std::mutex> lk(rec->trace_ctx_mu);
      if (rec->trace_contexts.size() >= max_ctx) {
        return RF_ERR_RESOURCE_LIMIT;
      }
      rec->trace_contexts.push_back(
          replayfold::CpgTraceContextEntry{ev_id, FromCTraceCtx(*rx_ctx)});
    }
    if (out_event_id != nullptr) {
      *out_event_id = ev_id;
    }
    return RF_OK;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_shm_create(rf_context_t* ctx, const char* name_utf8,
                                         const rf_shm_config_t* cfg, rf_shm_ring_t** out_ring) {
  ErrnoGuard eg;
  if (ctx == nullptr || name_utf8 == nullptr || out_ring == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  *out_ring = nullptr;
  rf_status_t err = RF_OK;
  if (!CheckV11StructHeader(cfg, err)) {
    return err;
  }
  if (cfg->reserved0 != 0U) {
    return RF_ERR_INVALID_ARG;
  }
  try {
    replayfold::ShmRingConfig scfg;
    scfg.slot_count = cfg->slot_count > 0U ? cfg->slot_count : 4096U;
    scfg.slot_payload_bytes = cfg->slot_payload_bytes > 0U ? cfg->slot_payload_bytes : 512U;
    scfg.node_id = cfg->node_id > 0ULL ? cfg->node_id : 1ULL;
    scfg.flags = cfg->flags;
    const std::size_t sn_len = ::strnlen(cfg->service_name, sizeof(cfg->service_name));
    if (sn_len >= sizeof(cfg->service_name)) {
      return RF_ERR_INVALID_ARG;
    }
    scfg.service_name.assign(cfg->service_name, sn_len);

    std::unique_ptr<replayfold::ShmRing> inner;
    replayfold::Diagnostic diag;
    const replayfold::Verdict v = replayfold::ShmRing::Create(name_utf8, scfg, inner, diag);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      return VerdictToRfStatus(v);
    }
    inner->AttachProducer();
    auto* obj = AllocObject<rf_shm_ring>(ctx->alloc);
    if (obj == nullptr) {
      return RF_ERR_OOM;
    }
    obj->alloc = ctx->alloc;
    obj->ctx = ctx;
    obj->inner = std::move(inner);
    *out_ring = obj;
    return RF_OK;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_shm_open(rf_context_t* ctx, const char* name_utf8,
                                       rf_shm_ring_t** out_ring) {
  ErrnoGuard eg;
  if (ctx == nullptr || name_utf8 == nullptr || out_ring == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  *out_ring = nullptr;
  try {
    std::unique_ptr<replayfold::ShmRing> inner;
    replayfold::Diagnostic diag;
    const replayfold::Verdict v = replayfold::ShmRing::Open(name_utf8, inner, diag);
    if (v != replayfold::Verdict::kClean) {
      ctx->SetError(diag.message);
      return VerdictToRfStatus(v);
    }
    auto* obj = AllocObject<rf_shm_ring>(ctx->alloc);
    if (obj == nullptr) {
      return RF_ERR_OOM;
    }
    obj->alloc = ctx->alloc;
    obj->ctx = ctx;
    obj->inner = std::move(inner);
    *out_ring = obj;
    return RF_OK;
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API void RF_CALL rf_shm_close(rf_shm_ring_t* ring) {
  if (ring == nullptr) {
    return;
  }
  ErrnoGuard eg;
  const rf_allocator_t alloc = ring->alloc;
  FreeObject(alloc, ring);
}

RF_API rf_status_t RF_CALL rf_shm_publish(rf_shm_ring_t* ring, const rf_event_desc_t* desc,
                                          const rf_trace_ctx_t* trace_ctx, uint64_t* out_event_id) {
  if (ring == nullptr || ring->inner == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  rf_status_t err = RF_OK;
  if (!ValidateEventDesc(desc, err)) {
    return err;
  }
  if (trace_ctx != nullptr) {
    if (!CheckV11StructHeader(trace_ctx, err)) {
      return err;
    }
    if (trace_ctx->reserved0 != 0U) {
      return RF_ERR_INVALID_ARG;
    }
  }
  replayfold::ShmPublishInput in;
  in.kind = desc->kind == 0U ? replayfold::CpgEventKind::kOp
                             : static_cast<replayfold::CpgEventKind>(desc->kind);
  if (desc->op_descriptor != nullptr && desc->op_descriptor_len > 0U) {
    in.op_descriptor = std::string_view(desc->op_descriptor, desc->op_descriptor_len);
  }
  if (desc->causal_deps != nullptr && desc->causal_dep_count > 0U) {
    in.causal_deps =
        std::span<const replayfold::EventId>(desc->causal_deps, desc->causal_dep_count);
  }
  if (desc->input_bytes != nullptr && desc->input_len > 0U) {
    in.input_bytes = std::span<const std::uint8_t>(desc->input_bytes, desc->input_len);
  }
  if (desc->output_bytes != nullptr && desc->output_len > 0U) {
    in.output_bytes = std::span<const std::uint8_t>(desc->output_bytes, desc->output_len);
  }
  if (desc->has_state_snapshot != 0U && desc->state_snapshot_bytes != nullptr &&
      desc->state_snapshot_len > 0U) {
    in.state_snapshot_bytes =
        std::span<const std::uint8_t>(desc->state_snapshot_bytes, desc->state_snapshot_len);
  }
  replayfold::TraceContext tc;
  if (trace_ctx != nullptr) {
    tc = FromCTraceCtx(*trace_ctx);
    in.trace_ctx = &tc;
  }
  return RecordStatusToRfStatus(ring->inner->TryPublish(in, out_event_id));
}

RF_API rf_status_t RF_CALL rf_shm_mark_producer_exit(rf_shm_ring_t* ring) {
  if (ring == nullptr || ring->inner == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  ring->inner->MarkProducerExit();
  return RF_OK;
}

RF_API rf_status_t RF_CALL rf_shm_get_stats(const rf_shm_ring_t* ring, rf_shm_stats_t* out_stats) {
  if (ring == nullptr || ring->inner == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  rf_status_t err = RF_OK;
  if (!CheckV11StructHeader(out_stats, err)) {
    return err;
  }
  const replayfold::ShmRingStats st = ring->inner->Stats();
  out_stats->published = st.published;
  out_stats->consumed = st.consumed;
  out_stats->dropped_full = st.dropped_full;
  out_stats->dropped_oversize = st.dropped_oversize;
  out_stats->torn_skipped = st.torn_skipped;
  out_stats->producer_alive = st.producer_alive ? 1u : 0u;
  out_stats->producer_state = static_cast<uint32_t>(st.producer_state);
  return RF_OK;
}

RF_API rf_status_t RF_CALL rf_recorder_trigger_dump(rf_recorder_t* rec, uint32_t reason_code,
                                                    uint64_t* out_event_id) {
  if (rec == nullptr || rec->inner == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  ErrnoGuard eg;
  try {
    const std::uint32_t clamped = (reason_code >= 1U && reason_code <= 4U)
                                      ? reason_code
                                      : static_cast<std::uint32_t>(RF_TRIGGER_HOST_API);
    const std::string payload = std::string("{\"reason_code\":") + std::to_string(clamped) + "}";
    replayfold::EventInput in;
    in.kind = replayfold::CpgEventKind::kTrigger;
    in.op_descriptor = "flight_trigger";
    in.input_bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
    return RecordStatusToRfStatus(rec->inner->Record(in, out_event_id));
  } catch (const std::bad_alloc&) {
    return RF_ERR_OOM;
  } catch (...) {
    return RF_ERR_INTERNAL;
  }
}

RF_API rf_status_t RF_CALL rf_shm_trigger_dump(rf_shm_ring_t* ring, uint32_t reason_code) {
  if (ring == nullptr || ring->inner == nullptr) {
    return RF_ERR_INVALID_ARG;
  }
  ring->inner->RequestDumpTrigger(reason_code);
  return RF_OK;
}

} /* extern "C" */
