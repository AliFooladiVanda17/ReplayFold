#include "replayfold/plugin.hpp"

#include "compare.hpp"
#include "json_strict.hpp"
#include "pal.hpp"
#include "replayfold/merkle.hpp"
#include "safe_io.hpp"

#include "../../plugins/sdk/rf_plugin_v1.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#include <csignal>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
extern char** environ;
#endif

namespace replayfold {
namespace {

constexpr std::array<std::string_view, 6> kAllCapabilities = {
    "read_trace",     "write_annotations", "ingest_events",
    "decode_payload", "run_external_tool", "ui_contribute",
};

constexpr std::array<std::string_view, 4> kAllowedMenuContexts = {
    "global",
    "trace",
    "event",
    "bundle",
};

constexpr std::array<std::string_view, 4> kAllowedPanelRegions = {
    "bottom",
    "left",
    "right",
    "center",
};

constexpr std::array<std::string_view, 4> kAllowedViewTypes = {
    "table",
    "timeseries",
    "diagnostics",
    "kv_inspector",
};

constexpr std::array<std::string_view, 27> kWinReservedNames = {
    "CON",  "PRN",  "AUX",  "NUL",  "CONIN$", "CONOUT$", "CLOCK$", "COM0", "COM1",
    "COM2", "COM3", "COM4", "COM5", "COM6",   "COM7",    "COM8",   "COM9", "LPT0",
    "LPT1", "LPT2", "LPT3", "LPT4", "LPT5",   "LPT6",    "LPT7",   "LPT8", "LPT9",
};

constexpr std::size_t kMaxPluginEntrypointBytes = 64ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxRelPathLen = 256U;
constexpr std::size_t kMaxJsonArgsBytes = 256U * 1024U;

Verdict SetErr(Verdict v, Diagnostic& out, std::string_view code, std::string_view msg) {
  out = Diagnostic{std::string(code), std::string(msg), 0U, 0U, 0U};
  return v;
}

template <std::size_t N>
bool ContainsStr(const std::array<std::string_view, N>& arr, std::string_view needle) noexcept {
  for (std::string_view s : arr) {
    if (s == needle) {
      return true;
    }
  }
  return false;
}

bool HasControlChars(std::string_view s) noexcept {
  for (char ch : s) {
    const unsigned char b = static_cast<unsigned char>(ch);
    if (b < 0x20U || b == 0x7FU) {
      return true;
    }
  }
  return false;
}

bool IsValidPrintableString(std::string_view s, std::size_t max_len) noexcept {
  if (s.empty() || s.size() > max_len || HasControlChars(s)) {
    return false;
  }
  std::size_t line = 0U;
  std::size_t col = 0U;
  std::string err;
  return ValidateUtf8(s, 1U, line, col, err);
}

bool IsValidPluginId(std::string_view id) noexcept {
  if (id.empty() || id.size() > 128U) {
    return false;
  }
  std::size_t segments = 0U;
  std::size_t seg_len = 0U;
  for (std::size_t i = 0U; i < id.size(); ++i) {
    const char ch = id[i];
    if (ch == '.') {
      if (seg_len == 0U) {
        return false;
      }
      ++segments;
      seg_len = 0U;
      continue;
    }
    const bool is_lower = (ch >= 'a' && ch <= 'z');
    const bool is_digit = (ch >= '0' && ch <= '9');
    if (seg_len == 0U) {
      if (!is_lower && !is_digit) {
        return false;
      }
    } else if (!is_lower && !is_digit && ch != '-' && ch != '_') {
      return false;
    }
    ++seg_len;
  }
  if (seg_len == 0U) {
    return false;
  }
  ++segments;
  return segments >= 2U;
}

bool IsValidCommandId(std::string_view id) noexcept {
  if (id.empty() || id.size() > 128U) {
    return false;
  }
  for (char ch : id) {
    const bool ok =
        (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.';
    if (!ok) {
      return false;
    }
  }
  return id.front() != '-' && id.front() != '.' && id.back() != '.' &&
         id.find("..") == std::string_view::npos;
}

bool IsValidSemVer(std::string_view ver) noexcept {
  if (ver.empty() || ver.size() > 64U) {
    return false;
  }
  std::size_t pos = 0U;
  auto parse_num = [&]() -> bool {
    if (pos >= ver.size() || !std::isdigit(static_cast<unsigned char>(ver[pos]))) {
      return false;
    }
    const char first = ver[pos++];
    if (first == '0') {
      if (pos < ver.size() && std::isdigit(static_cast<unsigned char>(ver[pos]))) {
        return false;
      }
      return true;
    }
    while (pos < ver.size() && std::isdigit(static_cast<unsigned char>(ver[pos]))) {
      ++pos;
    }
    return true;
  };
  auto is_ident_char = [](char ch) noexcept -> bool {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           ch == '-';
  };
  auto parse_dot_idents = [&](bool is_prerelease) -> bool {
    if (pos >= ver.size()) {
      return false;
    }
    for (;;) {
      const std::size_t start = pos;
      bool all_digits = true;
      while (pos < ver.size() && is_ident_char(ver[pos])) {
        if (ver[pos] < '0' || ver[pos] > '9') {
          all_digits = false;
        }
        ++pos;
      }
      const std::size_t len = pos - start;
      if (len == 0U) {
        return false;
      }
      if (is_prerelease && all_digits && len > 1U && ver[start] == '0') {
        return false;
      }
      if (pos < ver.size() && ver[pos] == '.') {
        ++pos;
        continue;
      }
      return true;
    }
  };
  if (!parse_num() || pos >= ver.size() || ver[pos++] != '.') {
    return false;
  }
  if (!parse_num() || pos >= ver.size() || ver[pos++] != '.') {
    return false;
  }
  if (!parse_num()) {
    return false;
  }
  if (pos == ver.size()) {
    return true;
  }
  if (ver[pos] == '-') {
    ++pos;
    if (!parse_dot_idents(true)) {
      return false;
    }
  }
  if (pos < ver.size() && ver[pos] == '+') {
    ++pos;
    if (!parse_dot_idents(false)) {
      return false;
    }
  }
  return pos == ver.size();
}

bool IsSafeMenuPath(std::string_view mp) noexcept {
  if (!IsValidPrintableString(mp, 160U) || !mp.starts_with("Plugins/")) {
    return false;
  }
  if (mp.find('<') != std::string_view::npos || mp.find('>') != std::string_view::npos ||
      mp.find('\\') != std::string_view::npos) {
    return false;
  }
  std::size_t start = 0U;
  while (start <= mp.size()) {
    const std::size_t slash = mp.find('/', start);
    const std::string_view seg =
        (slash == std::string_view::npos) ? mp.substr(start) : mp.substr(start, slash - start);
    if (seg.empty() || seg == "." || seg == "..") {
      return false;
    }
    if (slash == std::string_view::npos) {
      break;
    }
    start = slash + 1U;
  }
  return true;
}

bool IsWinReservedSegment(std::string_view part) noexcept {
  std::string upper;
  const std::size_t dot = part.find('.');
  const std::string_view stem = (dot == std::string_view::npos) ? part : part.substr(0U, dot);
  std::size_t end = stem.size();
  while (end > 0U && stem[end - 1U] == ' ') {
    --end;
  }
  upper.reserve(end);
  for (std::size_t i = 0U; i < end; ++i) {
    upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(stem[i]))));
  }
  return ContainsStr(kWinReservedNames, upper);
}

bool IsSafeRelativeEntrypoint(std::string_view rel) noexcept {
  if (rel.empty() || rel.size() > kMaxRelPathLen || HasControlChars(rel)) {
    return false;
  }
  if (rel.find('%') != std::string_view::npos || rel.find('\\') != std::string_view::npos ||
      rel.find(':') != std::string_view::npos || rel.front() == '/' || rel.front() == '~') {
    return false;
  }
  std::size_t start = 0U;
  while (start <= rel.size()) {
    const std::size_t slash = rel.find('/', start);
    const std::string_view seg =
        (slash == std::string_view::npos) ? rel.substr(start) : rel.substr(start, slash - start);
    if (seg.empty() || seg == "." || seg == ".." || seg.back() == ' ' || seg.back() == '.' ||
        IsWinReservedSegment(seg)) {
      return false;
    }
    if (slash == std::string_view::npos) {
      break;
    }
    start = slash + 1U;
  }
  return true;
}

std::string_view CurrentPlatformKey() noexcept {
#ifdef _WIN32
  return "windows";
#elif defined(__APPLE__)
  return "macos";
#else
  return "linux";
#endif
}

bool IsReparseOrSymlink(const std::filesystem::path& p, Diagnostic& error) {
  std::error_code ec;
  const auto st = std::filesystem::symlink_status(p, ec);
  if (ec) {
    SetErr(Verdict::kMalformedInput, error, "stat_failed",
           "failed to stat path: " + pal::PathToUtf8Safe(p));
    return true;
  }
  if (std::filesystem::is_symlink(st)) {
    SetErr(Verdict::kMalformedInput, error, "symlink_rejected",
           "symlinks are forbidden in plugin directories: " + pal::PathToUtf8Safe(p));
    return true;
  }
#ifdef _WIN32
  const DWORD attrs = GetFileAttributesW(p.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    SetErr(Verdict::kMalformedInput, error, "stat_failed",
           "failed to inspect attributes: " + pal::PathToUtf8Safe(p));
    return true;
  }
  if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
    SetErr(Verdict::kMalformedInput, error, "reparse_point_rejected",
           "Windows reparse points/junctions are forbidden: " + pal::PathToUtf8Safe(p));
    return true;
  }
#endif
  return false;
}

bool IsPathInsideDir(const std::filesystem::path& child, const std::filesystem::path& root) {
  auto rit = root.begin();
  auto cit = child.begin();
  for (; rit != root.end(); ++rit, ++cit) {
    if (cit == child.end() || *cit != *rit) {
      return false;
    }
  }
  return true;
}

std::string SerializeJsonValue(const JsonValue& val) {
  if (val.IsNull()) {
    return "null";
  }
  if (val.IsBool()) {
    return val.AsBool() ? "true" : "false";
  }
  if (val.IsNumber()) {
    return val.AsNumber().raw;
  }
  if (val.IsString()) {
    return "\"" + JsonEscapeString(val.AsString()) + "\"";
  }
  if (val.IsArray()) {
    std::string out = "[";
    const auto& arr = val.AsArray();
    for (std::size_t i = 0U; i < arr.size(); ++i) {
      if (i > 0U) {
        out.push_back(',');
      }
      out += SerializeJsonValue(arr[i]);
    }
    out.push_back(']');
    return out;
  }
  std::string out = "{";
  const auto& obj = val.AsObject();
  for (std::size_t i = 0U; i < obj.size(); ++i) {
    if (i > 0U) {
      out.push_back(',');
    }
    out.push_back('"');
    out += JsonEscapeString(obj[i].first);
    out += "\":";
    out += SerializeJsonValue(obj[i].second);
  }
  out.push_back('}');
  return out;
}

bool CheckAllowedObjectKeys(const JsonValue::Object& obj, std::span<const std::string_view> allowed,
                            Diagnostic& error) {
  for (const auto& [k, v] : obj) {
    (void)v;
    bool ok = false;
    for (std::string_view a : allowed) {
      if (k == a) {
        ok = true;
        break;
      }
    }
    if (!ok) {
      SetErr(Verdict::kMalformedInput, error, "unknown_manifest_key", "unknown manifest key: " + k);
      return false;
    }
  }
  return true;
}

bool IsLowerOrUpperHex(std::string_view s) noexcept {
  for (char ch : s) {
    const bool ok =
        (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
    if (!ok) {
      return false;
    }
  }
  return true;
}

std::string ToLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char ch : s) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

