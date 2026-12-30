#include "safe_io.hpp"
#include "pal.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>

#if !RF_PAL_WINDOWS
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace replayfold {
namespace {

std::atomic<std::uint64_t> g_tmp_counter{0ULL};

using pal::PathToUtf8Safe;

Verdict SetIoErr(Verdict v, Diagnostic& error, std::string code, std::string msg) {
  error.code = std::move(code);
  error.message = std::move(msg);
  error.line = 0U;
  error.col = 0U;
  error.event_id = 0ULL;
  return v;
}

std::filesystem::path NormalizeAppleRootSystemSymlink(const std::filesystem::path& input) {
#ifdef __APPLE__
  if (!input.is_absolute()) {
    return input;
  }
  const std::string& raw = input.native();
  struct RootAlias {
    const char* link_path;
    std::size_t link_len;
    std::string_view expected_target;
    const char* canonical_prefix;
  };
  static constexpr RootAlias kAliases[] = {
      {"/var", 4U, "private/var", "/private/var"},
      {"/tmp", 4U, "private/tmp", "/private/tmp"},
  };
  for (const auto& alias : kAliases) {
    const bool exact = (raw.size() == alias.link_len &&
                        raw.compare(0U, alias.link_len, alias.link_path, alias.link_len) == 0);
    const bool under = raw.size() > alias.link_len &&
                       raw.compare(0U, alias.link_len, alias.link_path, alias.link_len) == 0 &&
                       raw[alias.link_len] == '/';
    if (!exact && !under) {
      continue;
    }
    struct stat st = {};
    if (::lstat(alias.link_path, &st) != 0 || !S_ISLNK(st.st_mode) || st.st_uid != 0U) {
      return input;
    }
    char target_buf[256] = {};
    const ssize_t n = ::readlink(alias.link_path, target_buf, sizeof(target_buf) - 1U);
    if (n <= 0) {
      return input;
    }
    const std::string_view actual_target(target_buf, static_cast<std::size_t>(n));
    if (actual_target != alias.expected_target && actual_target != alias.canonical_prefix) {
      return input;
    }
    struct stat canon_st = {};
    if (::lstat(alias.canonical_prefix, &canon_st) != 0 || !S_ISDIR(canon_st.st_mode) ||
        canon_st.st_uid != 0U) {
      return input;
    }
    std::string out(alias.canonical_prefix);
    if (under) {
      out.append(raw, alias.link_len, raw.size() - alias.link_len);
    }
    return std::filesystem::path(out);
  }
  return input;
#else
  return input;
#endif
}

std::filesystem::path MakeTempSiblingPath(const std::filesystem::path& target,
                                          std::uint64_t attempt) {
  const std::uint64_t seq = g_tmp_counter.fetch_add(1ULL, std::memory_order_relaxed);
  const std::uint64_t pid = pal::CurrentProcessId();
  std::filesystem::path tmp = target;
  tmp +=
      ".rf_tmp_" + std::to_string(pid) + "_" + std::to_string(seq) + "_" + std::to_string(attempt);
  return tmp;
}

#ifndef _WIN32
void BestEffortFsyncParentDir(const std::filesystem::path& file_path) {
  std::filesystem::path parent = file_path.parent_path();
  if (parent.empty()) {
    parent = ".";
  }
  int dir_flags = O_RDONLY;
#ifdef O_DIRECTORY
  dir_flags |= O_DIRECTORY;
#endif
#ifdef O_CLOEXEC
  dir_flags |= O_CLOEXEC;
#endif
  const int dfd = ::open(parent.c_str(), dir_flags);
  if (dfd >= 0) {
    (void)::fsync(dfd);
    while (::close(dfd) < 0 && errno == EINTR) {
    }
  }
}
#endif

}  // namespace

Verdict ReadRegularFileSafe(const std::filesystem::path& raw_path, std::uint64_t max_bytes,
                            std::vector<std::uint8_t>& out_bytes, Diagnostic& error) {
  out_bytes.clear();
  const std::filesystem::path path = NormalizeAppleRootSystemSymlink(raw_path);
#ifdef _WIN32
  // FILE_FLAG_BACKUP_SEMANTICS allows opening directories/junctions so we can
  // classify them deterministically via handle attributes rather than failing
  // with ERROR_ACCESS_DENIED.
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    const DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) {
      return SetIoErr(Verdict::kMalformedInput, error, "file_not_found",
                      "file not found: " + PathToUtf8Safe(path));
    }
    return SetIoErr(Verdict::kInternalError, error, "file_open_failed",
                    "failed to open file: " + PathToUtf8Safe(path));
  }
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(h, &info)) {
    CloseHandle(h);
    return SetIoErr(Verdict::kInternalError, error, "file_stat_failed",
                    "failed to inspect file handle: " + PathToUtf8Safe(path));
  }
  if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
    CloseHandle(h);
    return SetIoErr(Verdict::kMalformedInput, error, "reparse_point_rejected",
                    "refusing to read Windows reparse point: " + PathToUtf8Safe(path));
  }
  if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) {
    CloseHandle(h);
    return SetIoErr(Verdict::kMalformedInput, error, "not_regular_file",
                    "path is a directory: " + PathToUtf8Safe(path));
  }
  if (GetFileType(h) != FILE_TYPE_DISK) {
    CloseHandle(h);
    return SetIoErr(Verdict::kMalformedInput, error, "not_regular_file",
                    "path is not a regular disk file: " + PathToUtf8Safe(path));
  }
  LARGE_INTEGER sz{};
  if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0) {
    CloseHandle(h);
    return SetIoErr(Verdict::kInternalError, error, "file_stat_failed",
                    "failed to query file size: " + PathToUtf8Safe(path));
  }
  const std::uint64_t fsize = static_cast<std::uint64_t>(sz.QuadPart);
  if (fsize > max_bytes ||
      fsize > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
    CloseHandle(h);
    return SetIoErr(Verdict::kResourceExhaustion, error, "file_too_large",
                    "file exceeds size limit: " + PathToUtf8Safe(path));
  }
  out_bytes.resize(static_cast<std::size_t>(fsize));
  std::size_t off = 0U;
  while (off < out_bytes.size()) {
    const DWORD want = static_cast<DWORD>(std::min<std::size_t>(
        out_bytes.size() - off, static_cast<std::size_t>(std::numeric_limits<DWORD>::max())));
    DWORD got = 0U;
    if (!ReadFile(h, out_bytes.data() + off, want, &got, nullptr) || got == 0U) {
      CloseHandle(h);
      out_bytes.clear();
      return SetIoErr(Verdict::kInternalError, error, "file_read_failed",
                      "short or failed read on file: " + PathToUtf8Safe(path));
    }
    off += static_cast<std::size_t>(got);
  }
  CloseHandle(h);
  return Verdict::kClean;
