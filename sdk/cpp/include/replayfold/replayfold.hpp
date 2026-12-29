#ifndef REPLAYFOLD_CPP_WRAPPER_HPP
#define REPLAYFOLD_CPP_WRAPPER_HPP

/**
 * @file replayfold.hpp
 * @brief Thin, zero-overhead C++11–C++23 RAII wrapper over `replayfold_c.h`.
 *
 * Compatible with `-std=c++11` through `-std=c++23`, `-fno-exceptions -fno-rtti` (Clang/GCC),
 * and `/EHs-c- /GR-` (MSVC). All handles are move-only and mirror C99 ABI ownership rules:
 * destroy child handles (`Recorder`, `Monitor`, `Replay`) before `Context`.
 */

#include "replayfold/replayfold_c.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if __cplusplus >= 201703L
#define RF_CPP_NODISCARD [[nodiscard]]
#else
#define RF_CPP_NODISCARD
#endif

namespace replayfold_sdk {

/** @brief Move-only owner of `rf_context_t` with a cached relaxed atomic active flag. */
class Context {
public:
  Context() : handle_(NULL), active_(0u) {}

  ~Context() {
    reset();
  }

  Context(const Context&) = delete;
  Context& operator=(const Context&) = delete;

  Context(Context&& other) noexcept
      : handle_(other.handle_), active_(other.active_.load(std::memory_order_relaxed)) {
    other.handle_ = NULL;
    other.active_.store(0u, std::memory_order_relaxed);
  }

  Context& operator=(Context&& other) noexcept {
    if (this != &other) {
      reset();
      handle_ = other.handle_;
      active_.store(other.active_.load(std::memory_order_relaxed), std::memory_order_relaxed);
      other.handle_ = NULL;
      other.active_.store(0u, std::memory_order_relaxed);
    }
    return *this;
  }

  RF_CPP_NODISCARD rf_status_t init(const rf_context_options_t* opts = NULL) noexcept {
    reset();
    rf_context_t* raw = NULL;
    rf_status_t st = rf_context_create(opts, &raw);
    if (st == RF_OK && raw != NULL) {
      handle_ = raw;
      active_.store(rf_context_is_active(raw) != 0 ? 1u : 0u, std::memory_order_relaxed);
    }
    return st;
  }

  void reset() noexcept {
    if (handle_ != NULL) {
      rf_context_destroy(handle_);
      handle_ = NULL;
    }
    active_.store(0u, std::memory_order_relaxed);
  }

  RF_CPP_NODISCARD rf_status_t set_active(bool on) noexcept {
    if (handle_ == NULL) {
      return RF_ERR_INVALID_ARG;
    }
    rf_status_t st = rf_context_set_active(handle_, on ? 1 : 0);
    if (st == RF_OK) {
      active_.store(on ? 1u : 0u, std::memory_order_relaxed);
    }
    return st;
  }

  /*
   * Single relaxed atomic load on the dormant fast path (zero aliasing UB).
   * Do not mix concurrent Context::set_active() calls with direct
   * rf_context_set_active(ctx.raw(), ...) calls.
   */
  RF_CPP_NODISCARD bool is_active() const noexcept {
    return active_.load(std::memory_order_relaxed) != 0u;
  }

  RF_CPP_NODISCARD rf_status_t set_seams(const rf_seams_t& seams) noexcept {
    return rf_context_set_seams(handle_, &seams);
  }

  RF_CPP_NODISCARD rf_context_t* raw() const noexcept {
    return handle_;
  }

  RF_CPP_NODISCARD bool valid() const noexcept {
    return handle_ != NULL;
  }

private:
  rf_context_t* handle_;
  std::atomic<std::uint32_t> active_;
};

/** @brief Move-only owner of `rf_recorder_t`; recording methods are safe for concurrent producers.
 */
class Recorder {
public:
  Recorder() : handle_(NULL) {}

  ~Recorder() {
    (void)close();
  }

  Recorder(const Recorder&) = delete;
  Recorder& operator=(const Recorder&) = delete;

  Recorder(Recorder&& other) noexcept : handle_(other.handle_) {
    other.handle_ = NULL;
  }

  Recorder& operator=(Recorder&& other) noexcept {
    if (this != &other) {
      (void)close();
      handle_ = other.handle_;
      other.handle_ = NULL;
    }
    return *this;
  }

  RF_CPP_NODISCARD rf_status_t open_file(Context& ctx, const char* path_utf8,
                                         const rf_recorder_config_t* cfg = NULL) noexcept {
    (void)close();
    rf_recorder_t* raw = NULL;
    rf_status_t st = rf_recorder_open_file(ctx.raw(), path_utf8, cfg, &raw);
    if (st == RF_OK) {
      handle_ = raw;
    }
    return st;
  }

  rf_status_t close() noexcept {
    if (handle_ == NULL) {
      return RF_OK;
    }
    rf_recorder_t* r = handle_;
    handle_ = NULL;
    return rf_recorder_close(r);
  }

