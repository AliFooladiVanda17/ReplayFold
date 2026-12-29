#ifndef REPLAYFOLD_C_H
#define REPLAYFOLD_C_H

/**
 * @file replayfold_c.h
 * @brief ReplayFold ABI-Stable C99 Embeddable SDK (v1.2).
 *
 * Strict ISO C99 public interface with zero C++ types, zero STL exposure, and
 * zero exceptions crossing the extern "C" boundary. Every option/descriptor
 * struct carries `struct_size` and `abi_version` validated on entry
 * (`RF_ERR_ABI_MISMATCH` / `RF_ERR_INVALID_ARG`). Callers own all output buffers
 * and must destroy child handles (`rf_recorder_t`, `rf_monitor_t`, `rf_replay_t`)
 * before calling `rf_context_destroy()`.
 *
 * Ownership & error state: `rf_last_error_message()` is context-scoped and
 * protected internally; pass a valid `ctx` to read diagnostic text after errors.
 * All entry points translate `std::bad_alloc` to `RF_ERR_OOM` and unexpected
 * exceptions to `RF_ERR_INTERNAL`.
 *
 * Async-signal safety:
 *   SAFE:      rf_abi_version, rf_version_string, rf_global_is_active,
 *              rf_context_is_active (with a live, non-null ctx).
 *   FORBIDDEN: rf_context_create/destroy, rf_recorder_*, rf_monitor_*,
 *              rf_replay_*, rf_bundle_*, rf_last_error_message, and seam
 *              callbacks that lock or allocate.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- ABI Version & Export Macros --- */

#define RF_ABI_VERSION_MAJOR 1u
#define RF_ABI_VERSION_MINOR 2u
#define RF_ABI_VERSION (((uint32_t)RF_ABI_VERSION_MAJOR << 16u) | (uint32_t)RF_ABI_VERSION_MINOR)

#if defined(_WIN32) || defined(__CYGWIN__)
#if defined(RF_STATIC)
#define RF_API
#elif defined(RF_EXPORTS)
#define RF_API __declspec(dllexport)
#else
#define RF_API __declspec(dllimport)
#endif
#if defined(_MSC_VER)
#define RF_CALL __cdecl
#elif (defined(__GNUC__) || defined(__clang__)) && \
    (defined(__i386__) || defined(_M_IX86) || defined(__x86_64__) || defined(_M_X64))
#define RF_CALL __attribute__((cdecl))
#else
#define RF_CALL
#endif
#else
#if !defined(RF_STATIC) && (defined(__GNUC__) || defined(__clang__))
#define RF_API __attribute__((visibility("default")))
#else
#define RF_API
#endif
#define RF_CALL
#endif

#define RF_INIT_STRUCT(ptr, Type)                \
  do {                                           \
    memset((ptr), 0, sizeof(Type));              \
    (ptr)->struct_size = (uint32_t)sizeof(Type); \
    (ptr)->abi_version = RF_ABI_VERSION;         \
  } while (0)

/* --- Status Codes (explicit int32_t for stable ABI) --- */

typedef int32_t rf_status_t;
enum {
  RF_OK = 0,
  RF_ERR_INVALID_ARG = 1,
  RF_ERR_ABI_MISMATCH = 2,
  RF_ERR_OOM = 3,
  RF_ERR_BUFFER_TOO_SMALL = 4,
  RF_ERR_IO = 5,
  RF_ERR_MALFORMED = 6,
  RF_ERR_VIOLATION = 7,
  RF_ERR_INCONCLUSIVE_GAP = 8,
  RF_ERR_RESOURCE_LIMIT = 9,
  RF_ERR_STOPPED = 10,
  RF_ERR_DROPPED_RING_FULL = 11,
  RF_ERR_DROPPED_OVERSIZE = 12,
  RF_ERR_NOT_FOUND = 13,
  RF_ERR_INTERNAL = 14
};

/* --- Event Kinds, Backpressure & Monitor Verdicts --- */

enum {
  RF_EVENT_OP = 1u,
  RF_EVENT_SPAWN = 2u,
  RF_EVENT_JOIN = 3u,
  RF_EVENT_SYNC_SEND = 4u,
  RF_EVENT_SYNC_RECV = 5u,
  RF_EVENT_CHECKPOINT = 6u,
  RF_EVENT_DISCONTINUITY_GAP = 7u,
  RF_EVENT_THREAD_EXIT = 8u,
  RF_EVENT_METADATA = 9u,
  RF_EVENT_SEND = 10u,
  RF_EVENT_RECV = 11u,
  RF_EVENT_TRIGGER = 12u
};

