#ifndef REPLAYFOLD_PLUGIN_V1_H
#define REPLAYFOLD_PLUGIN_V1_H

/**
 * @file rf_plugin_v1.h
 * @brief ReplayFold Native C99 Plugin ABI (v1.0).
 *
 * Strict ISO C99 plugin interface with zero C++ types, zero STL exposure, and
 * zero exceptions crossing the shared-library boundary. A native plugin DLL/SO/
 * DYLIB MUST export ONLY `rf_plugin_init_v1`.
 *
 * Thread safety: v1.0 descriptors carry no per-instance context pointer; the
 * ReplayFold host serializes calls to native v1.0 plugin modules.
 *
 * Memory ownership: callers own all input and output buffers. Plugins write
 * UTF-8 JSON into caller-provided `out_json` up to `out_cap` bytes (NUL-
 * terminated when `out_cap > 0`). If the output does not fit, plugins write the
 * required byte count (including trailing NUL) to `*out_len` and return
 * `RF_PLUGIN_ERR_BUFFER_TOO_SMALL` without writing past `out_cap`.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RF_PLUGIN_API_VERSION_MAJOR 1u
#define RF_PLUGIN_API_VERSION_MINOR 0u
#define RF_PLUGIN_API_VERSION \
  (((uint32_t)RF_PLUGIN_API_VERSION_MAJOR << 16u) | (uint32_t)RF_PLUGIN_API_VERSION_MINOR)

#if defined(_WIN32) || defined(__CYGWIN__)
#if defined(RF_PLUGIN_EXPORTS)
#define RF_PLUGIN_EXPORT __declspec(dllexport)
#else
#define RF_PLUGIN_EXPORT __declspec(dllimport)
#endif
#if defined(_MSC_VER)
#define RF_PLUGIN_CALL __cdecl
#elif (defined(__GNUC__) || defined(__clang__)) && \
    (defined(__i386__) || defined(_M_IX86) || defined(__x86_64__) || defined(_M_X64))
#define RF_PLUGIN_CALL __attribute__((cdecl))
#else
#define RF_PLUGIN_CALL
#endif
#else
#if defined(__GNUC__) || defined(__clang__)
#define RF_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define RF_PLUGIN_EXPORT
#endif
#define RF_PLUGIN_CALL
#endif

#define RF_PLUGIN_INIT_STRUCT(ptr, Type)         \
  do {                                           \
    memset((ptr), 0, sizeof(Type));              \
    (ptr)->struct_size = (uint32_t)sizeof(Type); \
    (ptr)->abi_version = RF_PLUGIN_API_VERSION;  \
  } while (0)

/* --- Status codes (fixed int32_t ABI) --- */
enum {
  RF_PLUGIN_OK = 0,
  RF_PLUGIN_ERR_INVALID_ARG = 1,
  RF_PLUGIN_ERR_ABI_MISMATCH = 2,
  RF_PLUGIN_ERR_BUFFER_TOO_SMALL = 3,
  RF_PLUGIN_ERR_MALFORMED = 4,
  RF_PLUGIN_ERR_PERMISSION_DENIED = 5,
  RF_PLUGIN_ERR_NOT_FOUND = 6,
  RF_PLUGIN_ERR_INTERNAL = 7
};

/* --- Capability permission bits (deny-by-default) --- */
enum {
  RF_PLUGIN_CAP_READ_TRACE = (1u << 0),
  RF_PLUGIN_CAP_WRITE_ANNOTATIONS = (1u << 1),
  RF_PLUGIN_CAP_INGEST_EVENTS = (1u << 2),
  RF_PLUGIN_CAP_DECODE_PAYLOAD = (1u << 3),
  RF_PLUGIN_CAP_RUN_EXTERNAL_TOOL = (1u << 4),
  RF_PLUGIN_CAP_UI_CONTRIBUTE = (1u << 5),
  RF_PLUGIN_CAP_KNOWN_MASK = 0x3Fu
};

/** @brief Host-provided context passed into `rf_plugin_init_v1`. */
typedef struct rf_plugin_host_v1 {
  uint32_t struct_size;
  uint32_t abi_version;
  uint32_t granted_capabilities;
  uint32_t reserved0;
  void* user_data;
  int32_t(RF_PLUGIN_CALL* log_fn)(void* user_data, uint32_t level, const char* msg);
} rf_plugin_host_v1_t;

/** @brief Plugin-populated descriptor returned from `rf_plugin_init_v1`. */
typedef struct rf_plugin_descriptor_v1 {
  uint32_t struct_size;
  uint32_t abi_version;
  uint32_t capabilities;
  uint32_t reserved0;
  const char* id;
  const char* name;
  const char* version;
  int32_t(RF_PLUGIN_CALL* decode_payload)(const uint8_t* input, size_t input_len,
                                          const char* content_type, char* out_json, size_t out_cap,
                                          size_t* out_len);
  int32_t(RF_PLUGIN_CALL* run_command)(const char* command_id, const char* args_json,
                                       size_t args_len, char* out_json, size_t out_cap,
                                       size_t* out_len);
  void(RF_PLUGIN_CALL* shutdown)(void);
} rf_plugin_descriptor_v1_t;

typedef int32_t(RF_PLUGIN_CALL* rf_plugin_init_v1_fn)(const rf_plugin_host_v1_t* host,
                                                      rf_plugin_descriptor_v1_t* out_desc);

/** @brief Single required entry point exported by native C99 ReplayFold plugins. */
RF_PLUGIN_EXPORT int32_t RF_PLUGIN_CALL rf_plugin_init_v1(const rf_plugin_host_v1_t* host,
                                                          rf_plugin_descriptor_v1_t* out_desc);

#ifdef __cplusplus
}
#endif

#endif /* REPLAYFOLD_PLUGIN_V1_H */