#else
  // O_NONBLOCK prevents blocking indefinitely on a FIFO before fstat verifies S_ISREG.
  int flags = O_RDONLY | O_NONBLOCK;
#ifdef O_NOFOLLOW
  flags |= O_NOFOLLOW;
#endif
#ifdef O_CLOEXEC
  flags |= O_CLOEXEC;
#endif
  const int fd = ::open(path.c_str(), flags);
  if (fd < 0) {
    if (errno == ENOENT || errno == ENOTDIR) {
      return SetIoErr(Verdict::kMalformedInput, error, "file_not_found",
                      "file not found: " + PathToUtf8Safe(path));
    }
    if (errno == ELOOP) {
      return SetIoErr(Verdict::kMalformedInput, error, "symlink_rejected",
                      "refusing to read symlink: " + PathToUtf8Safe(path));
    }
    return SetIoErr(Verdict::kInternalError, error, "file_open_failed",
                    "failed to open file: " + PathToUtf8Safe(path));
  }
  struct stat st = {};
  if (::fstat(fd, &st) != 0) {
    while (::close(fd) < 0 && errno == EINTR) {
    }
    return SetIoErr(Verdict::kInternalError, error, "file_stat_failed",
                    "failed to fstat file: " + PathToUtf8Safe(path));
  }
  if (!S_ISREG(st.st_mode)) {
    while (::close(fd) < 0 && errno == EINTR) {
    }
    return SetIoErr(Verdict::kMalformedInput, error, "not_regular_file",
                    "path is not a regular file: " + PathToUtf8Safe(path));
  }
  if (st.st_size < 0 || static_cast<std::uint64_t>(st.st_size) > max_bytes ||
      static_cast<std::uint64_t>(st.st_size) >
          static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
    while (::close(fd) < 0 && errno == EINTR) {
    }
    return SetIoErr(Verdict::kResourceExhaustion, error, "file_too_large",
                    "file exceeds size limit: " + PathToUtf8Safe(path));
  }
  out_bytes.resize(static_cast<std::size_t>(st.st_size));
  std::size_t off = 0U;
  while (off < out_bytes.size()) {
    const ssize_t n = ::read(fd, out_bytes.data() + off, out_bytes.size() - off);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      while (::close(fd) < 0 && errno == EINTR) {
      }
      out_bytes.clear();
      return SetIoErr(Verdict::kInternalError, error, "file_read_failed",
                      "short or failed read on file: " + PathToUtf8Safe(path));
    }
    off += static_cast<std::size_t>(n);
  }
  while (::close(fd) < 0 && errno == EINTR) {
  }
  return Verdict::kClean;