/* --- Flight-Recorder Trigger Reasons (v1.2) --- */

enum {
  RF_TRIGGER_MONITOR_VIOLATED = 1u,
  RF_TRIGGER_LATENCY_SPIKE = 2u,
  RF_TRIGGER_HOST_API = 3u,
  RF_TRIGGER_OPERATOR = 4u
};

/* --- Distributed Trace Context & Shared-Memory Constants (v1.1) --- */

#define RF_WIRE_HEADER_BYTES 32u
#define RF_TRACEPARENT_LEN 55u

enum {
  RF_TRACE_CTX_FLAG_SAMPLED = 0x01u,
  RF_TRACE_CTX_FLAG_HAS_HLC = 0x02u,
  RF_TRACE_CTX_FLAG_RETRANSMIT = 0x04u
};

enum { RF_SHM_FLAG_MPSC = 0x01u };

enum {
  RF_BACKPRESSURE_BLOCK = 0u,
  RF_BACKPRESSURE_DROP_WITH_MARKER = 1u,
  RF_BACKPRESSURE_FLUSH_ASYNC = 2u
};

enum { RF_OVERSIZE_DROP_WITH_MARKER = 0u, RF_OVERSIZE_TRUNCATE_WITH_FLAG = 1u };

enum { RF_MONITOR_SATISFIED = 0u, RF_MONITOR_VIOLATED = 1u, RF_MONITOR_INCONCLUSIVE_GAP = 2u };

enum { RF_TRACE_FORMAT_RFTB = 1u, RF_TRACE_FORMAT_RFTF = 2u };

/* --- Opaque Handles --- */

typedef struct rf_context rf_context_t;
typedef struct rf_recorder rf_recorder_t;
typedef struct rf_monitor rf_monitor_t;
typedef struct rf_replay rf_replay_t;
typedef struct rf_shm_ring rf_shm_ring_t;

/* --- Custom Allocator Hook --- */

typedef void*(RF_CALL* rf_alloc_fn)(void* user_data, size_t size, size_t alignment);
typedef void(RF_CALL* rf_free_fn)(void* user_data, void* ptr, size_t size, size_t alignment);

typedef struct rf_allocator_s {
  uint32_t struct_size;
  uint32_t abi_version;
  void* user_data;
  rf_alloc_fn alloc_fn;
  rf_free_fn free_fn;
} rf_allocator_t;

/* --- Host Seam Hooks (clock / entropy / schedule / I/O / env) --- */

typedef uint64_t(RF_CALL* rf_clock_now_ns_fn)(void* user_data);
typedef uint64_t(RF_CALL* rf_entropy_next_u64_fn)(void* user_data);
typedef void(RF_CALL* rf_schedule_yield_fn)(void* user_data, uint32_t site_id);
typedef void(RF_CALL* rf_io_hook_fn)(void* user_data, const char* op_name, uint64_t handle_id,
                                     const uint8_t* data, size_t len, int32_t result_code);
typedef int32_t(RF_CALL* rf_env_get_fn)(void* user_data, const char* key, char* out_buf,
                                        size_t buf_cap, size_t* out_len);

typedef struct rf_seams_s {
  uint32_t struct_size;
  uint32_t abi_version;
  void* user_data;
  rf_clock_now_ns_fn clock_now_ns;
  rf_entropy_next_u64_fn entropy_next_u64;
  rf_schedule_yield_fn schedule_yield;
  rf_io_hook_fn io_hook;
  rf_env_get_fn env_get;
} rf_seams_t;

/* --- Option & Descriptor Structs --- */

typedef struct rf_context_options_s {
  uint32_t struct_size;
  uint32_t abi_version;
  uint32_t start_active; /* 0 = dormant (default), 1 = active */
  uint32_t reserved0;
  rf_allocator_t allocator; /* Optional; leave alloc_fn/free_fn NULL for default */
} rf_context_options_t;