struct PinnedEntrypoint {
  std::filesystem::path path;
#ifdef _WIN32
  HANDLE handle = INVALID_HANDLE_VALUE;
#else
  std::filesystem::path temp_file_to_unlink;
  std::filesystem::path temp_dir_to_remove;
#endif
  PinnedEntrypoint() = default;
  PinnedEntrypoint(const PinnedEntrypoint&) = delete;
  PinnedEntrypoint& operator=(const PinnedEntrypoint&) = delete;
  ~PinnedEntrypoint() {
#ifdef _WIN32
    if (handle != INVALID_HANDLE_VALUE) {
      CloseHandle(handle);
    }
#else
    std::error_code ec;
    if (!temp_file_to_unlink.empty()) {
      std::filesystem::remove(temp_file_to_unlink, ec);
    }
    if (!temp_dir_to_remove.empty()) {
      std::filesystem::remove(temp_dir_to_remove, ec);
    }
#endif
  }
};

Verdict VerifyAndPinEntrypoint(const std::filesystem::path& plugin_dir,
                               const std::string& rel_entry, const std::string& expected_sha256_hex,
                               bool pin_for_exec, PinnedEntrypoint& out_pin, Diagnostic& error) {
  out_pin.path.clear();
  if (!IsSafeRelativeEntrypoint(rel_entry)) {
    return SetErr(Verdict::kMalformedInput, error, "unsafe_entrypoint",
                  "entrypoint must be a safe relative POSIX path inside plugin dir");
  }
  std::error_code ec;
  if (IsReparseOrSymlink(plugin_dir, error)) {
    return Verdict::kMalformedInput;
  }
  const std::filesystem::path root_real = std::filesystem::canonical(plugin_dir, ec);
  if (ec || !std::filesystem::is_directory(root_real, ec)) {
    return SetErr(Verdict::kMalformedInput, error, "invalid_plugin_dir",
                  "plugin directory does not exist or cannot be resolved");
  }
  std::filesystem::path cur = root_real;
  std::size_t start = 0U;
  while (start <= rel_entry.size()) {
    const std::size_t slash = rel_entry.find('/', start);
    const std::string_view seg = (slash == std::string_view::npos)
                                     ? std::string_view(rel_entry).substr(start)
                                     : std::string_view(rel_entry).substr(start, slash - start);
    cur /= pal::Utf8ToPath(seg);
    if (IsReparseOrSymlink(cur, error)) {
      return Verdict::kMalformedInput;
    }
    if (slash == std::string_view::npos) {
      break;
    }
    const auto st = std::filesystem::symlink_status(cur, ec);
    if (ec || !std::filesystem::is_directory(st)) {
      return SetErr(Verdict::kMalformedInput, error, "invalid_entrypoint_parent",
                    "entrypoint parent is not a real directory");
    }
    start = slash + 1U;
  }

  const std::filesystem::path entry_real = std::filesystem::canonical(cur, ec);
  if (ec || !IsPathInsideDir(entry_real, root_real)) {
    return SetErr(Verdict::kMalformedInput, error, "entrypoint_escape",
                  "entrypoint escapes plugin directory");
  }
  if (IsReparseOrSymlink(entry_real, error)) {
    return Verdict::kMalformedInput;
  }

  std::vector<std::uint8_t> bytes;
#ifdef _WIN32
  HANDLE h = CreateFileW(entry_real.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return SetErr(Verdict::kMalformedInput, error, "entrypoint_open_failed",
                  "failed to open entrypoint with read-only share lock");
  }
  BY_HANDLE_FILE_INFORMATION info{};
  if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &info) ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
    CloseHandle(h);
    return SetErr(Verdict::kMalformedInput, error, "entrypoint_not_regular",
                  "entrypoint must be a regular non-reparse file");
  }
  LARGE_INTEGER fsz{};
  if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < 0 ||
      static_cast<std::uint64_t>(fsz.QuadPart) > kMaxPluginEntrypointBytes) {
    CloseHandle(h);
    return SetErr(Verdict::kResourceExhaustion, error, "entrypoint_too_large",
                  "entrypoint exceeds maximum size");
  }
  bytes.reserve(static_cast<std::size_t>(fsz.QuadPart));
  std::array<std::uint8_t, 32768> buf{};
  for (;;) {
    DWORD got = 0UL;
    if (!ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
      CloseHandle(h);
      return SetErr(Verdict::kMalformedInput, error, "entrypoint_read_failed",
                    "failed to read entrypoint");
    }
    if (got == 0UL) {
      break;
    }
    if (bytes.size() + static_cast<std::size_t>(got) > kMaxPluginEntrypointBytes) {
      CloseHandle(h);
      return SetErr(Verdict::kResourceExhaustion, error, "entrypoint_too_large",
                    "entrypoint exceeds maximum size");
    }
    bytes.insert(bytes.end(), buf.data(), buf.data() + got);
  }
  if (!expected_sha256_hex.empty()) {
    Digest256 expected{};
    if (!HexToDigest(expected_sha256_hex, expected)) {
      CloseHandle(h);
      return SetErr(Verdict::kMalformedInput, error, "invalid_checksum_hex",
                    "checksum_sha256 must be 64 hex characters");
    }
    const Digest256 actual = Sha256(bytes);
    if (!DigestEqual(actual, expected)) {
      CloseHandle(h);
      return SetErr(Verdict::kMalformedInput, error, "checksum_mismatch",
                    "entrypoint SHA-256 mismatch (expected " + ToLowerAscii(expected_sha256_hex) +
                        ", got " + DigestToHex(actual) + ")");
    }
  }
  out_pin.path = entry_real;
  if (pin_for_exec) {
    out_pin.handle = h;
  } else {
    CloseHandle(h);
  }
  return Verdict::kClean;
#else
  int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK;
#ifdef O_CLOEXEC
  flags |= O_CLOEXEC;
#endif
  const int fd = ::open(entry_real.c_str(), flags);
  if (fd < 0) {
    return SetErr(Verdict::kMalformedInput, error, "entrypoint_open_failed",
                  "failed to open entrypoint without following symlinks");
  }
  struct stat st = {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    ::close(fd);
    return SetErr(Verdict::kMalformedInput, error, "entrypoint_not_regular",
                  "entrypoint must be a regular file");
  }
  if (st.st_size < 0 || static_cast<std::uint64_t>(st.st_size) > kMaxPluginEntrypointBytes) {
    ::close(fd);
    return SetErr(Verdict::kResourceExhaustion, error, "entrypoint_too_large",
                  "entrypoint exceeds maximum size");
  }
  bytes.reserve(static_cast<std::size_t>(st.st_size));
  std::array<std::uint8_t, 32768> buf{};
  for (;;) {
    const ssize_t n = ::read(fd, buf.data(), buf.size());
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0) {
      ::close(fd);
      return SetErr(Verdict::kMalformedInput, error, "entrypoint_read_failed",
                    "failed to read entrypoint");
    }
    if (n == 0) {
      break;
    }
    if (bytes.size() + static_cast<std::size_t>(n) > kMaxPluginEntrypointBytes) {
      ::close(fd);
      return SetErr(Verdict::kResourceExhaustion, error, "entrypoint_too_large",
                    "entrypoint exceeds maximum size");
    }
    bytes.insert(bytes.end(), buf.data(), buf.data() + n);
  }
  ::close(fd);
  if (!expected_sha256_hex.empty()) {
    Digest256 expected{};
    if (!HexToDigest(expected_sha256_hex, expected)) {
      return SetErr(Verdict::kMalformedInput, error, "invalid_checksum_hex",
                    "checksum_sha256 must be 64 hex characters");
    }
    const Digest256 actual = Sha256(bytes);
    if (!DigestEqual(actual, expected)) {
      return SetErr(Verdict::kMalformedInput, error, "checksum_mismatch",
                    "entrypoint SHA-256 mismatch (expected " + ToLowerAscii(expected_sha256_hex) +
                        ", got " + DigestToHex(actual) + ")");
    }
  }
  if (pin_for_exec && !expected_sha256_hex.empty()) {
    char dir_tmpl[] = "/tmp/rf_plug_XXXXXX";
    char* tdir = ::mkdtemp(dir_tmpl);
    if (tdir == nullptr) {
      return SetErr(Verdict::kInternalError, error, "pin_temp_failed",
                    "failed to create immutable staging directory");
    }
    out_pin.temp_dir_to_remove = tdir;
    const std::filesystem::path pinned = out_pin.temp_dir_to_remove / entry_real.filename();
    int pflags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW;
#ifdef O_CLOEXEC
    pflags |= O_CLOEXEC;
#endif
    const int pfd = ::open(pinned.c_str(), pflags, 0500);
    if (pfd < 0) {
      return SetErr(Verdict::kInternalError, error, "pin_temp_failed",
                    "failed to create immutable pinned entrypoint");
    }
    (void)::fchmod(pfd, 0500);
    std::size_t off = 0U;
    while (off < bytes.size()) {
      const ssize_t wn = ::write(pfd, bytes.data() + off, bytes.size() - off);
      if (wn < 0 && errno == EINTR) {
        continue;
      }
      if (wn <= 0) {
        ::close(pfd);
        out_pin.temp_file_to_unlink = pinned;
        return SetErr(Verdict::kInternalError, error, "pin_temp_failed",
                      "failed to write pinned entrypoint");
      }
      off += static_cast<std::size_t>(wn);
    }
    ::close(pfd);
    out_pin.temp_file_to_unlink = pinned;
    out_pin.path = pinned;
    return Verdict::kClean;
  }
  out_pin.path = entry_real;
  return Verdict::kClean;
#endif
}

Verdict VerifyEntrypointAndChecksum(const std::filesystem::path& plugin_dir,
                                    const std::string& rel_entry,
                                    const std::string& expected_sha256_hex,
                                    std::filesystem::path& out_path, Diagnostic& error) {
  PinnedEntrypoint pin;
  const Verdict v =
      VerifyAndPinEntrypoint(plugin_dir, rel_entry, expected_sha256_hex, false, pin, error);
  if (v == Verdict::kClean) {
    out_path = std::move(pin.path);
  }
  return v;
}

std::filesystem::path ResolveCurrentExecutablePath() {
#ifdef _WIN32
  std::wstring buf(512U, L'\0');
  for (int i = 0; i < 6; ++i) {
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0UL) {
      return {};
    }
    if (n < buf.size() - 1U) {
      buf.resize(n);
      return std::filesystem::path(buf);
    }
    buf.resize(buf.size() * 2U);
  }
  return {};
#elif defined(__APPLE__)
  uint32_t sz = 0U;
  (void)_NSGetExecutablePath(nullptr, &sz);
  if (sz == 0U || sz > 32768U) {
    return {};
  }
  std::string buf(sz, '\0');
  if (_NSGetExecutablePath(buf.data(), &sz) != 0) {
    return {};
  }
  buf.resize(std::strlen(buf.c_str()));
  std::error_code ec;
  const auto canon = std::filesystem::canonical(std::filesystem::path(buf), ec);
  return ec ? std::filesystem::path(buf) : canon;
#else
  std::error_code ec;
  const auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
  return ec ? std::filesystem::path{} : p;
#endif
}

std::string GetEnvString(const char* name) {
#ifdef _WIN32
  std::size_t needed = 0U;
  if (getenv_s(&needed, nullptr, 0U, name) != 0 || needed <= 1U) {
    return {};
  }
  std::string out(needed - 1U, '\0');
  if (getenv_s(&needed, out.data(), needed, name) != 0) {
    return {};
  }
  return out;
#else
  const char* val = std::getenv(name);
  return (val != nullptr) ? std::string(val) : std::string{};
#endif
}