  RF_CPP_NODISCARD std::uint64_t actor_id() const noexcept {
    return handle_ != NULL ? rf_recorder_actor_id(handle_) : 0u;
  }

  rf_status_t record_op(const char* op_utf8, const std::uint8_t* input_bytes = NULL,
                        std::size_t input_len = 0u, const std::uint8_t* output_bytes = NULL,
                        std::size_t output_len = 0u, std::uint64_t* out_id = NULL) noexcept {
    return rf_recorder_record_op(handle_, op_utf8, input_bytes, input_len, output_bytes, output_len,
                                 out_id);
  }

  rf_status_t record_checkpoint(const char* op_utf8, const char* json_state, std::size_t json_len,
                                const std::uint64_t* deps = NULL, std::size_t dep_count = 0u,
                                std::uint64_t* out_id = NULL) noexcept {
    return rf_recorder_record_checkpoint(handle_, op_utf8,
                                         reinterpret_cast<const std::uint8_t*>(json_state),
                                         json_len, deps, dep_count, out_id);
  }

  rf_status_t record_event(const rf_event_desc_t& desc, std::uint64_t* out_id = NULL) noexcept {
    return rf_recorder_record_event(handle_, &desc, out_id);
  }

  rf_status_t flush(bool sync_storage = false) noexcept {
    return rf_recorder_flush(handle_, sync_storage ? 1 : 0);
  }

  rf_status_t trigger_dump(uint32_t reason_code = RF_TRIGGER_HOST_API,
                           std::uint64_t* out_id = NULL) noexcept {
    return rf_recorder_trigger_dump(handle_, reason_code, out_id);
  }

  RF_CPP_NODISCARD rf_status_t stats(rf_recorder_stats_t& out) const noexcept {
    RF_INIT_STRUCT(&out, rf_recorder_stats_t);
    return rf_recorder_get_stats(handle_, &out);
  }

  RF_CPP_NODISCARD rf_recorder_t* raw() const noexcept {
    return handle_;
  }

private:
  rf_recorder_t* handle_;
};

/** @brief Move-only owner of `rf_monitor_t` (single-threaded streaming evaluation). */
class Monitor {
public:
  Monitor() : handle_(NULL) {}

  ~Monitor() {
    reset();
  }

  Monitor(const Monitor&) = delete;
  Monitor& operator=(const Monitor&) = delete;

  Monitor(Monitor&& other) noexcept : handle_(other.handle_) {
    other.handle_ = NULL;
  }

  Monitor& operator=(Monitor&& other) noexcept {
    if (this != &other) {
      reset();
      handle_ = other.handle_;
      other.handle_ = NULL;
    }
    return *this;
  }

  RF_CPP_NODISCARD rf_status_t create_from_json(Context& ctx, const char* spec_json,
                                                std::size_t spec_len,
                                                const rf_monitor_options_t* opts = NULL) noexcept {
    reset();
    rf_monitor_t* raw = NULL;
    rf_status_t st = rf_monitor_create_from_json(ctx.raw(), spec_json, spec_len, opts, &raw);
    if (st == RF_OK) {
      handle_ = raw;
    }
    return st;
  }

  void reset() noexcept {
    if (handle_ != NULL) {
      rf_monitor_destroy(handle_);
      handle_ = NULL;
    }
  }

  rf_status_t feed(std::uint64_t event_id, std::uint64_t actor_id, std::uint64_t seq,
                   const rf_event_desc_t& desc) noexcept {
    return rf_monitor_feed_event(handle_, event_id, actor_id, seq, &desc);
  }

  RF_CPP_NODISCARD rf_status_t finalize(rf_monitor_report_t& out_report) noexcept {
    RF_INIT_STRUCT(&out_report, rf_monitor_report_t);
    return rf_monitor_finalize(handle_, &out_report);
  }

private:
  rf_monitor_t* handle_;
};

/** @brief Move-only owner of `rf_replay_t` (single-threaded deterministic replay cursor). */
class Replay {
public:
  Replay() : handle_(NULL) {}

  ~Replay() {
    reset();
  }

  Replay(const Replay&) = delete;
  Replay& operator=(const Replay&) = delete;

  Replay(Replay&& other) noexcept : handle_(other.handle_) {
    other.handle_ = NULL;
  }

  Replay& operator=(Replay&& other) noexcept {
    if (this != &other) {
      reset();
      handle_ = other.handle_;
      other.handle_ = NULL;
    }
    return *this;
  }

  RF_CPP_NODISCARD rf_status_t open_file(Context& ctx, const char* trace_path) noexcept {
    reset();
    rf_replay_t* raw = NULL;
    rf_status_t st = rf_replay_open_file(ctx.raw(), trace_path, &raw);
    if (st == RF_OK) {
      handle_ = raw;
    }
    return st;
  }

  void reset() noexcept {
    if (handle_ != NULL) {
      rf_replay_close(handle_);
      handle_ = NULL;
    }
  }