typedef struct rf_recorder_config_s {
  uint32_t struct_size;
  uint32_t abi_version;
  uint32_t ring_capacity;          /* Power of 2 in [2, 1048576]; 0 = default (4096) */
  uint32_t high_watermark_percent; /* 0 = default (50) */
  uint32_t backpressure_policy;    /* RF_BACKPRESSURE_* */
  uint32_t oversize_policy;        /* RF_OVERSIZE_* */
  uint32_t flush_interval_ms;      /* 0 = default (10) */
  uint32_t write_index;            /* 0 or 1 */
  uint32_t force_overwrite;        /* 0 or 1 */
  uint32_t reserved0;
  uint64_t trace_id; /* 0 = default (1) */
  uint64_t seed;
  uint32_t feature_flags;
  uint32_t max_chunk_events; /* 0 = default (256) */
  uint64_t max_chunk_bytes;  /* 0 = default (262144) */
} rf_recorder_config_t;

typedef struct rf_recorder_stats_s {
  uint32_t struct_size;
  uint32_t abi_version;
  uint64_t produced;
  uint64_t delivered_events;
  uint64_t delivered_gap_events;
  uint64_t dropped_events;
  uint64_t dropped_ring_full;
  uint64_t dropped_oversize;
  uint64_t consumer_io_errors;
  uint64_t chunks_written;
  uint64_t registered_threads;
  uint64_t active_threads;
} rf_recorder_stats_t;

typedef struct rf_event_desc_s {
  uint32_t struct_size;
  uint32_t abi_version;
  uint32_t kind;               /* RF_EVENT_*; 0 defaults to RF_EVENT_OP */
  uint32_t has_state_snapshot; /* 0 or 1 */
  const char* op_descriptor;   /* Optional UTF-8 string */
  size_t op_descriptor_len;
  const uint64_t* causal_deps; /* Optional array of dependency event IDs */
  size_t causal_dep_count;
  const uint8_t* input_bytes;
  size_t input_len;
  const uint8_t* output_bytes;
  size_t output_len;
  const uint8_t* state_snapshot_bytes;
  size_t state_snapshot_len;
} rf_event_desc_t;

typedef struct rf_decoded_event_s {
  uint32_t struct_size;
  uint32_t abi_version;
  uint64_t event_id;
  uint64_t actor_id;
  uint64_t seq_in_actor;
  uint32_t kind;
  uint32_t event_flags;
  size_t op_len;
  size_t dep_count;
  size_t input_len;
  size_t output_len;
  size_t state_snapshot_len;
} rf_decoded_event_t;

typedef struct rf_monitor_options_s {
  uint32_t struct_size;
  uint32_t abi_version;
  uint32_t enforce_causal_order; /* 0 or 1 */
  uint32_t reserved0;
} rf_monitor_options_t;

typedef struct rf_monitor_report_s {
  uint32_t struct_size;
  uint32_t abi_version;
  uint32_t status; /* RF_MONITOR_* */
  uint32_t saw_gap;
  uint32_t saw_truncation;
  uint32_t causal_order_valid;
  uint64_t total_events;
  uint64_t gap_events;
  uint64_t dropped_events;
  uint64_t truncated_events;
  uint64_t first_violating_event_id;
  uint64_t first_violating_step;
  uint8_t spec_hash[32];
  char first_violating_rule_id[128];
} rf_monitor_report_t;

typedef struct rf_bundle_create_options_s {
  uint32_t struct_size;
  uint32_t abi_version;
  const char* trace_path;
  const char* spec_path;
  const char* out_bundle_path;
  uint32_t include_tla;          /* 0 or 1 */
  uint32_t include_smt;          /* 0 or 1 */
  uint32_t minimized;            /* 0 or 1 */
  uint32_t enforce_causal_order; /* 0 or 1 */
  uint32_t force_overwrite;      /* 0 or 1 */
  uint32_t has_original_root;    /* 0 or 1 */
  uint8_t original_merkle_root[32];
} rf_bundle_create_options_t;

typedef struct rf_bundle_verify_options_s {
  uint32_t struct_size;
  uint32_t abi_version;
  const char* bundle_path;
  uint32_t recheck_monitor;              /* 1 = re-run MonitorEngine, 0 = skip */
  uint32_t require_causal_order_checked; /* 0 or 1 */
  uint32_t has_expected_spec_hash;       /* 0 or 1 */
  uint32_t has_expected_trace_root;      /* 0 or 1 */
  uint8_t expected_spec_hash[32];
  uint8_t expected_trace_root[32];
} rf_bundle_verify_options_t;