std::filesystem::path FindPythonInterpreter() {
  const std::string env_py = GetEnvString("REPLAYFOLD_PYTHON");
  if (!env_py.empty()) {
    const std::filesystem::path p = pal::Utf8ToPath(env_py);
    std::error_code ec;
    if (std::filesystem::is_regular_file(p, ec) && !ec) {
      return p;
    }
  }
  const std::string path_env = GetEnvString("PATH");
#ifdef _WIN32
  constexpr char kSep = ';';
  const std::array<std::string_view, 2> names = {"python.exe", "python3.exe"};
#else
  constexpr char kSep = ':';
  const std::array<std::string_view, 2> names = {"python3", "python"};
#endif
  std::size_t start = 0U;
  while (start <= path_env.size()) {
    const std::size_t sep = path_env.find(kSep, start);
    const std::string_view dir = (sep == std::string_view::npos)
                                     ? std::string_view(path_env).substr(start)
                                     : std::string_view(path_env).substr(start, sep - start);
    if (!dir.empty() && dir != ".") {
      const std::filesystem::path dir_p = pal::Utf8ToPath(dir);
      if (dir_p.is_absolute()) {
        for (std::string_view nm : names) {
          const std::filesystem::path cand = dir_p / pal::Utf8ToPath(nm);
          std::error_code ec;
          if (std::filesystem::is_regular_file(cand, ec) && !ec) {
#ifdef _WIN32
            // Skip Microsoft Store alias stub (0-byte reparse point under WindowsApps).
            const DWORD attrs = GetFileAttributesW(cand.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
              continue;
            }
#else
            if (::access(cand.c_str(), X_OK) != 0) {
              continue;
            }
#endif
            return cand;
          }
        }
      }
    }
    if (sep == std::string_view::npos) {
      break;
    }
    start = sep + 1U;
  }
  return {};
}

bool HasExtensionAsciiCI(const std::filesystem::path& p, std::string_view ext) noexcept {
  const std::string s = ToLowerAscii(pal::PathToUtf8Safe(p.extension()));
  return s == ext;
}

#ifdef _WIN32
std::string QuoteWinArg(std::string_view arg) {
  std::string out;
  out.push_back('"');
  std::size_t backslashes = 0U;
  for (char ch : arg) {
    if (ch == '\\') {
      ++backslashes;
    } else if (ch == '"') {
      out.append(backslashes * 2U + 1U, '\\');
      out.push_back('"');
      backslashes = 0U;
    } else {
      out.append(backslashes, '\\');
      backslashes = 0U;
      out.push_back(ch);
    }
  }
  out.append(backslashes * 2U, '\\');
  out.push_back('"');
  return out;
}
#endif

std::string BuildCapabilitiesJsonArray(std::uint32_t mask) {
  std::string out = "[";
  bool first = true;
  for (std::size_t i = 0U; i < kAllCapabilities.size(); ++i) {
    if ((mask & (1U << i)) != 0U) {
      if (!first) {
        out.push_back(',');
      }
      first = false;
      out.push_back('"');
      out += kAllCapabilities[i];
      out.push_back('"');
    }
  }
  out.push_back(']');
  return out;
}

#ifdef _WIN32
std::vector<wchar_t> BuildScrubbedWinEnvBlock() {
  static constexpr std::array<std::string_view, 10> kAllowedKeys = {
      "PATH",
      "SYSTEMROOT",
      "SYSTEMDRIVE",
      "WINDIR",
      "COMSPEC",
      "TEMP",
      "TMP",
      "PATHEXT",
      "NUMBER_OF_PROCESSORS",
      "PROCESSOR_ARCHITECTURE",
  };
  std::vector<wchar_t> block;
  LPWCH raw = GetEnvironmentStringsW();
  if (raw == nullptr) {
    block.push_back(L'\0');
    block.push_back(L'\0');
    return block;
  }
  const wchar_t* p = raw;
  while (*p != L'\0') {
    const std::wstring entry(p);
    p += entry.size() + 1U;
    const std::size_t eq = entry.find(L'=');
    if (eq == std::wstring::npos || eq == 0U) {
      continue;
    }
    std::string key_upper;
    key_upper.reserve(eq);
    bool ascii = true;
    for (std::size_t i = 0U; i < eq; ++i) {
      const wchar_t wc = entry[i];
      if (wc > 0 && wc < 128) {
        key_upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(wc))));
      } else {
        ascii = false;
        break;
      }
    }
    if (!ascii || !ContainsStr(kAllowedKeys, key_upper)) {
      continue;
    }
    block.insert(block.end(), entry.begin(), entry.end());
    block.push_back(L'\0');
  }
  FreeEnvironmentStringsW(raw);
  if (block.empty()) {
    block.push_back(L'\0');
  }
  block.push_back(L'\0');
  return block;
}

std::wstring Utf8ToWide(std::string_view utf8) {
  if (utf8.empty()) {
    return {};
  }
  const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                         static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0) {
    return {};
  }
  std::wstring out(static_cast<std::size_t>(needed), L'\0');
  (void)MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                            static_cast<int>(utf8.size()), out.data(), needed);
  return out;
}

void DrainWinPipe(HANDLE h, std::size_t cap, std::string& out, std::atomic<bool>& overflow) {
  std::array<char, 16384> buf{};
  for (;;) {
    DWORD got = 0UL;
    if (!ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) || got == 0UL) {
      break;
    }
    if (out.size() + static_cast<std::size_t>(got) > cap) {
      overflow.store(true, std::memory_order_release);
      break;
    }
    out.append(buf.data(), static_cast<std::size_t>(got));
  }
}
#else
void DrainPosixFd(int fd, std::size_t cap, std::string& out, std::atomic<bool>& overflow) {
  std::array<char, 16384> buf{};
  for (;;) {
    const ssize_t n = ::read(fd, buf.data(), buf.size());
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      break;
    }
    if (out.size() + static_cast<std::size_t>(n) > cap) {
      overflow.store(true, std::memory_order_release);
      break;
    }
    out.append(buf.data(), static_cast<std::size_t>(n));
  }
}
#endif