#endif
}

Verdict WriteBytesFileSafe(const std::filesystem::path& raw_path,
                           std::span<const std::uint8_t> bytes, bool force_overwrite,
                           Diagnostic& error) {
  const std::filesystem::path path = NormalizeAppleRootSystemSymlink(raw_path);
  constexpr std::uint64_t kMaxTempAttempts = 16ULL;
#ifdef _WIN32
  const DWORD existing_attrs = GetFileAttributesW(path.c_str());
  if (existing_attrs != INVALID_FILE_ATTRIBUTES) {
    if ((existing_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
      return SetIoErr(Verdict::kMalformedInput, error, "reparse_point_rejected",
                      "refusing to write to Windows reparse point: " + PathToUtf8Safe(path));
    }
    if ((existing_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0U) {
      return SetIoErr(Verdict::kMalformedInput, error, "not_regular_file",
                      "output path is a directory: " + PathToUtf8Safe(path));
    }
    if (!force_overwrite) {
      return SetIoErr(Verdict::kMalformedInput, error, "output_exists",
                      "output file already exists: " + PathToUtf8Safe(path));
    }
  }
  std::filesystem::path tmp;
  HANDLE h = INVALID_HANDLE_VALUE;
  for (std::uint64_t attempt = 0ULL; attempt < kMaxTempAttempts; ++attempt) {
    tmp = MakeTempSiblingPath(path, attempt);
    h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
      break;
    }
    const DWORD e = GetLastError();
    if (e != ERROR_FILE_EXISTS && e != ERROR_ALREADY_EXISTS) {
      break;
    }
  }
  if (h == INVALID_HANDLE_VALUE) {
    return SetIoErr(Verdict::kInternalError, error, "file_open_failed",
                    "failed to create temporary output file");
  }
  std::size_t off = 0U;
  while (off < bytes.size()) {
    const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(
        bytes.size() - off, static_cast<std::size_t>(std::numeric_limits<DWORD>::max())));
    DWORD written = 0U;
    if (!WriteFile(h, bytes.data() + off, chunk, &written, nullptr) || written == 0U) {
      CloseHandle(h);
      DeleteFileW(tmp.c_str());
      return SetIoErr(Verdict::kInternalError, error, "file_write_failed",
                      "failed writing temporary output file");
    }
    off += static_cast<std::size_t>(written);
  }
  if (!FlushFileBuffers(h) || !CloseHandle(h)) {
    DeleteFileW(tmp.c_str());
    return SetIoErr(Verdict::kInternalError, error, "file_write_failed",
                    "failed flushing or closing temporary output file");
  }
  // Re-check destination reparse point right before move when overwriting.
  if (force_overwrite) {
    const DWORD post_attrs = GetFileAttributesW(path.c_str());
    if (post_attrs != INVALID_FILE_ATTRIBUTES &&
        (post_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
      DeleteFileW(tmp.c_str());
      return SetIoErr(Verdict::kMalformedInput, error, "reparse_point_rejected",
                      "refusing to replace Windows reparse point: " + PathToUtf8Safe(path));
    }
  }
  const DWORD move_flags =
      MOVEFILE_WRITE_THROUGH | (force_overwrite ? MOVEFILE_REPLACE_EXISTING : 0U);
  if (!MoveFileExW(tmp.c_str(), path.c_str(), move_flags)) {
    const DWORD e = GetLastError();
    DeleteFileW(tmp.c_str());
    if (!force_overwrite && (e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS)) {
      return SetIoErr(Verdict::kMalformedInput, error, "output_exists",
                      "output file already exists: " + PathToUtf8Safe(path));
    }
    return SetIoErr(Verdict::kInternalError, error, "file_rename_failed",
                    "failed committing output file: " + PathToUtf8Safe(path));
  }
  return Verdict::kClean;
#else
  struct stat lst = {};
  if (::lstat(path.c_str(), &lst) == 0) {
    if (S_ISLNK(lst.st_mode)) {
      return SetIoErr(Verdict::kMalformedInput, error, "symlink_rejected",
                      "refusing to write to symlink: " + PathToUtf8Safe(path));
    }
    if (S_ISDIR(lst.st_mode)) {
      return SetIoErr(Verdict::kMalformedInput, error, "not_regular_file",
                      "output path is a directory: " + PathToUtf8Safe(path));
    }
    if (!force_overwrite) {
      return SetIoErr(Verdict::kMalformedInput, error, "output_exists",
                      "output file already exists: " + PathToUtf8Safe(path));
    }
  }
  std::filesystem::path tmp;
  int fd = -1;
  int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_NOFOLLOW
  flags |= O_NOFOLLOW;
#endif
#ifdef O_CLOEXEC
  flags |= O_CLOEXEC;
#endif
  for (std::uint64_t attempt = 0ULL; attempt < kMaxTempAttempts; ++attempt) {
    tmp = MakeTempSiblingPath(path, attempt);
    fd = ::open(tmp.c_str(), flags, 0644);
    if (fd >= 0) {
      break;
    }
    if (errno == ELOOP) {
      return SetIoErr(Verdict::kMalformedInput, error, "symlink_rejected",
                      "refusing to follow symlink for temp file");
    }
    if (errno != EEXIST) {
      break;
    }
  }
  if (fd < 0) {
    return SetIoErr(Verdict::kInternalError, error, "file_open_failed",
                    "failed to create temporary output file");
  }
  std::size_t off = 0U;
  while (off < bytes.size()) {
    const ssize_t n = ::write(fd, bytes.data() + off, bytes.size() - off);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      while (::close(fd) < 0 && errno == EINTR) {
      }
      ::unlink(tmp.c_str());
      return SetIoErr(Verdict::kInternalError, error, "file_write_failed",
                      "failed writing temporary output file");
    }
    off += static_cast<std::size_t>(n);
  }
  if (::fsync(fd) != 0) {
    while (::close(fd) < 0 && errno == EINTR) {
    }
    ::unlink(tmp.c_str());
    return SetIoErr(Verdict::kInternalError, error, "file_write_failed",
                    "failed syncing temporary output file");
  }
  if (::close(fd) != 0) {
    ::unlink(tmp.c_str());
    return SetIoErr(Verdict::kInternalError, error, "file_write_failed",
                    "failed closing temporary output file");
  }
  if (!force_overwrite) {
    if (::link(tmp.c_str(), path.c_str()) != 0) {
      const int e = errno;
      ::unlink(tmp.c_str());
      if (e == EEXIST) {
        return SetIoErr(Verdict::kMalformedInput, error, "output_exists",
                        "output file already exists: " + PathToUtf8Safe(path));
      }
      return SetIoErr(Verdict::kInternalError, error, "file_rename_failed",
                      "failed linking output file");
    }
    ::unlink(tmp.c_str());
    BestEffortFsyncParentDir(path);
    return Verdict::kClean;
  }
  if (::lstat(path.c_str(), &lst) == 0 && S_ISLNK(lst.st_mode)) {
    ::unlink(tmp.c_str());
    return SetIoErr(Verdict::kMalformedInput, error, "symlink_rejected",
                    "refusing to replace symlink: " + PathToUtf8Safe(path));
  }
  if (::rename(tmp.c_str(), path.c_str()) != 0) {
    ::unlink(tmp.c_str());
    return SetIoErr(Verdict::kInternalError, error, "file_rename_failed",
                    "failed committing output file");
  }
  BestEffortFsyncParentDir(path);
  return Verdict::kClean;
#endif
}