typedef struct rf_bundle_summary_s {
  uint32_t struct_size;
  uint32_t abi_version;
  uint32_t trace_format; /* RF_TRACE_FORMAT_* */
  uint32_t verdict;      /* RF_MONITOR_* */
  uint32_t saw_gap;
  uint32_t saw_truncation;
  uint32_t causal_order_checked;
  uint32_t minimized;
  uint32_t has_tla;
  uint32_t has_smt;
  uint32_t monitor_rechecked;
  uint32_t reserved0;
  uint64_t trace_id;
  uint64_t trace_event_count;
  uint64_t first_violating_event_id;
  uint8_t trace_merkle_root[32];
  uint8_t spec_hash[32];
  uint8_t binding_hash[32];
  char first_violating_rule_id[128];
} rf_bundle_summary_t;

/* --- Distributed Context & SHM Ring Descriptors (v1.1) --- */

/**
 * @brief Distributed causal propagation context (v1.1).
 *
 * `encode_wire32` requires `trace_id_hi == 0` and `origin_node_id <= UINT32_MAX`
 * so the 32-byte header carries magic, version, flags, CRC16, trace ID, node ID,
 * event ID, and 64-bit packed HLC (52-bit us | 12-bit logical) with zero silent
 * truncation. Use `rf_trace_ctx_format_w3c` / `parse_w3c` for full 128-bit IDs.
 */
typedef struct rf_trace_ctx_s {
  uint32_t struct_size;
  uint32_t abi_version;
  uint64_t trace_id_hi;
  uint64_t trace_id_lo;
  uint64_t origin_node_id;
  uint64_t origin_event_id;
  uint64_t hlc_ns;
  uint16_t hlc_logical;
  uint16_t reserved0;
  uint32_t flags;
} rf_trace_ctx_t;

typedef struct rf_shm_config_s {
  uint32_t struct_size;
  uint32_t abi_version;
  uint32_t slot_count;         /* Power of 2 in [16, 65536]; 0 = default (4096) */
  uint32_t slot_payload_bytes; /* In [64, 4096]; 0 = default (512) */
  uint64_t node_id;            /* 0 = default (1) */
  uint32_t flags;              /* 0 = SPSC, RF_SHM_FLAG_MPSC = MPSC */
  uint32_t reserved0;
  char service_name[64];
} rf_shm_config_t;

typedef struct rf_shm_stats_s {
  uint32_t struct_size;
  uint32_t abi_version;
  uint64_t published;
  uint64_t consumed;
  uint64_t dropped_full;
  uint64_t dropped_oversize;
  uint64_t torn_skipped;
  uint32_t producer_alive;
  uint32_t producer_state;
} rf_shm_stats_t;

/* --- Version & Error Introspection --- */

/** @brief Returns the packed ABI version `(major << 16) | minor`. Signal-safe. */
RF_API uint32_t RF_CALL rf_abi_version(void);
/** @brief Returns a static NUL-terminated library version string (caller must not free).
 * Signal-safe. */
RF_API const char* RF_CALL rf_version_string(void);
/** @brief Returns a static NUL-terminated name for `status` (caller must not free). */
RF_API const char* RF_CALL rf_status_string(rf_status_t status);
/** @brief Copies the last diagnostic message for `ctx` into `out_buf`; returns
 * `RF_ERR_BUFFER_TOO_SMALL` if truncated. */
RF_API rf_status_t RF_CALL rf_last_error_message(const rf_context_t* ctx, char* out_buf,
                                                 size_t buf_cap, size_t* out_len);

/* --- Context, Hot-Toggle & Seam Management --- */

/** @brief Allocates a new context handle (using `opts->allocator` when provided). Returns `RF_OK`
 * or error status. */
RF_API rf_status_t RF_CALL rf_context_create(const rf_context_options_t* opts,
                                             rf_context_t** out_ctx);
/**
 * @brief Destroys `ctx` (no-op if NULL).
 *
 * Must be called only after closing/destroying all child handles (recorder,
 * monitor, replay) created from `ctx`.
 */
RF_API void RF_CALL rf_context_destroy(rf_context_t* ctx);
/** @brief Thread-safely updates the per-context hot-toggle (`0` dormant, nonzero active). */
RF_API rf_status_t RF_CALL rf_context_set_active(rf_context_t* ctx, int32_t active);
/** @brief Relaxed atomic check of the per-context hot-toggle. Signal-safe for a live `ctx`. */
RF_API int32_t RF_CALL rf_context_is_active(const rf_context_t* ctx);

