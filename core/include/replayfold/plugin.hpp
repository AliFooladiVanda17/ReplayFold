/**
 * @file plugin.hpp
 * @brief Plugin manifest validation, discovery, capability enforcement, and execution manager.
 *
 * Supports both native C99 ABI plugins (`plugins/sdk/rf_plugin_v1.h`) and crash-isolated
 * out-of-process JSON-RPC 2.0 plugins (`argv`-only execution with bounded stdout/stderr drains
 * and hard deadlines). All capabilities are deny-by-default.
 */
#pragma once

#include "replayfold/types.hpp"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace replayfold {

inline constexpr std::uint32_t kPluginApiVersion = 1U;
inline constexpr std::size_t kMaxPluginManifestBytes = 256U * 1024U;
inline constexpr std::size_t kMaxPluginOutputBytes = 2U * 1024U * 1024U;
inline constexpr std::size_t kMaxPluginStderrBytes = 64U * 1024U;
inline constexpr std::uint64_t kDefaultPluginTimeoutMs = 10000ULL;
inline constexpr std::uint64_t kMaxPluginTimeoutMs = 60000ULL;

enum class PluginRuntime : std::uint8_t {
  kNativeCAbi = 0U,
  kJsonRpcProcess = 1U,
};

enum class PluginCapability : std::uint32_t {
  kNone = 0U,
  kReadTrace = (1U << 0),
  kWriteAnnotations = (1U << 1),
  kIngestEvents = (1U << 2),
  kDecodePayload = (1U << 3),
  kRunExternalTool = (1U << 4),
  kUiContribute = (1U << 5),
};

std::string_view ToString(PluginRuntime runtime) noexcept;
std::string_view ToString(PluginCapability cap) noexcept;
bool ParsePluginCapability(std::string_view name, PluginCapability& out) noexcept;

struct PluginMenuContribution {
  std::string path;
  std::string command;
  std::string shortcut;
  std::string context;  // "global" | "trace" | "event" | "bundle"
};

struct PluginCommandContribution {
  std::string id;
  std::string title;
  std::string capability;
  std::string params_schema_json;  // canonical compact JSON object (default "{}")
};

struct PluginPanelContribution {
  std::string id;
  std::string title;
  std::string default_region;  // "bottom" | "left" | "right" | "center"
  std::string view_type;       // "table" | "timeseries" | "diagnostics" | "kv_inspector"
};

struct PluginDecoderContribution {
  std::string id;
  std::vector<std::string> content_types;
  std::vector<std::string> magic_prefixes_hex;
};

struct PluginManifest {
  std::string id;
  std::string name;
  std::string version;
  std::uint32_t api_version = kPluginApiVersion;
  PluginRuntime runtime = PluginRuntime::kJsonRpcProcess;
  std::string entrypoint;  // resolved relative entrypoint for the current OS
  std::string description;
  std::string checksum_sha256;  // optional 64-hex SHA-256 verified before load/exec
  std::uint32_t capability_mask = 0U;
  std::vector<std::string> capabilities;
  std::vector<PluginMenuContribution> menus;
  std::vector<PluginCommandContribution> commands;
  std::vector<PluginPanelContribution> panels;
  std::vector<PluginDecoderContribution> decoders;
  std::filesystem::path plugin_dir;
  std::filesystem::path entrypoint_path;
};

struct PluginConfig {
  std::vector<std::string> disabled_plugins;
  // Entries of (plugin_id, capability_name) disabled explicitly by operator policy.
  std::vector<std::pair<std::string, std::string>> disabled_capabilities;
};

struct LoadedPluginRecord {
  PluginManifest manifest;
  bool enabled = true;
  std::uint32_t effective_capability_mask = 0U;
  std::string disabled_reason;
};

struct PluginDiscoveryResult {
  std::vector<LoadedPluginRecord> plugins;
  std::vector<Diagnostic> errors;
};

struct PluginRunOptions {
  bool allow_exec = false;
  std::uint64_t timeout_ms = kDefaultPluginTimeoutMs;
  std::size_t max_output_bytes = kMaxPluginOutputBytes;
};

struct PluginRunResult {
  Verdict verdict = Verdict::kClean;
  std::string output_json;
  std::string stderr_text;
  int exit_code = 0;
  Diagnostic error;
};

/** @brief Strictly validates a plugin directory (`plugin.json`, entrypoint confinement, checksum).
 */
Verdict ValidatePluginDirectory(const std::filesystem::path& plugin_dir, PluginManifest& out,
                                Diagnostic& error);

/** @brief Parses an optional plugin enable/disable config JSON file. */
Verdict LoadPluginConfigFile(const std::filesystem::path& config_path, PluginConfig& out,
                             Diagnostic& error);

/** @brief Discovers, validates, and conflict-checks plugins across ordered roots. */
PluginDiscoveryResult DiscoverPlugins(std::span<const std::filesystem::path> search_dirs,
                                      const PluginConfig& config = {});

/** @brief Default ordered plugin search paths (exe-relative official, user dir, env). */
std::vector<std::filesystem::path> DefaultPluginSearchDirs(
    const std::filesystem::path& exe_path = {});

/** @brief Executes a single declared plugin command with capability and isolation enforcement. */
PluginRunResult RunPluginCommand(const LoadedPluginRecord& plugin, std::string_view command_id,
                                 std::string_view args_json, const PluginRunOptions& options = {});

/** @brief Serializes a plugin list or single manifest into deterministic canonical JSON. */
std::string SerializePluginListJson(const PluginDiscoveryResult& discovery);
std::string SerializePluginRecordJson(const LoadedPluginRecord& record);

}  // namespace replayfold