PluginRunResult ExecuteJsonRpcProcess(const LoadedPluginRecord& record,
                                      const std::filesystem::path& verified_entry,
                                      std::string_view command_id, std::string_view args_json,
                                      const PluginRunOptions& options) {
  PluginRunResult res;
  std::vector<std::string> argv;
  if (HasExtensionAsciiCI(verified_entry, ".py")) {
    const std::filesystem::path py = FindPythonInterpreter();
    if (py.empty()) {
      res.verdict = Verdict::kInternalError;
      SetErr(res.verdict, res.error, "python_not_found",
             "python interpreter not found for JSON-RPC .py plugin");
      return res;
    }
    argv.push_back(pal::PathToUtf8Safe(py));
    argv.push_back("-E");
    argv.push_back("-s");
    argv.push_back("-u");
    argv.push_back(pal::PathToUtf8Safe(verified_entry));
  } else {
    argv.push_back(pal::PathToUtf8Safe(verified_entry));
  }

  const std::string request_line =
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"plugin/run\",\"params\":{\"command\":\"" +
      JsonEscapeString(command_id) + "\",\"args\":" + std::string(args_json) +
      ",\"granted_capabilities\":" + BuildCapabilitiesJsonArray(record.effective_capability_mask) +
      "}}\n";

  const std::uint64_t timeout_ms =
      std::clamp<std::uint64_t>(options.timeout_ms, 50ULL, kMaxPluginTimeoutMs);
  const std::size_t max_out =
      std::min<std::size_t>(options.max_output_bytes, kMaxPluginOutputBytes);

  std::string stdout_buf;
  std::string stderr_buf;
  std::atomic<bool> out_overflow{false};
  std::atomic<bool> err_overflow{false};
  bool timed_out = false;
  int exit_code = -1;

#ifdef _WIN32
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE in_r = nullptr, in_w = nullptr;
  HANDLE out_r = nullptr, out_w = nullptr;
  HANDLE err_r = nullptr, err_w = nullptr;
  if (!CreatePipe(&in_r, &in_w, &sa, 0UL) || !CreatePipe(&out_r, &out_w, &sa, 0UL) ||
      !CreatePipe(&err_r, &err_w, &sa, 0UL)) {
    if (in_r)
      CloseHandle(in_r);
    if (in_w)
      CloseHandle(in_w);
    if (out_r)
      CloseHandle(out_r);
    if (out_w)
      CloseHandle(out_w);
    if (err_r)
      CloseHandle(err_r);
    if (err_w)
      CloseHandle(err_w);
    res.verdict = Verdict::kInternalError;
    SetErr(res.verdict, res.error, "pipe_failed", "failed to create plugin stdio pipes");
    return res;
  }
  SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0UL);
  SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0UL);
  SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0UL);

  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job != nullptr) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    (void)SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
  }

  std::string cmdline;
  for (std::size_t i = 0U; i < argv.size(); ++i) {
    if (i > 0U) {
      cmdline.push_back(' ');
    }
    cmdline += QuoteWinArg(argv[i]);
  }
  std::wstring cmdline_w = Utf8ToWide(cmdline);
  std::vector<wchar_t> env_block = BuildScrubbedWinEnvBlock();

  std::array<HANDLE, 3> inherit_handles = {in_r, out_w, err_w};
  SIZE_T attr_size = 0U;
  (void)InitializeProcThreadAttributeList(nullptr, 1UL, 0UL, &attr_size);
  std::vector<std::uint8_t> attr_buf(attr_size);
  STARTUPINFOEXW siex{};
  siex.StartupInfo.cb = sizeof(siex);
  siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  siex.StartupInfo.hStdInput = in_r;
  siex.StartupInfo.hStdOutput = out_w;
  siex.StartupInfo.hStdError = err_w;
  DWORD create_flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED;
  bool attr_ok = false;
  if (attr_size > 0U) {
    siex.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (InitializeProcThreadAttributeList(siex.lpAttributeList, 1UL, 0UL, &attr_size) &&
        UpdateProcThreadAttribute(siex.lpAttributeList, 0UL, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                  inherit_handles.data(), inherit_handles.size() * sizeof(HANDLE),
                                  nullptr, nullptr)) {
      attr_ok = true;
      create_flags |= EXTENDED_STARTUPINFO_PRESENT;
    }
  }
  if (!attr_ok) {
    if (job != nullptr) {
      CloseHandle(job);
    }
    CloseHandle(in_r);
    CloseHandle(in_w);
    CloseHandle(out_r);
    CloseHandle(out_w);
    CloseHandle(err_r);
    CloseHandle(err_w);
    res.verdict = Verdict::kInternalError;
    SetErr(res.verdict, res.error, "spawn_failed",
           "failed to initialize PROC_THREAD_ATTRIBUTE_HANDLE_LIST");
    return res;
  }
  PROCESS_INFORMATION pi{};

  const BOOL ok = CreateProcessW(
      nullptr, cmdline_w.data(), nullptr, nullptr, TRUE, create_flags, env_block.data(),
      record.manifest.plugin_dir.empty() ? nullptr : record.manifest.plugin_dir.c_str(),
      &siex.StartupInfo, &pi);
  DeleteProcThreadAttributeList(siex.lpAttributeList);
  CloseHandle(in_r);
  CloseHandle(out_w);
  CloseHandle(err_w);
  if (!ok) {
    if (job != nullptr) {
      CloseHandle(job);
    }
    CloseHandle(in_w);
    CloseHandle(out_r);
    CloseHandle(err_r);
    res.verdict = Verdict::kInternalError;
    SetErr(res.verdict, res.error, "spawn_failed", "failed to spawn plugin process");
    return res;
  }
  bool job_assigned = false;
  if (job != nullptr) {
    job_assigned = (AssignProcessToJobObject(job, pi.hProcess) != FALSE);
  }
  if (ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
    if (job_assigned) {
      (void)TerminateJobObject(job, 125UL);
    } else {
      (void)TerminateProcess(pi.hProcess, 125UL);
    }
    WaitForSingleObject(pi.hProcess, 5000UL);
    if (job != nullptr) {
      CloseHandle(job);
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(in_w);
    CloseHandle(out_r);
    CloseHandle(err_r);
    res.verdict = Verdict::kInternalError;
    SetErr(res.verdict, res.error, "spawn_failed", "failed to resume plugin process");
    return res;
  }

  std::thread out_t(DrainWinPipe, out_r, max_out, std::ref(stdout_buf), std::ref(out_overflow));
  std::thread err_t(DrainWinPipe, err_r, kMaxPluginStderrBytes, std::ref(stderr_buf),
                    std::ref(err_overflow));
  std::thread in_t([in_w, &request_line]() {
    std::size_t woff = 0U;
    while (woff < request_line.size()) {
      DWORD written = 0UL;
      const DWORD chunk =
          static_cast<DWORD>(std::min<std::size_t>(request_line.size() - woff, 65536U));
      if (!WriteFile(in_w, request_line.data() + woff, chunk, &written, nullptr) ||
          written == 0UL) {
        break;
      }
      woff += static_cast<std::size_t>(written);
    }
    CloseHandle(in_w);
  });

  auto kill_tree = [&](DWORD code) {
    if (job_assigned) {
      (void)TerminateJobObject(job, code);
    } else {
      (void)TerminateProcess(pi.hProcess, code);
    }
  };

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  for (;;) {
    if (out_overflow.load(std::memory_order_acquire) ||
        err_overflow.load(std::memory_order_acquire)) {
      kill_tree(137UL);
      break;
    }
    const DWORD wr = WaitForSingleObject(pi.hProcess, 10UL);
    if (wr == WAIT_OBJECT_0) {
      break;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      timed_out = true;
      kill_tree(124UL);
      break;
    }
  }
  WaitForSingleObject(pi.hProcess, 5000UL);
  DWORD code_dw = 0UL;
  if (GetExitCodeProcess(pi.hProcess, &code_dw)) {
    exit_code = static_cast<int>(code_dw);
  }
  if (job != nullptr) {
    CloseHandle(job);
  }
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  in_t.join();
  out_t.join();
  err_t.join();
  CloseHandle(out_r);
  CloseHandle(err_r);
#else
  auto make_cloexec_pipe = [](int fds[2]) -> bool {
#if defined(__linux__)
    return ::pipe2(fds, O_CLOEXEC) == 0;
#else
    if (::pipe(fds) != 0) {
      return false;
    }
    (void)::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    (void)::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return true;
#endif
  };
  int in_pipe[2]{-1, -1};
  int out_pipe[2]{-1, -1};
  int err_pipe[2]{-1, -1};
  if (!make_cloexec_pipe(in_pipe) || !make_cloexec_pipe(out_pipe) || !make_cloexec_pipe(err_pipe)) {
    if (in_pipe[0] >= 0)
      ::close(in_pipe[0]);
    if (in_pipe[1] >= 0)
      ::close(in_pipe[1]);
    if (out_pipe[0] >= 0)
      ::close(out_pipe[0]);
    if (out_pipe[1] >= 0)
      ::close(out_pipe[1]);
    if (err_pipe[0] >= 0)
      ::close(err_pipe[0]);
    if (err_pipe[1] >= 0)
      ::close(err_pipe[1]);
    res.verdict = Verdict::kInternalError;
    SetErr(res.verdict, res.error, "pipe_failed", "failed to create plugin stdio pipes");
    return res;
  }
  static constexpr std::array<std::string_view, 7> kAllowedPosixEnv = {
      "PATH", "TMPDIR", "TEMP", "TMP", "LANG", "LC_ALL", "LC_CTYPE",
  };
  std::vector<std::string> env_store;
  if (environ != nullptr) {
    for (char** ep = environ; *ep != nullptr; ++ep) {
      const std::string_view entry(*ep);
      const std::size_t eq = entry.find('=');
      if (eq == std::string_view::npos) {
        continue;
      }
      const std::string_view key = entry.substr(0U, eq);
      if (!ContainsStr(kAllowedPosixEnv, key)) {
        continue;
      }
      env_store.emplace_back(entry);
    }
  }
  std::vector<char*> c_argv;
  c_argv.reserve(argv.size() + 1U);
  for (std::string& a : argv) {
    c_argv.push_back(a.data());
  }
  c_argv.push_back(nullptr);
  std::vector<char*> c_envp;
  c_envp.reserve(env_store.size() + 1U);
  for (std::string& e : env_store) {
    c_envp.push_back(e.data());
  }
  c_envp.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(in_pipe[0]);
    ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[0]);
    ::close(err_pipe[1]);
    res.verdict = Verdict::kInternalError;
    SetErr(res.verdict, res.error, "spawn_failed", "failed to fork plugin process");
    return res;
  }
  if (pid == 0) {
    (void)::setpgid(0, 0);
    if ((in_pipe[0] != STDIN_FILENO && ::dup2(in_pipe[0], STDIN_FILENO) < 0) ||
        (out_pipe[1] != STDOUT_FILENO && ::dup2(out_pipe[1], STDOUT_FILENO) < 0) ||
        (err_pipe[1] != STDERR_FILENO && ::dup2(err_pipe[1], STDERR_FILENO) < 0)) {
      _exit(126);
    }
    for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1], err_pipe[0], err_pipe[1]}) {
      if (fd > STDERR_FILENO) {
        ::close(fd);
      }
    }
    if (::chdir(record.manifest.plugin_dir.c_str()) != 0) {
      _exit(125);
    }
    ::execve(c_argv[0], c_argv.data(), c_envp.data());
    _exit(127);
  }
  (void)::setpgid(pid, pid);
  ::close(in_pipe[0]);
  ::close(out_pipe[1]);
  ::close(err_pipe[1]);

  std::thread out_t(DrainPosixFd, out_pipe[0], max_out, std::ref(stdout_buf),
                    std::ref(out_overflow));
  std::thread err_t(DrainPosixFd, err_pipe[0], kMaxPluginStderrBytes, std::ref(stderr_buf),
                    std::ref(err_overflow));
  std::thread in_t([fd = in_pipe[1], &request_line]() {
    sigset_t pset;
    sigemptyset(&pset);
    sigaddset(&pset, SIGPIPE);
    sigset_t old_mask;
    const bool masked = (::pthread_sigmask(SIG_BLOCK, &pset, &old_mask) == 0);
    bool got_epipe = false;
    std::size_t woff = 0U;
    while (woff < request_line.size()) {
      const ssize_t n = ::write(fd, request_line.data() + woff, request_line.size() - woff);
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n < 0 && errno == EPIPE) {
        got_epipe = true;
        break;
      }
      if (n <= 0) {
        break;
      }
      woff += static_cast<std::size_t>(n);
    }
    ::close(fd);
    if (masked) {
      if (got_epipe) {
#if defined(__linux__)
        struct timespec zero_ts = {};
        (void)::sigtimedwait(&pset, nullptr, &zero_ts);
#else
        // Only call sigwait if SIGPIPE is actually pending (never block when host set SIG_IGN).
        sigset_t pend;
        sigemptyset(&pend);
        if (::sigpending(&pend) == 0 && sigismember(&pend, SIGPIPE) == 1) {
          int sig = 0;
          (void)::sigwait(&pset, &sig);
        }
#endif
      }
      (void)::pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);
    }
  });

  auto wait_pid_retry = [&](int opts, int& st) -> pid_t {
    for (;;) {
      const pid_t r = ::waitpid(pid, &st, opts);
      if (r < 0 && errno == EINTR) {
        continue;
      }
      return r;
    }
  };

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  int status = 0;
  for (;;) {
    if (out_overflow.load(std::memory_order_acquire) ||
        err_overflow.load(std::memory_order_acquire)) {
      (void)::kill(-pid, SIGKILL);
      (void)::kill(pid, SIGKILL);
      (void)wait_pid_retry(0, status);
      break;
    }
    const pid_t wr = wait_pid_retry(WNOHANG, status);
    if (wr == pid || wr < 0) {
      break;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      timed_out = true;
      (void)::kill(-pid, SIGKILL);
      (void)::kill(pid, SIGKILL);
      (void)wait_pid_retry(0, status);
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  // Always terminate the child's process group so detached grandchildren cannot hold stdio open.
  (void)::kill(-pid, SIGKILL);
  if (WIFEXITED(status)) {
    exit_code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    exit_code = 128 + WTERMSIG(status);
  }
  in_t.join();
  out_t.join();
  err_t.join();
  ::close(out_pipe[0]);
  ::close(err_pipe[0]);
#endif

  res.exit_code = exit_code;
  if (stderr_buf.size() > 1024U) {
    stderr_buf.resize(1024U);
  }
  res.stderr_text = stderr_buf;
  if (timed_out) {
    res.verdict = Verdict::kResourceExhaustion;
    SetErr(res.verdict, res.error, "plugin_timeout", "plugin process exceeded timeout");
    return res;
  }
  if (out_overflow.load(std::memory_order_acquire)) {
    res.verdict = Verdict::kResourceExhaustion;
    SetErr(res.verdict, res.error, "plugin_output_overflow", "plugin stdout exceeded safety limit");
    return res;
  }
  if (err_overflow.load(std::memory_order_acquire)) {
    res.verdict = Verdict::kResourceExhaustion;
    SetErr(res.verdict, res.error, "plugin_stderr_overflow", "plugin stderr exceeded safety limit");
    return res;
  }

  // Trim single trailing CR/LF from newline-delimited JSON-RPC 2.0 response.
  std::string_view line(stdout_buf);
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
    line.remove_suffix(1U);
  }
  if (line.empty()) {
    res.verdict = Verdict::kInternalError;
    SetErr(res.verdict, res.error, "plugin_empty_output",
           "plugin exited with empty stdout (exit code " + std::to_string(exit_code) + ")");
    return res;
  }
  Limits jlim;
  jlim.max_file_bytes = max_out;
  jlim.max_line_bytes = max_out;
  jlim.max_string_bytes = max_out;
  jlim.max_object_keys = 256U;
  jlim.max_nesting_depth = 32U;
  const JsonParseResult parsed = ParseStrictJson(line, jlim);
  if (parsed.verdict != Verdict::kClean || !parsed.value.has_value() || !parsed.value->IsObject()) {
    res.verdict = Verdict::kMalformedInput;
    const std::string detail =
        parsed.error.message.empty()
            ? "plugin did not return a valid JSON-RPC 2.0 object"
            : ("plugin did not return a valid JSON-RPC 2.0 object: " + parsed.error.message);
    SetErr(res.verdict, res.error, "plugin_invalid_jsonrpc", detail);
    return res;
  }
  const JsonValue* ver = parsed.value->Find("jsonrpc");
  const JsonValue* id = parsed.value->Find("id");
  if (ver == nullptr || !ver->IsString() || ver->AsString() != "2.0" || id == nullptr ||
      !id->IsNumber() || !id->AsNumber().uint_val.has_value() || *id->AsNumber().uint_val != 1ULL) {
    res.verdict = Verdict::kMalformedInput;
    SetErr(res.verdict, res.error, "plugin_invalid_jsonrpc",
           "plugin response missing jsonrpc='2.0' or matching id=1");
    return res;
  }
  if (const JsonValue* err_obj = parsed.value->Find("error"); err_obj != nullptr) {
    std::string msg = "plugin returned JSON-RPC error";
    if (err_obj->IsObject()) {
      if (const JsonValue* em = err_obj->Find("message"); em != nullptr && em->IsString()) {
        msg = em->AsString();
      }
    }
    res.verdict = Verdict::kMalformedInput;
    SetErr(res.verdict, res.error, "plugin_rpc_error", msg);
    return res;
  }
  const JsonValue* result_val = parsed.value->Find("result");
  if (result_val == nullptr) {
    res.verdict = Verdict::kMalformedInput;
    SetErr(res.verdict, res.error, "plugin_missing_result",
           "plugin JSON-RPC response missing 'result'");
    return res;
  }
  res.verdict = Verdict::kClean;
  res.output_json = SerializeJsonValue(*result_val);
  return res;
}