/** @brief Sets the process-wide relaxed atomic hot-toggle (immortal static; SIOF/SDOF safe). */
RF_API void RF_CALL rf_global_set_active(int32_t active);
/** @brief Reads the process-wide relaxed atomic hot-toggle (immortal static; SIOF/SDOF & signal
 * safe). */
RF_API int32_t RF_CALL rf_global_is_active(void);

RF_API rf_status_t RF_CALL rf_context_set_seams(rf_context_t* ctx, const rf_seams_t* seams);
RF_API rf_status_t RF_CALL rf_context_get_seams(const rf_context_t* ctx, rf_seams_t* out_seams);
RF_API uint64_t RF_CALL rf_seam_now_ns(const rf_context_t* ctx);
RF_API uint64_t RF_CALL rf_seam_next_u64(const rf_context_t* ctx);
RF_API void RF_CALL rf_seam_yield(const rf_context_t* ctx, uint32_t site_id);
RF_API void RF_CALL rf_seam_io(const rf_context_t* ctx, const char* op_name, uint64_t handle_id,
                               const uint8_t* data, size_t len, int32_t result_code);
RF_API rf_status_t RF_CALL rf_seam_get_env(const rf_context_t* ctx, const char* key, char* out_buf,
                                           size_t buf_cap, size_t* out_len);

/* --- Multi-Threaded Lock-Free Recording & Checkpoints --- */

/** @brief Opens an RFTB v1 recorder writing to `path_utf8`; `ctx` must outlive `out_rec`. */
RF_API rf_status_t RF_CALL rf_recorder_open_file(rf_context_t* ctx, const char* path_utf8,
                                                 const rf_recorder_config_t* config,
                                                 rf_recorder_t** out_rec);
/** @brief Drains pending records, writes EOF trailer, closes the file, and frees `rec`
 * (returns `RF_ERR_INVALID_ARG` if NULL). */
RF_API rf_status_t RF_CALL rf_recorder_close(rf_recorder_t* rec);
/** @brief Returns the calling thread's monotonic actor ID (`0` if stopped or invalid). */
RF_API uint64_t RF_CALL rf_recorder_actor_id(rf_recorder_t* rec);
/** @brief Lock-free hot-path record (thread-safe; returns `RF_ERR_DROPPED_*` on
 * backpressure/oversize). */
RF_API rf_status_t RF_CALL rf_recorder_record_event(rf_recorder_t* rec, const rf_event_desc_t* desc,
                                                    uint64_t* out_event_id);
RF_API rf_status_t RF_CALL rf_recorder_record_op(rf_recorder_t* rec, const char* op_utf8,
                                                 const uint8_t* input_bytes, size_t input_len,
                                                 const uint8_t* output_bytes, size_t output_len,
                                                 uint64_t* out_event_id);
RF_API rf_status_t RF_CALL rf_recorder_record_checkpoint(rf_recorder_t* rec, const char* op_utf8,
                                                         const uint8_t* state_json,
                                                         size_t state_json_len,
                                                         const uint64_t* causal_deps,
                                                         size_t dep_count, uint64_t* out_event_id);
RF_API rf_status_t RF_CALL rf_recorder_flush(rf_recorder_t* rec, int32_t sync_storage);
RF_API rf_status_t RF_CALL rf_recorder_get_stats(const rf_recorder_t* rec,
                                                 rf_recorder_stats_t* out_stats);

/* --- Online & Offline Invariant Monitor --- */

/** @brief Creates a streaming monitor from `MonitorSpec` v1 JSON; single-threaded handle, `ctx`
 * must outlive it. */
RF_API rf_status_t RF_CALL rf_monitor_create_from_json(rf_context_t* ctx, const char* spec_json,
                                                       size_t spec_json_len,
                                                       const rf_monitor_options_t* opts,
                                                       rf_monitor_t** out_mon);
/** @brief Frees `mon` (no-op if NULL). */
RF_API void RF_CALL rf_monitor_destroy(rf_monitor_t* mon);
/** @brief Feeds one event to `mon` (not thread-safe across concurrent callers on the same handle).
 */