  RF_CPP_NODISCARD rf_status_t event_count(std::uint64_t& out_count) const noexcept {
    return rf_replay_event_count(handle_, &out_count);
  }

  rf_status_t rewind() noexcept {
    return rf_replay_reset(handle_);
  }

  rf_status_t seek(std::uint64_t index) noexcept {
    return rf_replay_seek(handle_, index);
  }

  rf_status_t next_event(rf_decoded_event_t& out_event, char* op_buf = NULL,
                         std::size_t op_cap = 0u, std::uint8_t* state_buf = NULL,
                         std::size_t state_cap = 0u) noexcept {
    RF_INIT_STRUCT(&out_event, rf_decoded_event_t);
    return rf_replay_next_event(handle_, &out_event, op_buf, op_cap, state_buf, state_cap);
  }

private:
  rf_replay_t* handle_;
};

/** @brief Thin C++11–23 no-exc wrapper for `rf_shm_ring_t` (zero-alloc SHM publish). */
class ShmRing {
public:
  ShmRing() : handle_(NULL) {}

  ~ShmRing() {
    reset();
  }

  ShmRing(const ShmRing&) = delete;
  ShmRing& operator=(const ShmRing&) = delete;

  ShmRing(ShmRing&& other) noexcept : handle_(other.handle_) {
    other.handle_ = NULL;
  }

  ShmRing& operator=(ShmRing&& other) noexcept {
    if (this != &other) {
      reset();
      handle_ = other.handle_;
      other.handle_ = NULL;
    }
    return *this;
  }

  RF_CPP_NODISCARD rf_status_t create(Context& ctx, const char* name_utf8,
                                      const rf_shm_config_t& cfg) noexcept {
    reset();
    rf_shm_ring_t* raw = NULL;
    rf_status_t st = rf_shm_create(ctx.raw(), name_utf8, &cfg, &raw);
    if (st == RF_OK) {
      handle_ = raw;
    }
    return st;
  }

  RF_CPP_NODISCARD rf_status_t open(Context& ctx, const char* name_utf8) noexcept {
    reset();
    rf_shm_ring_t* raw = NULL;
    rf_status_t st = rf_shm_open(ctx.raw(), name_utf8, &raw);
    if (st == RF_OK) {
      handle_ = raw;
    }
    return st;
  }

  void reset() noexcept {
    if (handle_ != NULL) {
      rf_shm_close(handle_);
      handle_ = NULL;
    }
  }

  rf_status_t publish(const rf_event_desc_t& desc, const rf_trace_ctx_t* trace_ctx = NULL,
                      std::uint64_t* out_id = NULL) noexcept {
    return rf_shm_publish(handle_, &desc, trace_ctx, out_id);
  }

  rf_status_t mark_producer_exit() noexcept {
    return rf_shm_mark_producer_exit(handle_);
  }

  rf_status_t trigger_dump(uint32_t reason_code = RF_TRIGGER_HOST_API) noexcept {
    return rf_shm_trigger_dump(handle_, reason_code);
  }

  RF_CPP_NODISCARD rf_status_t stats(rf_shm_stats_t& out) const noexcept {
    RF_INIT_STRUCT(&out, rf_shm_stats_t);
    return rf_shm_get_stats(handle_, &out);
  }

  RF_CPP_NODISCARD rf_shm_ring_t* raw() const noexcept {
    return handle_;
  }

private:
  rf_shm_ring_t* handle_;
};

} /* namespace replayfold_sdk */

/* --- C++11–C++23 Probe Macros with REPLAYFOLD_DISABLE Compile-Out --- */

#if defined(REPLAYFOLD_DISABLE)

#define RF_CPP_PROBE_OP(ctx_ref, rec_ref, op_lit) ((void)0)
#define RF_CPP_PROBE_CHECKPOINT(ctx_ref, rec_ref, op_lit, json_ptr, json_len, out_id_ptr) ((void)0)
/* Preserves host side-effect unconditionally in both enabled and disabled builds. */
#define RF_CPP_PRESERVE(expr) (expr)

#else

#define RF_CPP_PROBE_OP(ctx_ref, rec_ref, op_lit)           \
  do {                                                      \
    if ((ctx_ref).is_active() && (rec_ref).raw() != NULL) { \
      (void)(rec_ref).record_op((op_lit));                  \
    }                                                       \
  } while (0)

#define RF_CPP_PROBE_CHECKPOINT(ctx_ref, rec_ref, op_lit, json_ptr, json_len, out_id_ptr)          \
  do {                                                                                             \
    if ((ctx_ref).is_active() && (rec_ref).raw() != NULL) {                                        \
      (void)(rec_ref).record_checkpoint((op_lit), (json_ptr), (json_len), NULL, 0u, (out_id_ptr)); \
    }                                                                                              \
  } while (0)

#define RF_CPP_PRESERVE(expr) (expr)

#endif /* REPLAYFOLD_DISABLE */

#endif /* REPLAYFOLD_CPP_WRAPPER_HPP */