int32_t RF_PLUGIN_CALL HostLogCallback(void* /*user_data*/, uint32_t /*level*/,
                                       const char* /*msg*/) {
  return RF_PLUGIN_OK;
}

PluginRunResult ExecuteNativePlugin(const LoadedPluginRecord& record,
                                    const std::filesystem::path& verified_entry,
                                    std::string_view command_id, std::string_view args_json,
                                    const PluginRunOptions& options) {
  static std::mutex g_native_plugin_mutex;
  std::lock_guard<std::mutex> lock(g_native_plugin_mutex);

  PluginRunResult res;
  const std::size_t max_out =
      std::min<std::size_t>(options.max_output_bytes, kMaxPluginOutputBytes);

#ifdef _WIN32
  HMODULE mod = LoadLibraryExW(verified_entry.c_str(), nullptr,
                               LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (mod == nullptr) {
    res.verdict = Verdict::kInternalError;
    SetErr(res.verdict, res.error, "plugin_load_failed",
           "LoadLibraryExW failed for native plugin (Win32 error " +
               std::to_string(GetLastError()) + ")");
    return res;
  }
  struct LibGuard {
    HMODULE m;
    ~LibGuard() {
      if (m != nullptr) {
        FreeLibrary(m);
      }
    }
  } guard{mod};
  FARPROC raw_sym = GetProcAddress(mod, "rf_plugin_init_v1");
#else
  void* mod = ::dlopen(verified_entry.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (mod == nullptr) {
    const char* dl_err = ::dlerror();
    res.verdict = Verdict::kInternalError;
    SetErr(res.verdict, res.error, "plugin_load_failed",
           std::string("dlopen failed: ") + (dl_err != nullptr ? dl_err : "unknown"));
    return res;
  }
  struct LibGuard {
    void* m;
    ~LibGuard() {
      if (m != nullptr) {
        ::dlclose(m);
      }
    }
  } guard{mod};
  void* raw_sym = ::dlsym(mod, "rf_plugin_init_v1");
#endif

  if (raw_sym == nullptr) {
    res.verdict = Verdict::kMalformedInput;
    SetErr(res.verdict, res.error, "missing_init_symbol",
           "native plugin missing required rf_plugin_init_v1 export");
    return res;
  }

  rf_plugin_init_v1_fn init_fn = nullptr;
  static_assert(sizeof(init_fn) == sizeof(raw_sym), "function/object pointer size");
  std::memcpy(&init_fn, &raw_sym, sizeof(init_fn));

  rf_plugin_host_v1_t host{};
  RF_PLUGIN_INIT_STRUCT(&host, rf_plugin_host_v1_t);
  host.granted_capabilities = record.effective_capability_mask;
  host.log_fn = &HostLogCallback;

  rf_plugin_descriptor_v1_t desc{};
  std::memset(&desc, 0, sizeof(desc));
  const int32_t init_rc = init_fn(&host, &desc);
  if (init_rc != RF_PLUGIN_OK) {
    res.verdict = Verdict::kMalformedInput;
    SetErr(res.verdict, res.error, "plugin_init_failed",
           "rf_plugin_init_v1 returned status " + std::to_string(init_rc));
    return res;
  }
  if (desc.struct_size < sizeof(rf_plugin_descriptor_v1_t) ||
      (desc.abi_version >> 16U) != RF_PLUGIN_API_VERSION_MAJOR) {
    res.verdict = Verdict::kMalformedInput;
    SetErr(res.verdict, res.error, "plugin_abi_mismatch", "native plugin descriptor ABI mismatch");
    return res;
  }
  struct ShutdownGuard {
    void(RF_PLUGIN_CALL* fn)(void);
    ~ShutdownGuard() {
      if (fn != nullptr) {
        fn();
      }
    }
  } sd_guard{desc.shutdown};
  if (desc.id == nullptr || desc.name == nullptr || desc.version == nullptr ||
      std::string_view(desc.id) != record.manifest.id || !IsValidPrintableString(desc.name, 128U) ||
      !IsValidSemVer(desc.version)) {
    res.verdict = Verdict::kMalformedInput;
    SetErr(res.verdict, res.error, "plugin_descriptor_mismatch",
           "native plugin descriptor metadata does not match manifest");
    return res;
  }
  if ((desc.capabilities & ~record.effective_capability_mask) != 0U) {
    res.verdict = Verdict::kMalformedInput;
    SetErr(res.verdict, res.error, "capability_escalation_rejected",
           "native plugin requested capabilities beyond manifest/policy grant");
    return res;
  }
  if (desc.run_command == nullptr) {
    res.verdict = Verdict::kMalformedInput;
    SetErr(res.verdict, res.error, "missing_run_command",
           "native plugin does not implement run_command");
    return res;
  }

  const std::string cmd_str(command_id);
  std::size_t buf_cap = std::min<std::size_t>(65536U, max_out);
  std::string out_buf(buf_cap, '\0');
  for (int attempt = 0; attempt < 6; ++attempt) {
    std::size_t out_len = 0U;
    const int32_t rc = desc.run_command(cmd_str.c_str(), args_json.data(), args_json.size(),
                                        out_buf.data(), out_buf.size(), &out_len);
    if (rc == RF_PLUGIN_OK) {
      std::size_t actual_len = 0U;
      if (out_len > 0U && out_len <= out_buf.size()) {
        actual_len = out_len;
      } else {
        const void* nul = std::memchr(out_buf.data(), '\0', out_buf.size());
        actual_len = (nul != nullptr)
                         ? static_cast<std::size_t>(static_cast<const char*>(nul) - out_buf.data())
                         : out_buf.size();
      }
      out_buf.resize(actual_len);
      while (!out_buf.empty() && out_buf.back() == '\0') {
        out_buf.pop_back();
      }
      Limits rlim;
      rlim.max_file_bytes = max_out;
      rlim.max_line_bytes = max_out;
      rlim.max_string_bytes = max_out;
      rlim.max_object_keys = 256U;
      rlim.max_nesting_depth = 32U;
      const JsonParseResult rparsed = ParseStrictJson(out_buf, rlim);
      if (rparsed.verdict != Verdict::kClean || !rparsed.value.has_value()) {
        res.verdict = Verdict::kMalformedInput;
        SetErr(res.verdict, res.error, "native_plugin_invalid_json",
               "native plugin returned invalid JSON output");
        return res;
      }
      res.verdict = Verdict::kClean;
      res.output_json = SerializeJsonValue(*rparsed.value);
      return res;
    }
    if (rc == RF_PLUGIN_ERR_BUFFER_TOO_SMALL && out_len > buf_cap && out_len <= max_out) {
      buf_cap = out_len;
      out_buf.assign(buf_cap, '\0');
      continue;
    }
    res.verdict = (rc == RF_PLUGIN_ERR_PERMISSION_DENIED || rc == RF_PLUGIN_ERR_MALFORMED ||
                   rc == RF_PLUGIN_ERR_INVALID_ARG || rc == RF_PLUGIN_ERR_NOT_FOUND)
                      ? Verdict::kMalformedInput
                      : Verdict::kInternalError;
    res.exit_code = rc;
    SetErr(res.verdict, res.error, "native_plugin_error",
           "native plugin returned status " + std::to_string(rc));
    return res;
  }
  res.verdict = Verdict::kResourceExhaustion;
  SetErr(res.verdict, res.error, "plugin_output_overflow",
         "native plugin output exceeded maximum allowed buffer");
  return res;
}

}  // namespace

std::string_view ToString(PluginRuntime runtime) noexcept {
  switch (runtime) {
    case PluginRuntime::kNativeCAbi:
      return "native_c_abi";
    case PluginRuntime::kJsonRpcProcess:
      return "jsonrpc_process";
  }
  return "unknown";
}

std::string_view ToString(PluginCapability cap) noexcept {
  switch (cap) {
    case PluginCapability::kReadTrace:
      return "read_trace";
    case PluginCapability::kWriteAnnotations:
      return "write_annotations";
    case PluginCapability::kIngestEvents:
      return "ingest_events";
    case PluginCapability::kDecodePayload:
      return "decode_payload";
    case PluginCapability::kRunExternalTool:
      return "run_external_tool";
    case PluginCapability::kUiContribute:
      return "ui_contribute";
    case PluginCapability::kNone:
      return "none";
  }
  return "unknown";
}

bool ParsePluginCapability(std::string_view name, PluginCapability& out) noexcept {
  if (name == "read_trace") {
    out = PluginCapability::kReadTrace;
    return true;
  }
  if (name == "write_annotations") {
    out = PluginCapability::kWriteAnnotations;
    return true;
  }
  if (name == "ingest_events") {
    out = PluginCapability::kIngestEvents;
    return true;
  }
  if (name == "decode_payload") {
    out = PluginCapability::kDecodePayload;
    return true;
  }
  if (name == "run_external_tool") {
    out = PluginCapability::kRunExternalTool;
    return true;
  }
  if (name == "ui_contribute") {
    out = PluginCapability::kUiContribute;
    return true;
  }
  return false;
}

Verdict ValidatePluginDirectory(const std::filesystem::path& plugin_dir, PluginManifest& out,
                                Diagnostic& error) {
  out = PluginManifest{};
  std::error_code ec;
  if (!std::filesystem::exists(plugin_dir, ec) || ec) {
    return SetErr(Verdict::kMalformedInput, error, "plugin_dir_missing",
                  "plugin directory does not exist: " + pal::PathToUtf8Safe(plugin_dir));
  }
  if (IsReparseOrSymlink(plugin_dir, error)) {
    return Verdict::kMalformedInput;
  }
  if (!std::filesystem::is_directory(plugin_dir, ec) || ec) {
    return SetErr(Verdict::kMalformedInput, error, "not_directory",
                  "plugin path is not a directory");
  }
  const std::filesystem::path manifest_path = plugin_dir / "plugin.json";
  if (IsReparseOrSymlink(manifest_path, error)) {
    return Verdict::kMalformedInput;
  }
  std::vector<std::uint8_t> raw;
  const Verdict rv = ReadRegularFileSafe(manifest_path, kMaxPluginManifestBytes, raw, error);
  if (rv != Verdict::kClean) {
    return rv;
  }

  Limits lim;
  lim.max_file_bytes = kMaxPluginManifestBytes;
  lim.max_line_bytes = kMaxPluginManifestBytes;
  lim.max_string_bytes = 4096U;
  lim.max_object_keys = 64U;
  const JsonParseResult parsed =
      ParseStrictJson(std::string_view(reinterpret_cast<const char*>(raw.data()), raw.size()), lim);
  if (parsed.verdict != Verdict::kClean || !parsed.value.has_value() || !parsed.value->IsObject()) {
    error = parsed.error;
    if (error.code.empty()) {
      SetErr(Verdict::kMalformedInput, error, "invalid_manifest",
             "plugin.json must be a strict JSON object");
    }
    return Verdict::kMalformedInput;
  }

  const auto& root = parsed.value->AsObject();
  constexpr std::array<std::string_view, 12> kTopKeys = {
      "id",           "name",        "version",     "api_version",     "runtime",
      "entrypoint",   "entrypoints", "description", "checksum_sha256", "checksums_sha256",
      "capabilities", "ui",
  };
  if (!CheckAllowedObjectKeys(root, kTopKeys, error)) {
    return Verdict::kMalformedInput;
  }

  auto req_str = [&](std::string_view key, std::string& dst) -> bool {
    const JsonValue* v = parsed.value->Find(key);
    if (v == nullptr || !v->IsString()) {
      SetErr(Verdict::kMalformedInput, error, "missing_manifest_field",
             "manifest requires string field: " + std::string(key));
      return false;
    }
    dst = v->AsString();
    return true;
  };

  if (!req_str("id", out.id) || !IsValidPluginId(out.id)) {
    if (error.code.empty()) {
      SetErr(Verdict::kMalformedInput, error, "invalid_plugin_id",
             "id must be lowercase reverse-DNS (e.g. io.replayfold.cppcheck)");
    }
    return Verdict::kMalformedInput;
  }
  if (!req_str("name", out.name) || !IsValidPrintableString(out.name, 128U)) {
    if (error.code.empty()) {
      SetErr(Verdict::kMalformedInput, error, "invalid_plugin_name", "invalid plugin name");
    }
    return Verdict::kMalformedInput;
  }
  if (!req_str("version", out.version) || !IsValidSemVer(out.version)) {
    if (error.code.empty()) {
      SetErr(Verdict::kMalformedInput, error, "invalid_semver", "version must be strict SemVer");
    }
    return Verdict::kMalformedInput;
  }
  const JsonValue* api_v = parsed.value->Find("api_version");
  if (api_v == nullptr || !api_v->IsNumber() || !api_v->AsNumber().uint_val.has_value() ||
      *api_v->AsNumber().uint_val != kPluginApiVersion) {
    return SetErr(Verdict::kMalformedInput, error, "unsupported_api_version",
                  "api_version must equal 1");
  }
  out.api_version = kPluginApiVersion;

  std::string runtime_s;
  if (!req_str("runtime", runtime_s)) {
    return Verdict::kMalformedInput;
  }
  if (runtime_s == "native_c_abi") {
    out.runtime = PluginRuntime::kNativeCAbi;
  } else if (runtime_s == "jsonrpc_process") {
    out.runtime = PluginRuntime::kJsonRpcProcess;
  } else {
    return SetErr(Verdict::kMalformedInput, error, "invalid_runtime",
                  "runtime must be 'native_c_abi' or 'jsonrpc_process'");
  }

  if (const JsonValue* desc_v = parsed.value->Find("description"); desc_v != nullptr) {
    if (!desc_v->IsString() || desc_v->AsString().size() > 512U ||
        HasControlChars(desc_v->AsString())) {
      return SetErr(Verdict::kMalformedInput, error, "invalid_description",
                    "description must be printable UTF-8 <= 512 bytes");
    }
    out.description = desc_v->AsString();
  }

  const std::string_view os_key = CurrentPlatformKey();
  if (const JsonValue* eps = parsed.value->Find("entrypoints"); eps != nullptr) {
    if (!eps->IsObject()) {
      return SetErr(Verdict::kMalformedInput, error, "invalid_entrypoints",
                    "entrypoints must be an object mapping OS names");
    }
    constexpr std::array<std::string_view, 3> kOsKeys = {"windows", "linux", "macos"};
    if (!CheckAllowedObjectKeys(eps->AsObject(), kOsKeys, error)) {
      return Verdict::kMalformedInput;
    }
    for (const auto& [k, e] : eps->AsObject()) {
      if (!e.IsString() || !IsSafeRelativeEntrypoint(e.AsString())) {
        return SetErr(Verdict::kMalformedInput, error, "unsafe_entrypoint",
                      "entrypoints." + k + " must be a safe relative POSIX path");
      }
      if (k == os_key) {
        out.entrypoint = e.AsString();
      }
    }
  }
  if (out.entrypoint.empty()) {
    const JsonValue* ep = parsed.value->Find("entrypoint");
    if (ep == nullptr || !ep->IsString()) {
      return SetErr(Verdict::kMalformedInput, error, "missing_entrypoint",
                    "manifest requires entrypoint or platform entrypoints." + std::string(os_key));
    }
    out.entrypoint = ep->AsString();
  }

  if (const JsonValue* css = parsed.value->Find("checksums_sha256"); css != nullptr) {
    if (!css->IsObject()) {
      return SetErr(Verdict::kMalformedInput, error, "invalid_checksums",
                    "checksums_sha256 must be an object mapping OS names");
    }
    constexpr std::array<std::string_view, 3> kOsKeys = {"windows", "linux", "macos"};
    if (!CheckAllowedObjectKeys(css->AsObject(), kOsKeys, error)) {
      return Verdict::kMalformedInput;
    }
    for (const auto& [k, cv] : css->AsObject()) {
      if (!cv.IsString() || cv.AsString().size() != 64U || !IsLowerOrUpperHex(cv.AsString())) {
        return SetErr(Verdict::kMalformedInput, error, "invalid_checksum_hex",
                      "checksums_sha256." + k + " must be exactly 64 hex characters");
      }
      if (k == os_key) {
        out.checksum_sha256 = ToLowerAscii(cv.AsString());
      }
    }
  }
  if (out.checksum_sha256.empty()) {
    if (const JsonValue* cs = parsed.value->Find("checksum_sha256"); cs != nullptr) {
      if (!cs->IsString() || cs->AsString().size() != 64U || !IsLowerOrUpperHex(cs->AsString())) {
        return SetErr(Verdict::kMalformedInput, error, "invalid_checksum_hex",
                      "checksum_sha256 must be exactly 64 hex characters");
      }
      out.checksum_sha256 = ToLowerAscii(cs->AsString());
    }
  }

  const JsonValue* caps_v = parsed.value->Find("capabilities");
  if (caps_v == nullptr || !caps_v->IsArray()) {
    return SetErr(Verdict::kMalformedInput, error, "missing_capabilities",
                  "manifest requires capabilities array (use [] for zero permissions)");
  }
  std::unordered_set<std::string> seen_caps;
  for (const JsonValue& cv : caps_v->AsArray()) {
    if (!cv.IsString()) {
      return SetErr(Verdict::kMalformedInput, error, "invalid_capability",
                    "capabilities entries must be strings");
    }
    PluginCapability cap{};
    if (!ParsePluginCapability(cv.AsString(), cap)) {
      return SetErr(Verdict::kMalformedInput, error, "unknown_capability",
                    "unknown capability: " + cv.AsString());
    }
    if (!seen_caps.insert(cv.AsString()).second) {
      return SetErr(Verdict::kMalformedInput, error, "duplicate_capability",
                    "duplicate capability: " + cv.AsString());
    }
    out.capabilities.push_back(cv.AsString());
    out.capability_mask |= static_cast<std::uint32_t>(cap);
  }

  if (const JsonValue* ui_v = parsed.value->Find("ui"); ui_v != nullptr) {
    if (!ui_v->IsObject()) {
      return SetErr(Verdict::kMalformedInput, error, "invalid_ui", "ui must be an object");
    }
    constexpr std::array<std::string_view, 4> kUiKeys = {"menus", "commands", "panels", "decoders"};
    if (!CheckAllowedObjectKeys(ui_v->AsObject(), kUiKeys, error)) {
      return Verdict::kMalformedInput;
    }

    std::unordered_set<std::string> cmd_ids;
    constexpr std::size_t kMaxUiEntries = 64U;
    if (const JsonValue* cmds = ui_v->Find("commands"); cmds != nullptr) {
      if (!cmds->IsArray() || cmds->AsArray().size() > kMaxUiEntries) {
        return SetErr(Verdict::kMalformedInput, error, "invalid_commands",
                      "ui.commands must be an array of at most 64 entries");
      }
      for (const JsonValue& item : cmds->AsArray()) {
        if (!item.IsObject()) {
          return SetErr(Verdict::kMalformedInput, error, "invalid_command",
                        "command entry must be an object");
        }
        constexpr std::array<std::string_view, 4> kCmdKeys = {"id", "title", "capability",
                                                              "params_schema"};
        if (!CheckAllowedObjectKeys(item.AsObject(), kCmdKeys, error)) {
          return Verdict::kMalformedInput;
        }
        PluginCommandContribution cmd;
        const JsonValue* cid = item.Find("id");
        const JsonValue* ctitle = item.Find("title");
        const JsonValue* ccap = item.Find("capability");
        if (cid == nullptr || !cid->IsString() || !IsValidCommandId(cid->AsString()) ||
            ctitle == nullptr || !ctitle->IsString() ||
            !IsValidPrintableString(ctitle->AsString(), 128U) || ccap == nullptr ||
            !ccap->IsString()) {
          return SetErr(Verdict::kMalformedInput, error, "invalid_command",
                        "command requires valid id, title, and capability");
        }
        PluginCapability parsed_cap{};
        if (!ParsePluginCapability(ccap->AsString(), parsed_cap) ||
            (out.capability_mask & static_cast<std::uint32_t>(parsed_cap)) == 0U) {
          return SetErr(Verdict::kMalformedInput, error, "undeclared_command_capability",
                        "command '" + cid->AsString() + "' requires undeclared capability '" +
                            ccap->AsString() + "'");
        }
        if (!cmd_ids.insert(cid->AsString()).second) {
          return SetErr(Verdict::kMalformedInput, error, "duplicate_command_id",
                        "duplicate command id in manifest: " + cid->AsString());
        }
        cmd.id = cid->AsString();
        cmd.title = ctitle->AsString();
        cmd.capability = ccap->AsString();
        if (const JsonValue* ps = item.Find("params_schema"); ps != nullptr) {
          if (!ps->IsObject()) {
            return SetErr(Verdict::kMalformedInput, error, "invalid_params_schema",
                          "command params_schema must be a JSON object");
          }
          cmd.params_schema_json = SerializeJsonValue(*ps);
        } else {
          cmd.params_schema_json = "{}";
        }
        out.commands.push_back(std::move(cmd));
      }
    }

    if (const JsonValue* menus = ui_v->Find("menus"); menus != nullptr) {
      if (!menus->IsArray() || menus->AsArray().size() > kMaxUiEntries) {
        return SetErr(Verdict::kMalformedInput, error, "invalid_menus",
                      "ui.menus must be an array of at most 64 entries");
      }
      if (!menus->AsArray().empty() &&
          (out.capability_mask & static_cast<std::uint32_t>(PluginCapability::kUiContribute)) ==
              0U) {
        return SetErr(Verdict::kMalformedInput, error, "missing_ui_capability",
                      "ui.menus requires 'ui_contribute' capability");
      }
      for (const JsonValue& item : menus->AsArray()) {
        if (!item.IsObject()) {
          return SetErr(Verdict::kMalformedInput, error, "invalid_menu",
                        "menu entry must be an object");
        }
        constexpr std::array<std::string_view, 4> kMenuKeys = {"path", "command", "shortcut",
                                                               "context"};
        if (!CheckAllowedObjectKeys(item.AsObject(), kMenuKeys, error)) {
          return Verdict::kMalformedInput;
        }
        const JsonValue* mp = item.Find("path");
        const JsonValue* mc = item.Find("command");
        const JsonValue* mctx = item.Find("context");
        if (mp == nullptr || !mp->IsString() || !IsSafeMenuPath(mp->AsString()) || mc == nullptr ||
            !mc->IsString() || !cmd_ids.contains(mc->AsString()) || mctx == nullptr ||
            !mctx->IsString() || !ContainsStr(kAllowedMenuContexts, mctx->AsString())) {
          return SetErr(Verdict::kMalformedInput, error, "invalid_menu",
                        "menu requires safe path starting with 'Plugins/', declared command, and "
                        "valid context");
        }
        PluginMenuContribution menu;
        menu.path = mp->AsString();
        menu.command = mc->AsString();
        menu.context = mctx->AsString();
        if (const JsonValue* ms = item.Find("shortcut"); ms != nullptr) {
          if (!ms->IsString() || !IsValidPrintableString(ms->AsString(), 64U)) {
            return SetErr(Verdict::kMalformedInput, error, "invalid_shortcut",
                          "menu shortcut must be printable <= 64 bytes");
          }
          menu.shortcut = ms->AsString();
        }
        out.menus.push_back(std::move(menu));
      }
    }

    if (const JsonValue* panels = ui_v->Find("panels"); panels != nullptr) {
      if (!panels->IsArray() || panels->AsArray().size() > kMaxUiEntries) {
        return SetErr(Verdict::kMalformedInput, error, "invalid_panels",
                      "ui.panels must be an array of at most 64 entries");
      }
      if (!panels->AsArray().empty() &&
          (out.capability_mask & static_cast<std::uint32_t>(PluginCapability::kUiContribute)) ==
              0U) {
        return SetErr(Verdict::kMalformedInput, error, "missing_ui_capability",
                      "ui.panels requires 'ui_contribute' capability");
      }
      std::unordered_set<std::string> panel_ids;
      for (const JsonValue& item : panels->AsArray()) {
        if (!item.IsObject()) {
          return SetErr(Verdict::kMalformedInput, error, "invalid_panel",
                        "panel entry must be an object");
        }
        constexpr std::array<std::string_view, 4> kPanelKeys = {"id", "title", "default_region",
                                                                "view_type"};
        if (!CheckAllowedObjectKeys(item.AsObject(), kPanelKeys, error)) {
          return Verdict::kMalformedInput;
        }
        const JsonValue* pid = item.Find("id");
        const JsonValue* pt = item.Find("title");
        const JsonValue* pr = item.Find("default_region");
        const JsonValue* pv = item.Find("view_type");
        if (pid == nullptr || !pid->IsString() || !IsValidCommandId(pid->AsString()) ||
            pt == nullptr || !pt->IsString() || !IsValidPrintableString(pt->AsString(), 128U) ||
            pr == nullptr || !pr->IsString() ||
            !ContainsStr(kAllowedPanelRegions, pr->AsString()) || pv == nullptr ||
            !pv->IsString() || !ContainsStr(kAllowedViewTypes, pv->AsString())) {
          return SetErr(
              Verdict::kMalformedInput, error, "invalid_panel",
              "panel requires valid id, title, default_region, and declarative view_type");
        }
        if (!panel_ids.insert(pid->AsString()).second) {
          return SetErr(Verdict::kMalformedInput, error, "duplicate_panel_id",
                        "duplicate panel id in manifest: " + pid->AsString());
        }
        out.panels.push_back(PluginPanelContribution{pid->AsString(), pt->AsString(),
                                                     pr->AsString(), pv->AsString()});
      }
    }

    if (const JsonValue* decs = ui_v->Find("decoders"); decs != nullptr) {
      if (!decs->IsArray() || decs->AsArray().size() > kMaxUiEntries) {
        return SetErr(Verdict::kMalformedInput, error, "invalid_decoders",
                      "ui.decoders must be an array of at most 64 entries");
      }
      if (!decs->AsArray().empty() &&
          (out.capability_mask & static_cast<std::uint32_t>(PluginCapability::kDecodePayload)) ==
              0U) {
        return SetErr(Verdict::kMalformedInput, error, "missing_decode_capability",
                      "ui.decoders requires 'decode_payload' capability");
      }
      std::unordered_set<std::string> decoder_ids;
      for (const JsonValue& item : decs->AsArray()) {
        if (!item.IsObject()) {
          return SetErr(Verdict::kMalformedInput, error, "invalid_decoder",
                        "decoder entry must be an object");
        }
        constexpr std::array<std::string_view, 3> kDecKeys = {"id", "content_types",
                                                              "magic_prefixes_hex"};
        if (!CheckAllowedObjectKeys(item.AsObject(), kDecKeys, error)) {
          return Verdict::kMalformedInput;
        }
        const JsonValue* did = item.Find("id");
        if (did == nullptr || !did->IsString() || !IsValidCommandId(did->AsString())) {
          return SetErr(Verdict::kMalformedInput, error, "invalid_decoder",
                        "decoder requires valid id");
        }
        if (!decoder_ids.insert(did->AsString()).second) {
          return SetErr(Verdict::kMalformedInput, error, "duplicate_decoder_id",
                        "duplicate decoder id in manifest: " + did->AsString());
        }
        PluginDecoderContribution dec;
        dec.id = did->AsString();
        if (const JsonValue* cts = item.Find("content_types"); cts != nullptr) {
          if (!cts->IsArray()) {
            return SetErr(Verdict::kMalformedInput, error, "invalid_decoder",
                          "content_types must be an array");
          }
          for (const JsonValue& ct : cts->AsArray()) {
            if (!ct.IsString() || !IsValidPrintableString(ct.AsString(), 128U)) {
              return SetErr(Verdict::kMalformedInput, error, "invalid_decoder",
                            "invalid content_type");
            }
            dec.content_types.push_back(ct.AsString());
          }
        }
        if (const JsonValue* mp = item.Find("magic_prefixes_hex"); mp != nullptr) {
          if (!mp->IsArray()) {
            return SetErr(Verdict::kMalformedInput, error, "invalid_decoder",
                          "magic_prefixes_hex must be an array");
          }
          for (const JsonValue& h : mp->AsArray()) {
            if (!h.IsString() || h.AsString().empty() || (h.AsString().size() % 2U) != 0U ||
                h.AsString().size() > 64U || !IsLowerOrUpperHex(h.AsString())) {
              return SetErr(Verdict::kMalformedInput, error, "invalid_decoder",
                            "magic_prefixes_hex entries must be even-length hex <= 64 chars");
            }
            dec.magic_prefixes_hex.push_back(ToLowerAscii(h.AsString()));
          }
        }
        out.decoders.push_back(std::move(dec));
      }
    }
  }

  out.plugin_dir = std::filesystem::canonical(plugin_dir, ec);
  if (ec) {
    return SetErr(Verdict::kMalformedInput, error, "invalid_plugin_dir",
                  "failed to canonicalize plugin dir");
  }
  return VerifyEntrypointAndChecksum(out.plugin_dir, out.entrypoint, out.checksum_sha256,
                                     out.entrypoint_path, error);
}

Verdict LoadPluginConfigFile(const std::filesystem::path& config_path, PluginConfig& out,
                             Diagnostic& error) {
  out = PluginConfig{};
  std::vector<std::uint8_t> raw;
  const Verdict rv = ReadRegularFileSafe(config_path, 256U * 1024U, raw, error);
  if (rv != Verdict::kClean) {
    return rv;
  }
  Limits lim;
  lim.max_file_bytes = 256U * 1024U;
  lim.max_line_bytes = 256U * 1024U;
  lim.max_string_bytes = 4096U;
  lim.max_object_keys = 128U;
  const JsonParseResult parsed =
      ParseStrictJson(std::string_view(reinterpret_cast<const char*>(raw.data()), raw.size()), lim);
  if (parsed.verdict != Verdict::kClean || !parsed.value.has_value() || !parsed.value->IsObject()) {
    error = parsed.error;
    if (error.code.empty()) {
      SetErr(Verdict::kMalformedInput, error, "invalid_plugin_config",
             "plugin config must be a JSON object");
    }
    return Verdict::kMalformedInput;
  }
  constexpr std::array<std::string_view, 2> kKeys = {"disabled_plugins", "disabled_capabilities"};
  if (!CheckAllowedObjectKeys(parsed.value->AsObject(), kKeys, error)) {
    return Verdict::kMalformedInput;
  }
  if (const JsonValue* dp = parsed.value->Find("disabled_plugins"); dp != nullptr) {
    if (!dp->IsArray()) {
      return SetErr(Verdict::kMalformedInput, error, "invalid_plugin_config",
                    "disabled_plugins must be an array");
    }
    for (const JsonValue& item : dp->AsArray()) {
      if (!item.IsString()) {
        return SetErr(Verdict::kMalformedInput, error, "invalid_plugin_config",
                      "disabled_plugins entries must be strings");
      }
      out.disabled_plugins.push_back(item.AsString());
    }
  }
  if (const JsonValue* dc = parsed.value->Find("disabled_capabilities"); dc != nullptr) {
    if (!dc->IsObject()) {
      return SetErr(Verdict::kMalformedInput, error, "invalid_plugin_config",
                    "disabled_capabilities must be an object");
    }
    for (const auto& [pid, arr_v] : dc->AsObject()) {
      if (!arr_v.IsArray()) {
        return SetErr(Verdict::kMalformedInput, error, "invalid_plugin_config",
                      "disabled_capabilities values must be arrays");
      }
      for (const JsonValue& cv : arr_v.AsArray()) {
        if (!cv.IsString()) {
          return SetErr(Verdict::kMalformedInput, error, "invalid_plugin_config",
                        "capability names must be strings");
        }
        PluginCapability parsed_cap{};
        if (!ParsePluginCapability(cv.AsString(), parsed_cap)) {
          return SetErr(Verdict::kMalformedInput, error, "unknown_capability",
                        "unknown capability in disabled_capabilities: " + cv.AsString());
        }
        out.disabled_capabilities.emplace_back(pid, cv.AsString());
      }
    }
  }
  return Verdict::kClean;
}

std::vector<std::filesystem::path> DefaultPluginSearchDirs(const std::filesystem::path& exe_path) {
  std::vector<std::filesystem::path> dirs;
  std::filesystem::path resolved_exe = exe_path;
  if (resolved_exe.empty() || !resolved_exe.is_absolute()) {
    const std::filesystem::path os_exe = ResolveCurrentExecutablePath();
    if (!os_exe.empty()) {
      resolved_exe = os_exe;
    }
  }
  if (!resolved_exe.empty() && resolved_exe.is_absolute()) {
    const std::filesystem::path exe_dir = resolved_exe.parent_path();
    dirs.push_back(exe_dir / "plugins" / "official");
    dirs.push_back(exe_dir / ".." / "plugins" / "official");
  }
#ifdef _WIN32
  const std::string appdata = GetEnvString("APPDATA");
  if (!appdata.empty()) {
    dirs.push_back(pal::Utf8ToPath(appdata) / "ReplayFold" / "plugins");
  }
  constexpr char kSep = ';';
#else
  const std::string xdg = GetEnvString("XDG_CONFIG_HOME");
  if (!xdg.empty()) {
    dirs.push_back(pal::Utf8ToPath(xdg) / "replayfold" / "plugins");
  } else {
    const std::string home = GetEnvString("HOME");
    if (!home.empty()) {
      dirs.push_back(pal::Utf8ToPath(home) / ".config" / "replayfold" / "plugins");
    }
  }
  constexpr char kSep = ':';
#endif
  const std::string env_dirs = GetEnvString("REPLAYFOLD_PLUGIN_PATH");
  std::size_t start = 0U;
  while (start <= env_dirs.size()) {
    const std::size_t sep = env_dirs.find(kSep, start);
    const std::string_view part = (sep == std::string_view::npos)
                                      ? std::string_view(env_dirs).substr(start)
                                      : std::string_view(env_dirs).substr(start, sep - start);
    if (!part.empty()) {
      dirs.push_back(pal::Utf8ToPath(part));
    }
    if (sep == std::string_view::npos) {
      break;
    }
    start = sep + 1U;
  }
  return dirs;
}

PluginDiscoveryResult DiscoverPlugins(std::span<const std::filesystem::path> search_dirs,
                                      const PluginConfig& config) {
  PluginDiscoveryResult out;
  std::unordered_set<std::string> disabled_ids(config.disabled_plugins.begin(),
                                               config.disabled_plugins.end());
  std::unordered_map<std::string, std::uint32_t> disabled_caps_map;
  for (const auto& [pid, cname] : config.disabled_capabilities) {
    PluginCapability cap{};
    if (ParsePluginCapability(cname, cap)) {
      disabled_caps_map[pid] |= static_cast<std::uint32_t>(cap);
    }
  }

  std::unordered_set<std::string> seen_plugin_ids;
  std::unordered_set<std::string> seen_command_ids;
  std::unordered_set<std::string> seen_menu_paths;
  std::set<std::filesystem::path> seen_dirs;

  for (const std::filesystem::path& root : search_dirs) {
    std::error_code ec;
    if (!std::filesystem::exists(root, ec) || ec) {
      continue;
    }
    Diagnostic err;
    if (IsReparseOrSymlink(root, err)) {
      out.errors.push_back(err);
      continue;
    }
    const std::filesystem::path root_canon = std::filesystem::canonical(root, ec);
    if (ec || !std::filesystem::is_directory(root_canon, ec)) {
      continue;
    }
    if (!seen_dirs.insert(root_canon).second) {
      continue;
    }
    std::vector<std::filesystem::path> subdirs;
    for (const auto& entry : std::filesystem::directory_iterator(root_canon, ec)) {
      if (ec) {
        break;
      }
      Diagnostic sub_err;
      if (IsReparseOrSymlink(entry.path(), sub_err)) {
        out.errors.push_back(sub_err);
        continue;
      }
      if (!entry.exists(ec) || ec) {
        continue;
      }
      if (entry.is_directory(ec) && !ec) {
        std::error_code mf_ec;
        if (std::filesystem::exists(entry.path() / "plugin.json", mf_ec) && !mf_ec) {
          subdirs.push_back(entry.path());
        }
      }
    }
    std::sort(subdirs.begin(), subdirs.end());
    for (const std::filesystem::path& pd : subdirs) {
      PluginManifest m;
      Diagnostic merr;
      if (ValidatePluginDirectory(pd, m, merr) != Verdict::kClean) {
        out.errors.push_back(merr);
        continue;
      }
      if (!seen_plugin_ids.insert(m.id).second) {
        Diagnostic dup;
        SetErr(Verdict::kMalformedInput, dup, "duplicate_plugin_id",
               "duplicate plugin id rejected: " + m.id + " (" + pal::PathToUtf8Safe(pd) + ")");
        out.errors.push_back(dup);
        continue;
      }
      LoadedPluginRecord rec;
      rec.manifest = std::move(m);
      rec.effective_capability_mask = rec.manifest.capability_mask;
      if (auto dit = disabled_caps_map.find(rec.manifest.id); dit != disabled_caps_map.end()) {
        rec.effective_capability_mask &= ~dit->second;
      }
      if (disabled_ids.contains(rec.manifest.id)) {
        rec.enabled = false;
        rec.disabled_reason = "disabled_by_config";
      } else {
        for (const auto& cmd : rec.manifest.commands) {
          if (seen_command_ids.contains(cmd.id)) {
            rec.enabled = false;
            rec.disabled_reason = "command_conflict";
            Diagnostic c_err;
            SetErr(Verdict::kMalformedInput, c_err, "command_conflict",
                   "plugin '" + rec.manifest.id + "' conflicts on command '" + cmd.id + "'");
            out.errors.push_back(c_err);
            break;
          }
        }
        if (rec.enabled) {
          for (const auto& menu : rec.manifest.menus) {
            if (seen_menu_paths.contains(menu.path)) {
              rec.enabled = false;
              rec.disabled_reason = "menu_conflict";
              Diagnostic m_err;
              SetErr(Verdict::kMalformedInput, m_err, "menu_conflict",
                     "plugin '" + rec.manifest.id + "' conflicts on menu '" + menu.path + "'");
              out.errors.push_back(m_err);
              break;
            }
          }
        }
        if (rec.enabled) {
          for (const auto& cmd : rec.manifest.commands) {
            seen_command_ids.insert(cmd.id);
          }
          for (const auto& menu : rec.manifest.menus) {
            seen_menu_paths.insert(menu.path);
          }
        }
      }
      out.plugins.push_back(std::move(rec));
    }
  }

  std::sort(out.plugins.begin(), out.plugins.end(),
            [](const LoadedPluginRecord& a, const LoadedPluginRecord& b) {
              return a.manifest.id < b.manifest.id;
            });
  return out;
}

PluginRunResult RunPluginCommand(const LoadedPluginRecord& plugin, std::string_view command_id,
                                 std::string_view args_json, const PluginRunOptions& options) {
  PluginRunResult res;
  if (!plugin.enabled) {
    res.verdict = Verdict::kMalformedInput;
    SetErr(res.verdict, res.error, "plugin_disabled",
           "plugin '" + plugin.manifest.id + "' is disabled: " + plugin.disabled_reason);
    return res;
  }
  const PluginCommandContribution* cmd_def = nullptr;
  for (const auto& c : plugin.manifest.commands) {
    if (c.id == command_id) {
      cmd_def = &c;
      break;
    }
  }
  if (cmd_def == nullptr) {
    res.verdict = Verdict::kMalformedInput;
    SetErr(res.verdict, res.error, "command_not_found",
           "plugin '" + plugin.manifest.id + "' has no command '" + std::string(command_id) + "'");
    return res;
  }
  PluginCapability req_cap{};
  if (!ParsePluginCapability(cmd_def->capability, req_cap) ||
      (plugin.effective_capability_mask & static_cast<std::uint32_t>(req_cap)) == 0U) {
    res.verdict = Verdict::kMalformedInput;
    SetErr(res.verdict, res.error, "permission_denied",
           "command '" + std::string(command_id) + "' requires disabled/undeclared capability '" +
               cmd_def->capability + "'");
    return res;
  }
  if (req_cap == PluginCapability::kRunExternalTool && !options.allow_exec) {
    res.verdict = Verdict::kMalformedInput;
    SetErr(res.verdict, res.error, "permission_denied",
           "capability 'run_external_tool' requires explicit --allow-exec");
    return res;
  }
  if (args_json.size() > kMaxJsonArgsBytes) {
    res.verdict = Verdict::kResourceExhaustion;
    SetErr(res.verdict, res.error, "args_too_large", "plugin args JSON exceeds 256 KiB");
    return res;
  }
  Limits alim;
  alim.max_file_bytes = kMaxJsonArgsBytes;
  alim.max_line_bytes = kMaxJsonArgsBytes;
  alim.max_string_bytes = kMaxJsonArgsBytes;
  alim.max_object_keys = 128U;
  const JsonParseResult parsed_args = ParseStrictJson(args_json, alim);
  if (parsed_args.verdict != Verdict::kClean || !parsed_args.value.has_value() ||
      !parsed_args.value->IsObject()) {
    res.verdict = Verdict::kMalformedInput;
    const std::string detail =
        parsed_args.error.message.empty()
            ? "plugin command args must be a strict JSON object"
            : ("plugin command args must be a strict JSON object: " + parsed_args.error.message);
    SetErr(res.verdict, res.error, "invalid_args_json", detail);
    return res;
  }
  // Re-verify and pin entrypoint right before loading/spawning (TOCTOU defense).
  PinnedEntrypoint pin;
  Diagnostic chk_err;
  if (VerifyAndPinEntrypoint(plugin.manifest.plugin_dir, plugin.manifest.entrypoint,
                             plugin.manifest.checksum_sha256, true, pin,
                             chk_err) != Verdict::kClean) {
    res.verdict = Verdict::kMalformedInput;
    res.error = chk_err;
    return res;
  }

  const std::string canonical_args = SerializeJsonValue(*parsed_args.value);
  if (plugin.manifest.runtime == PluginRuntime::kNativeCAbi) {
    return ExecuteNativePlugin(plugin, pin.path, command_id, canonical_args, options);
  }
  return ExecuteJsonRpcProcess(plugin, pin.path, command_id, canonical_args, options);
}

std::string SerializePluginRecordJson(const LoadedPluginRecord& record) {
  const auto& m = record.manifest;
  std::string out;
  out.reserve(512U);
  out += "{\"id\":\"" + JsonEscapeString(m.id) + "\",\"name\":\"" + JsonEscapeString(m.name) +
         "\",\"version\":\"" + JsonEscapeString(m.version) +
         "\",\"api_version\":" + Uint64ToDecimal(m.api_version) + ",\"runtime\":\"" +
         std::string(ToString(m.runtime)) + "\",\"entrypoint\":\"" +
         JsonEscapeString(m.entrypoint) + "\",\"description\":\"" +
         JsonEscapeString(m.description) + "\",\"checksum_sha256\":\"" +
         JsonEscapeString(m.checksum_sha256) +
         "\",\"enabled\":" + (record.enabled ? "true" : "false") + ",\"disabled_reason\":\"" +
         JsonEscapeString(record.disabled_reason) + "\",\"capabilities\":[";
  for (std::size_t i = 0U; i < m.capabilities.size(); ++i) {
    if (i > 0U)
      out.push_back(',');
    out += "\"" + JsonEscapeString(m.capabilities[i]) + "\"";
  }
  out += "],\"effective_capabilities\":" +
         BuildCapabilitiesJsonArray(record.effective_capability_mask) + ",\"ui\":{\"menus\":[";
  for (std::size_t i = 0U; i < m.menus.size(); ++i) {
    if (i > 0U)
      out.push_back(',');
    const auto& mu = m.menus[i];
    out += "{\"path\":\"" + JsonEscapeString(mu.path) + "\",\"command\":\"" +
           JsonEscapeString(mu.command) + "\",\"shortcut\":\"" + JsonEscapeString(mu.shortcut) +
           "\",\"context\":\"" + JsonEscapeString(mu.context) + "\"}";
  }
  out += "],\"commands\":[";
  for (std::size_t i = 0U; i < m.commands.size(); ++i) {
    if (i > 0U)
      out.push_back(',');
    const auto& c = m.commands[i];
    out += "{\"id\":\"" + JsonEscapeString(c.id) + "\",\"title\":\"" + JsonEscapeString(c.title) +
           "\",\"capability\":\"" + JsonEscapeString(c.capability) +
           "\",\"params_schema\":" + (c.params_schema_json.empty() ? "{}" : c.params_schema_json) +
           "}";
  }
  out += "],\"panels\":[";
  for (std::size_t i = 0U; i < m.panels.size(); ++i) {
    if (i > 0U)
      out.push_back(',');
    const auto& p = m.panels[i];
    out += "{\"id\":\"" + JsonEscapeString(p.id) + "\",\"title\":\"" + JsonEscapeString(p.title) +
           "\",\"default_region\":\"" + JsonEscapeString(p.default_region) + "\",\"view_type\":\"" +
           JsonEscapeString(p.view_type) + "\"}";
  }
  out += "],\"decoders\":[";
  for (std::size_t i = 0U; i < m.decoders.size(); ++i) {
    if (i > 0U)
      out.push_back(',');
    const auto& d = m.decoders[i];
    out += "{\"id\":\"" + JsonEscapeString(d.id) + "\",\"content_types\":[";
    for (std::size_t j = 0U; j < d.content_types.size(); ++j) {
      if (j > 0U)
        out.push_back(',');
      out += "\"" + JsonEscapeString(d.content_types[j]) + "\"";
    }
    out += "],\"magic_prefixes_hex\":[";
    for (std::size_t j = 0U; j < d.magic_prefixes_hex.size(); ++j) {
      if (j > 0U)
        out.push_back(',');
      out += "\"" + JsonEscapeString(d.magic_prefixes_hex[j]) + "\"";
    }
    out += "]}";
  }
  out += "]}}";
  return out;
}

std::string SerializePluginListJson(const PluginDiscoveryResult& discovery) {
  std::string out = "{\"plugins\":[";
  for (std::size_t i = 0U; i < discovery.plugins.size(); ++i) {
    if (i > 0U) {
      out.push_back(',');
    }
    out += SerializePluginRecordJson(discovery.plugins[i]);
  }
  out += "],\"errors\":[";
  for (std::size_t i = 0U; i < discovery.errors.size(); ++i) {
    if (i > 0U) {
      out.push_back(',');
    }
    out += DiagnosticToJson(discovery.errors[i]);
  }
  out += "]}";
  return out;
}

}  // namespace replayfold