RF_API rf_status_t RF_CALL rf_monitor_feed_event(rf_monitor_t* mon, uint64_t event_id,
                                                 uint64_t actor_id, uint64_t seq_in_actor,
                                                 const rf_event_desc_t* desc);
/** @brief Finalizes `mon` into `out_report`; returns `RF_ERR_VIOLATION` or
 * `RF_ERR_INCONCLUSIVE_GAP` when applicable. */
RF_API rf_status_t RF_CALL rf_monitor_finalize(rf_monitor_t* mon, rf_monitor_report_t* out_report);
RF_API rf_status_t RF_CALL rf_monitor_check_trace_file(rf_context_t* ctx, const char* trace_path,
                                                       const char* spec_path,
                                                       const rf_monitor_options_t* opts,
                                                       rf_monitor_report_t* out_report);

/* --- Deterministic Replay Control --- */

/** @brief Opens an RFTB/RFTF trace for deterministic single-threaded replay (`ctx` must outlive
 * handle). */
RF_API rf_status_t RF_CALL rf_replay_open_file(rf_context_t* ctx, const char* trace_path,
                                               rf_replay_t** out_replay);
/** @brief Frees `replay` (no-op if NULL). */
RF_API void RF_CALL rf_replay_close(rf_replay_t* replay);
RF_API rf_status_t RF_CALL rf_replay_event_count(const rf_replay_t* replay, uint64_t* out_count);
RF_API rf_status_t RF_CALL rf_replay_reset(rf_replay_t* replay);
RF_API rf_status_t RF_CALL rf_replay_seek(rf_replay_t* replay, uint64_t index);
RF_API rf_status_t RF_CALL rf_replay_next_event(rf_replay_t* replay, rf_decoded_event_t* out_event,
                                                char* op_buf, size_t op_cap, uint8_t* state_buf,
                                                size_t state_cap);

/* --- Tamper-Evident Proof Bundles (.rfbundle v1) --- */

/** @brief Packages a trace file and monitor spec into a tamper-evident `.rfbundle` v1 file. */
RF_API rf_status_t RF_CALL rf_bundle_create_file(rf_context_t* ctx,
                                                 const rf_bundle_create_options_t* opts,
                                                 rf_bundle_summary_t* out_summary);
/** @brief Verifies `.rfbundle` v1 integrity, optional monitor recheck, and optional expected
 * hashes. */
RF_API rf_status_t RF_CALL rf_bundle_verify_file(rf_context_t* ctx,
                                                 const rf_bundle_verify_options_t* opts,
                                                 rf_bundle_summary_t* out_summary);

/* --- Distributed Causal Context & Wire Codecs (v1.1) --- */

/** @brief Initializes `out_ctx` with `struct_size`, `abi_version`, and caller fields. */
RF_API rf_status_t RF_CALL rf_trace_ctx_init(rf_trace_ctx_t* out_ctx, uint64_t trace_id_hi,
                                             uint64_t trace_id_lo, uint64_t origin_node_id,
                                             uint64_t origin_event_id, uint64_t hlc_ns,
                                             uint16_t hlc_logical, uint32_t flags);
/** @brief Encodes `ctx` into a 32-byte checksummed little-endian header (zero alloc). */
RF_API rf_status_t RF_CALL rf_trace_ctx_encode_wire32(const rf_trace_ctx_t* ctx,
                                                      uint8_t out_buf[RF_WIRE_HEADER_BYTES]);
/** @brief Decodes and verifies a 32-byte wire header into `out_ctx` (zero alloc, zero UB). */
RF_API rf_status_t RF_CALL rf_trace_ctx_decode_wire32(const uint8_t in_buf[RF_WIRE_HEADER_BYTES],
                                                      rf_trace_ctx_t* out_ctx);
/** @brief Formats W3C `traceparent` (56B min) and optional `tracestate` (57B min). */
RF_API rf_status_t RF_CALL rf_trace_ctx_format_w3c(const rf_trace_ctx_t* ctx, char* tp_buf,
                                                   size_t tp_cap, size_t* tp_len, char* ts_buf,
                                                   size_t ts_cap, size_t* ts_len);
/** @brief Strictly parses W3C `traceparent` and optional `tracestate` (`rf=v1.*`). */
RF_API rf_status_t RF_CALL rf_trace_ctx_parse_w3c(const char* traceparent, size_t tp_len,
                                                  const char* tracestate, size_t ts_len,
                                                  rf_trace_ctx_t* out_ctx);