Verdict EnsureRealDirectorySafe(const std::filesystem::path& raw_dir_path, Diagnostic& error) {
  if (raw_dir_path.empty()) {
    return SetIoErr(Verdict::kMalformedInput, error, "invalid_directory",
                    "output directory path must not be empty");
  }
  const std::filesystem::path dir_path = NormalizeAppleRootSystemSymlink(raw_dir_path);
  // Check every existing ancestor component for symlinks / Windows reparse points
  // before creating or entering the directory.
  std::filesystem::path cur;
  for (const auto& part : dir_path) {
    if (part.empty()) {
      continue;
    }
    cur /= part;
    if (part == "." || part == "..") {
      continue;
    }
#ifdef _WIN32
    // Skip bare drive letter prefix (e.g., "C:") before its root backslash so
    // we do not query the drive's current working directory instead of root.
    if (cur == dir_path.root_name()) {
      continue;
    }
#endif
    std::error_code ec;
    const std::filesystem::file_status st = std::filesystem::symlink_status(cur, ec);
    if (st.type() == std::filesystem::file_type::not_found) {
      continue;
    }
    if (ec) {
      return SetIoErr(Verdict::kInternalError, error, "file_stat_failed",
                      "failed to inspect directory component: " + PathToUtf8Safe(cur));
    }
    if (std::filesystem::is_symlink(st)) {
      return SetIoErr(Verdict::kMalformedInput, error, "symlink_rejected",
                      "refusing to traverse symlink directory: " + PathToUtf8Safe(cur));
    }
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesW(cur.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
      return SetIoErr(Verdict::kInternalError, error, "file_stat_failed",
                      "failed to inspect directory attributes: " + PathToUtf8Safe(cur));
    }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
      return SetIoErr(Verdict::kMalformedInput, error, "reparse_point_rejected",
                      "refusing to traverse Windows reparse point: " + PathToUtf8Safe(cur));
    }
#endif
    if (!std::filesystem::is_directory(st)) {
      return SetIoErr(Verdict::kMalformedInput, error, "not_directory",
                      "output path component is not a directory: " + PathToUtf8Safe(cur));
    }
  }

  std::error_code ec;
  const std::filesystem::file_status leaf_st = std::filesystem::symlink_status(dir_path, ec);
  if (ec || leaf_st.type() == std::filesystem::file_type::not_found) {
    std::filesystem::create_directories(dir_path, ec);
    if (ec) {
      return SetIoErr(Verdict::kInternalError, error, "mkdir_failed",
                      "failed to create directory: " + PathToUtf8Safe(dir_path));
    }
  }
  return Verdict::kClean;
}

}  // namespace replayfold