/** @brief Records an async `RF_EVENT_SEND` and populates `out_msg_ctx` for wire propagation. */
RF_API rf_status_t RF_CALL rf_recorder_record_send(rf_recorder_t* rec, const char* op_utf8,
                                                   uint64_t node_id,
                                                   const rf_trace_ctx_t* parent_ctx,
                                                   const uint8_t* payload, size_t payload_len,
                                                   rf_trace_ctx_t* out_msg_ctx,
                                                   uint64_t* out_event_id);
/** @brief Records an async `RF_EVENT_RECV` linked to the sender's `rx_ctx`. */
RF_API rf_status_t RF_CALL rf_recorder_record_recv(rf_recorder_t* rec, const char* op_utf8,
                                                   const rf_trace_ctx_t* rx_ctx,
                                                   const uint8_t* payload, size_t payload_len,
                                                   uint64_t* out_event_id);

/* --- Zero-Stall Local Shared-Memory Ring (v1.1) --- */

/** @brief Creates a named local SHM ring (`[A-Za-z0-9._-]{1,64}`); `ctx` must outlive handle. */
RF_API rf_status_t RF_CALL rf_shm_create(rf_context_t* ctx, const char* name_utf8,
                                         const rf_shm_config_t* cfg, rf_shm_ring_t** out_ring);
/** @brief Opens an existing named local SHM ring and validates header CRC32C. */
RF_API rf_status_t RF_CALL rf_shm_open(rf_context_t* ctx, const char* name_utf8,
                                       rf_shm_ring_t** out_ring);
/** @brief Unmaps and frees `ring` (no-op if NULL). */
RF_API void RF_CALL rf_shm_close(rf_shm_ring_t* ring);
/** @brief Zero-disk, zero-mutex, zero-alloc hot-path publish to shared RAM. */
RF_API rf_status_t RF_CALL rf_shm_publish(rf_shm_ring_t* ring, const rf_event_desc_t* desc,
                                          const rf_trace_ctx_t* trace_ctx, uint64_t* out_event_id);
/** @brief Marks graceful producer exit so `replayfold-agent` emits clean EOF instead of crash gap.
 */
RF_API rf_status_t RF_CALL rf_shm_mark_producer_exit(rf_shm_ring_t* ring);
/** @brief Reads wait-free SHM ring counters and producer liveness into `out_stats`. */
RF_API rf_status_t RF_CALL rf_shm_get_stats(const rf_shm_ring_t* ring, rf_shm_stats_t* out_stats);

/* --- Flight-Recorder Dump Triggers (v1.2) --- */

/**
 * @brief Records an explicit `RF_EVENT_TRIGGER` event instructing downstream collectors to freeze
 *        and dump the current rolling window. Preserves `errno` / `GetLastError()`.
 */
RF_API rf_status_t RF_CALL rf_recorder_trigger_dump(rf_recorder_t* rec, uint32_t reason_code,
                                                    uint64_t* out_event_id);

/**
 * @brief Wait-free out-of-band dump trigger signal on a local SHM ring (`replayfold-agent`).
 *        Zero locks, zero heap allocations, zero stall on host producer threads.
 */
RF_API rf_status_t RF_CALL rf_shm_trigger_dump(rf_shm_ring_t* ring, uint32_t reason_code);

/* --- 1-Line Legacy C99 Probes & Compile-Out Mode --- */

#if defined(REPLAYFOLD_DISABLE)

#define RF_PROBE_ENTER(ctx, rec, op_lit) ((void)0)
#define RF_PROBE_EXIT(ctx, rec, op_lit, dep_id) ((void)0)
#define RF_PROBE_EDGE(ctx, rec, op_lit, dep_id, out_id_ptr) ((void)0)
#define RF_PROBE_CHECKPOINT(ctx, rec, op_lit, json_ptr, json_len, out_id_ptr) ((void)0)
/*
 * Always evaluates host expr even when instrumentation is compiled out.
 * probe_expr must be an expression (e.g., rf_recorder_record_op(...)).
 */
#define RF_EVAL_WITH_PROBE(expr, probe_expr) (expr)

#else

#define RF_PROBE_ENTER(ctx, rec, op_lit)                                                   \
  do {                                                                                     \
    rf_recorder_t* rf_macro_rec_9c3a_ = (rec);                                             \
    if (rf_macro_rec_9c3a_ != NULL && rf_context_is_active((ctx))) {                       \
      (void)rf_recorder_record_op(rf_macro_rec_9c3a_, (op_lit), NULL, 0u, NULL, 0u, NULL); \
    }                                                                                      \
  } while (0)

#define RF_PROBE_EXIT(ctx, rec, op_lit, dep_id)                                                \
  do {                                                                                         \
    rf_recorder_t* rf_macro_rec_9c3a_ = (rec);                                                 \
    if (rf_macro_rec_9c3a_ != NULL && rf_context_is_active((ctx))) {                           \
      uint64_t rf_macro_dep_9c3a_ = (uint64_t)(dep_id);                                        \
      const char* rf_macro_op_9c3a_ = (op_lit);                                                \
      rf_event_desc_t rf_macro_ev_9c3a_;                                                       \
      RF_INIT_STRUCT(&rf_macro_ev_9c3a_, rf_event_desc_t);                                     \
      rf_macro_ev_9c3a_.kind = RF_EVENT_OP;                                                    \
      rf_macro_ev_9c3a_.op_descriptor = rf_macro_op_9c3a_;                                     \
      rf_macro_ev_9c3a_.op_descriptor_len =                                                    \
          (rf_macro_op_9c3a_ != NULL) ? strlen(rf_macro_op_9c3a_) : 0u;                        \
      rf_macro_ev_9c3a_.causal_deps = (rf_macro_dep_9c3a_ != 0u) ? &rf_macro_dep_9c3a_ : NULL; \
      rf_macro_ev_9c3a_.causal_dep_count = (rf_macro_dep_9c3a_ != 0u) ? 1u : 0u;               \
      (void)rf_recorder_record_event(rf_macro_rec_9c3a_, &rf_macro_ev_9c3a_, NULL);            \
    }                                                                                          \
  } while (0)

#define RF_PROBE_EDGE(ctx, rec, op_lit, dep_id, out_id_ptr)                                    \
  do {                                                                                         \
    rf_recorder_t* rf_macro_rec_9c3a_ = (rec);                                                 \
    if (rf_macro_rec_9c3a_ != NULL && rf_context_is_active((ctx))) {                           \
      uint64_t rf_macro_dep_9c3a_ = (uint64_t)(dep_id);                                        \
      const char* rf_macro_op_9c3a_ = (op_lit);                                                \
      rf_event_desc_t rf_macro_ev_9c3a_;                                                       \
      RF_INIT_STRUCT(&rf_macro_ev_9c3a_, rf_event_desc_t);                                     \
      rf_macro_ev_9c3a_.kind = RF_EVENT_SYNC_SEND;                                             \
      rf_macro_ev_9c3a_.op_descriptor = rf_macro_op_9c3a_;                                     \
      rf_macro_ev_9c3a_.op_descriptor_len =                                                    \
          (rf_macro_op_9c3a_ != NULL) ? strlen(rf_macro_op_9c3a_) : 0u;                        \
      rf_macro_ev_9c3a_.causal_deps = (rf_macro_dep_9c3a_ != 0u) ? &rf_macro_dep_9c3a_ : NULL; \
      rf_macro_ev_9c3a_.causal_dep_count = (rf_macro_dep_9c3a_ != 0u) ? 1u : 0u;               \
      (void)rf_recorder_record_event(rf_macro_rec_9c3a_, &rf_macro_ev_9c3a_, (out_id_ptr));    \
    }                                                                                          \
  } while (0)

#define RF_PROBE_CHECKPOINT(ctx, rec, op_lit, json_ptr, json_len, out_id_ptr)                   \
  do {                                                                                          \
    rf_recorder_t* rf_macro_rec_9c3a_ = (rec);                                                  \
    if (rf_macro_rec_9c3a_ != NULL && rf_context_is_active((ctx))) {                            \
      (void)rf_recorder_record_checkpoint(rf_macro_rec_9c3a_, (op_lit),                         \
                                          (const uint8_t*)(json_ptr), (size_t)(json_len), NULL, \
                                          0u, (out_id_ptr));                                    \
    }                                                                                           \
  } while (0)

#define RF_EVAL_WITH_PROBE(expr, probe_expr) ((void)(probe_expr), (expr))

#endif /* REPLAYFOLD_DISABLE */

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* REPLAYFOLD_C_H */
