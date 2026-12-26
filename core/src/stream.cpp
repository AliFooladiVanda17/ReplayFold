#include "stream.hpp"

#include "dispatch.hpp"
#include "json_strict.hpp"
#include "rover.hpp"
#include "scheduler.hpp"
#include "trace_internal.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <optional>
#include <queue>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#endif

namespace replayfold {
namespace {

constexpr std::size_t kIoBufferBytes = std::size_t{64U} * std::size_t{1024U};
std::atomic<std::uint64_t> g_stream_tmp_counter{0};

std::string PathToUtf8(const std::filesystem::path& path) {
  const std::u8string u8 = path.u8string();
  return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

std::filesystem::path Utf8ToPath(std::string_view utf8) {
  std::u8string u8;
  u8.reserve(utf8.size());
  for (const char ch : utf8) {
    u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(ch)));
  }
  return std::filesystem::path(u8);
}

unsigned long CurrentProcessId() noexcept {
#ifdef _WIN32
  return static_cast<unsigned long>(_getpid());
#else
  return static_cast<unsigned long>(getpid());
#endif
}

StreamReplayResult MakeInputError(Verdict verdict, std::string code, std::string message,
                                  std::size_t line, std::size_t col, EventId event_id = 0,
                                  std::optional<Model> model = std::nullopt) {
  StreamReplayResult out;
  if (model.has_value()) {
    out.model = *model;
    out.has_model = true;
  }
  out.input_error = true;
  out.result.verdict = verdict;
  out.result.diagnostic = Diagnostic{std::move(code), std::move(message), line, col, event_id};
  return out;
}

// Compact power-of-2 open-addressed hash set for non-zero EventId values.
// Uses 0 as the empty sentinel (valid event_id >= 1). At 1,000,000 events,
// max capacity is 2,097,152 slots (16 MiB) with zero per-node heap overhead.
class CompactEventIdSet {
public:
  explicit CompactEventIdSet(std::size_t max_elements, std::uint64_t hint_count)
      : max_capacity_(ComputeMaxCapacity(max_elements)) {
    const std::size_t capped_hint = static_cast<std::size_t>(
        std::min<std::uint64_t>(std::min<std::uint64_t>(hint_count, max_elements), 2048ULL));
    const std::size_t initial =
        std::min(max_capacity_, std::max<std::size_t>(16U, NextPow2(capped_hint * 2U)));
    slots_.assign(initial, 0ULL);
  }

  bool Insert(EventId id) {
    if (id == 0ULL) {
      return false;
    }
    if ((count_ + 1U) * 2U > slots_.size()) {
      if (slots_.size() < max_capacity_) {
        Rehash(std::min(slots_.size() * 2U, max_capacity_));
      } else if (count_ >= slots_.size()) {
        return false;
      }
    }
    const std::size_t mask = slots_.size() - 1U;
    std::size_t idx = static_cast<std::size_t>(HashId(id)) & mask;
    while (slots_[idx] != 0ULL) {
      if (slots_[idx] == id) {
        return false;
      }
      idx = (idx + 1U) & mask;
    }
    slots_[idx] = id;
    ++count_;
    return true;
  }

private:
  static std::uint64_t HashId(std::uint64_t x) noexcept {
    x = (x ^ (x >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27U)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31U);
  }

  static std::size_t NextPow2(std::size_t n) noexcept {
    std::size_t p = 1U;
    const std::size_t high_bit = std::size_t{1} << (std::numeric_limits<std::size_t>::digits - 1);
    while (p < n && p < high_bit) {
      p <<= 1U;
    }
    return p;
  }

  static std::size_t ComputeMaxCapacity(std::size_t max_elements) noexcept {
    if (max_elements <= 8U) {
      return 16U;
    }
    const std::size_t max_half = std::numeric_limits<std::size_t>::max() / 2U;
    const std::size_t doubled =
        (max_elements > max_half) ? std::numeric_limits<std::size_t>::max() : (max_elements * 2U);
    return std::max<std::size_t>(16U, NextPow2(doubled));
  }

  void Rehash(std::size_t new_capacity) {
    std::vector<EventId> next(new_capacity, 0ULL);
    const std::size_t mask = new_capacity - 1U;
    for (const EventId existing : slots_) {
      if (existing == 0ULL) {
        continue;
      }
      std::size_t idx = static_cast<std::size_t>(HashId(existing)) & mask;
      while (next[idx] != 0ULL) {
        idx = (idx + 1U) & mask;
      }
      next[idx] = existing;
    }
    slots_.swap(next);
  }

  std::size_t max_capacity_ = 16U;
  std::size_t count_ = 0U;
  std::vector<EventId> slots_;
};

bool InsertIntoCompactSet(void* ctx, EventId id) {
  return static_cast<CompactEventIdSet*>(ctx)->Insert(id);
}

enum class LineStatus : std::uint8_t {
  kLine,
  kEof,
  kEmptyFile,
  kUtf8Bom,
  kEofWithoutNewline,
  kLineTooLong,
  kFileTooLarge,
  kIoError,
};

// Buffered binary line reader using memchr over a fixed 64 KiB chunk buffer.
// Enforces max_file_bytes and max_line_bytes incrementally without ever loading
// the entire trace file into RAM.
class BoundedLineReader {
public:
  BoundedLineReader(std::ifstream& ifs, const Limits& limits)
      : ifs_(ifs),
        max_file_bytes_(limits.max_file_bytes),
        max_line_bytes_(limits.max_line_bytes),
        buf_(kIoBufferBytes) {}

  LineStatus NextLine(std::string_view& out_line, std::size_t& out_line_num,
                      std::size_t& out_eof_col) {
    if (!started_) {
      started_ = true;
      const LineStatus fill = FillBuffer();
      if (fill == LineStatus::kFileTooLarge || fill == LineStatus::kIoError) {
        return fill;
      }
      if (end_ == 0U) {
        return LineStatus::kEmptyFile;
      }
      if (end_ >= 3U && static_cast<unsigned char>(buf_[0]) == 0xEFU &&
          static_cast<unsigned char>(buf_[1]) == 0xBBU &&
          static_cast<unsigned char>(buf_[2]) == 0xBFU) {
        return LineStatus::kUtf8Bom;
      }
      if (end_ < 3U && !eof_) {
        // Handle files split across tiny initial reads (defensive check).
        while (end_ < 3U && !eof_) {
          const LineStatus more = FillBufferAppend();
          if (more == LineStatus::kFileTooLarge || more == LineStatus::kIoError) {
            return more;
          }
        }
        if (end_ >= 3U && static_cast<unsigned char>(buf_[0]) == 0xEFU &&
            static_cast<unsigned char>(buf_[1]) == 0xBBU &&
            static_cast<unsigned char>(buf_[2]) == 0xBFU) {
          return LineStatus::kUtf8Bom;
        }
      }
    }

    // Allow +1 byte before '\n' so CRLF lines of exact max_line_bytes remain valid.
    const std::size_t hard_cap = (max_line_bytes_ == std::numeric_limits<std::size_t>::max())
                                     ? max_line_bytes_
                                     : (max_line_bytes_ + 1U);
    scratch_.clear();
    bool using_scratch = false;

    for (;;) {
      if (pos_ < end_) {
        const std::size_t avail = end_ - pos_;
        const void* found = std::memchr(buf_.data() + pos_, '\n', avail);
        if (found != nullptr) {
          const auto nl_offset =
              static_cast<std::size_t>(static_cast<const char*>(found) - (buf_.data() + pos_));
          ++line_num_;
          out_line_num = line_num_;
          if (using_scratch) {
            if (nl_offset > hard_cap - scratch_.size()) {
              return LineStatus::kLineTooLong;
            }
            scratch_.append(buf_.data() + pos_, nl_offset);
            pos_ += nl_offset + 1U;
            out_line = scratch_;
            return LineStatus::kLine;
          }
          if (nl_offset > hard_cap) {
            return LineStatus::kLineTooLong;
          }
          out_line = std::string_view(buf_.data() + pos_, nl_offset);
          pos_ += nl_offset + 1U;
          return LineStatus::kLine;
        }

        if (avail > hard_cap - scratch_.size()) {
          ++line_num_;
          out_line_num = line_num_;
          return LineStatus::kLineTooLong;
        }
        scratch_.append(buf_.data() + pos_, avail);
        pos_ = end_;
        using_scratch = true;
      }

      if (eof_) {
        if (!using_scratch || scratch_.empty()) {
          return LineStatus::kEof;
        }
        ++line_num_;
        out_line_num = line_num_;
        out_eof_col = scratch_.size() + 1U;
        return LineStatus::kEofWithoutNewline;
      }

      const LineStatus fill = FillBuffer();
      if (fill == LineStatus::kFileTooLarge || fill == LineStatus::kIoError) {
        return fill;
      }
    }
  }

private:
  LineStatus FillBuffer() {
    pos_ = 0U;
    end_ = 0U;
    return FillBufferAppend();
  }

  LineStatus FillBufferAppend() {
    if (eof_) {
      return LineStatus::kEof;
    }
    const std::size_t space = buf_.size() - end_;
    if (space == 0U) {
      return LineStatus::kLine;
    }
    ifs_.read(buf_.data() + end_, static_cast<std::streamsize>(space));
    const std::streamsize got = ifs_.gcount();
    if (ifs_.bad()) {
      return LineStatus::kIoError;
    }
    if (got > 0) {
      const auto got_sz = static_cast<std::size_t>(got);
      if (got_sz > max_file_bytes_ - bytes_read_) {
        return LineStatus::kFileTooLarge;
      }
      bytes_read_ += got_sz;
      end_ += got_sz;
    }
    if (ifs_.eof() || got == 0) {
      eof_ = true;
    }
    return LineStatus::kLine;
  }

  std::ifstream& ifs_;
  std::size_t max_file_bytes_ = 0;
  std::size_t max_line_bytes_ = 0;
  std::vector<char> buf_;
  std::string scratch_;
  std::size_t pos_ = 0;
  std::size_t end_ = 0;
  std::size_t bytes_read_ = 0;
  std::size_t line_num_ = 0;
  bool started_ = false;
  bool eof_ = false;
};

// RAII exclusive temporary file writer that streams buffered binary LF data and
// atomically publishes the destination on Commit(), deleting the temp file on
// any error or early destruction.
class AtomicStreamWriter {
public:
  AtomicStreamWriter() = default;
  AtomicStreamWriter(const AtomicStreamWriter&) = delete;
  AtomicStreamWriter& operator=(const AtomicStreamWriter&) = delete;

  ~AtomicStreamWriter() {
    Cleanup();
  }

  Verdict Open(const std::filesystem::path& out_path, bool force, Diagnostic& error) {
    if (out_path.empty()) {
      error = Diagnostic{"empty_output_path", "output path must not be empty", 0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }

    std::error_code ec;
    const auto sym_status = std::filesystem::symlink_status(out_path, ec);
    if (!ec && std::filesystem::exists(sym_status)) {
      if (std::filesystem::is_directory(sym_status)) {
        error = Diagnostic{"output_is_directory",
                           "output path is a directory: " + PathToUtf8(out_path), 0U, 0U, 0U};
        return Verdict::kMalformedInput;
      }
      if (!force) {
        error = Diagnostic{
            "output_exists",
            "output file already exists (use --force to overwrite): " + PathToUtf8(out_path), 0U,
            0U, 0U};
        return Verdict::kMalformedInput;
      }
      if (std::filesystem::is_symlink(sym_status)) {
        std::error_code target_ec;
        const auto target_status = std::filesystem::status(out_path, target_ec);
        if (!target_ec && std::filesystem::is_directory(target_status)) {
          error = Diagnostic{"output_is_directory",
                             "output symlink resolves to a directory: " + PathToUtf8(out_path), 0U,
                             0U, 0U};
          return Verdict::kMalformedInput;
        }
      }
    }

    const std::filesystem::path parent =
        out_path.has_parent_path() ? out_path.parent_path() : std::filesystem::path(".");
    const auto parent_status = std::filesystem::status(parent, ec);
    if (ec || !std::filesystem::exists(parent_status) ||
        !std::filesystem::is_directory(parent_status)) {
      error = Diagnostic{"parent_dir_missing",
                         "parent directory does not exist: " + PathToUtf8(parent), 0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }

    out_path_ = out_path;
    force_ = force;
    const std::string base_tmp = "." + PathToUtf8(out_path.filename()) + ".tmp." +
                                 Uint64ToDecimal(static_cast<std::uint64_t>(CurrentProcessId())) +
                                 ".";
    constexpr int kMaxTmpAttempts = 64;

#ifdef _WIN32
    for (int attempt = 0; attempt < kMaxTmpAttempts; ++attempt) {
      const std::uint64_t seq = g_stream_tmp_counter.fetch_add(1U, std::memory_order_relaxed) + 1U;
      tmp_path_ = parent / Utf8ToPath(base_tmp + Uint64ToDecimal(seq));
      handle_ = CreateFileW(tmp_path_.c_str(), GENERIC_WRITE, 0UL, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
      if (handle_ != INVALID_HANDLE_VALUE) {
        break;
      }
      const DWORD create_err = GetLastError();
      if (create_err != ERROR_FILE_EXISTS && create_err != ERROR_ALREADY_EXISTS) {
        error = Diagnostic{"tmp_open_failed",
                           "failed to create temporary file: " + PathToUtf8(tmp_path_) +
                               " (Win32 error " +
                               Uint64ToDecimal(static_cast<std::uint64_t>(create_err)) + ")",
                           0U, 0U, 0U};
        tmp_path_.clear();
        return Verdict::kInternalError;
      }
    }
    if (handle_ == INVALID_HANDLE_VALUE) {
      error = Diagnostic{"tmp_open_failed",
                         "failed to allocate unique temporary file in: " + PathToUtf8(parent), 0U,
                         0U, 0U};
      tmp_path_.clear();
      return Verdict::kInternalError;
    }
#else
    for (int attempt = 0; attempt < kMaxTmpAttempts; ++attempt) {
      const std::uint64_t seq = g_stream_tmp_counter.fetch_add(1U, std::memory_order_relaxed) + 1U;
      tmp_path_ = parent / Utf8ToPath(base_tmp + Uint64ToDecimal(seq));
      fd_ = ::open(tmp_path_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
      if (fd_ >= 0) {
        break;
      }
      if (errno != EEXIST) {
        error = Diagnostic{"tmp_open_failed",
                           "failed to create temporary file: " + PathToUtf8(tmp_path_) + " (" +
                               std::strerror(errno) + ")",
                           0U, 0U, 0U};
        tmp_path_.clear();
        return Verdict::kInternalError;
      }
    }
    if (fd_ < 0) {
      error = Diagnostic{"tmp_open_failed",
                         "failed to allocate unique temporary file in: " + PathToUtf8(parent), 0U,
                         0U, 0U};
      tmp_path_.clear();
      return Verdict::kInternalError;
    }
#endif

    buffer_.reserve(kIoBufferBytes + 512U);
    return Verdict::kClean;
  }

  std::string& Buffer() noexcept {
    return buffer_;
  }

  bool FlushIfFull(Diagnostic& error) {
    if (buffer_.size() < kIoBufferBytes) {
      return true;
    }
    return Flush(error);
  }

  bool Flush(Diagnostic& error) {
    if (buffer_.empty()) {
      return true;
    }
    if (!WriteRaw(buffer_.data(), buffer_.size(), error)) {
      Cleanup();
      return false;
    }
    buffer_.clear();
    return true;
  }

  Verdict Commit(Diagnostic& error) {
    if (!Flush(error)) {
      return Verdict::kInternalError;
    }
#ifdef _WIN32
    const HANDLE h = handle_;
    handle_ = INVALID_HANDLE_VALUE;
    if (!CloseHandle(h)) {
      const DWORD close_err = GetLastError();
      Cleanup();
      error =
          Diagnostic{"file_close_failed",
                     "failed to close temporary file: " + PathToUtf8(tmp_path_) + " (Win32 error " +
                         Uint64ToDecimal(static_cast<std::uint64_t>(close_err)) + ")",
                     0U, 0U, 0U};
      return Verdict::kInternalError;
    }
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (force_ ? MOVEFILE_REPLACE_EXISTING : 0UL);
    if (!MoveFileExW(tmp_path_.c_str(), out_path_.c_str(), flags)) {
      const DWORD win_err = GetLastError();
      Cleanup();
      if (!force_ && (win_err == ERROR_ALREADY_EXISTS || win_err == ERROR_FILE_EXISTS)) {
        error = Diagnostic{
            "output_exists",
            "output file already exists (use --force to overwrite): " + PathToUtf8(out_path_), 0U,
            0U, 0U};
        return Verdict::kMalformedInput;
      }
      error = Diagnostic{"atomic_rename_failed",
                         "failed to move temporary file into place (Win32 error " +
                             Uint64ToDecimal(static_cast<std::uint64_t>(win_err)) + ")",
                         0U, 0U, 0U};
      return Verdict::kInternalError;
    }
#else
    const int fd = fd_;
    fd_ = -1;
    if (::close(fd) != 0) {
      const int close_err = errno;
      Cleanup();
      error = Diagnostic{"file_close_failed",
                         "failed to close temporary file: " + PathToUtf8(tmp_path_) + " (" +
                             std::strerror(close_err) + ")",
                         0U, 0U, 0U};
      return Verdict::kInternalError;
    }
    if (!force_) {
      if (::link(tmp_path_.c_str(), out_path_.c_str()) != 0) {
        const int link_err = errno;
        Cleanup();
        if (link_err == EEXIST) {
          error = Diagnostic{
              "output_exists",
              "output file already exists (use --force to overwrite): " + PathToUtf8(out_path_), 0U,
              0U, 0U};
          return Verdict::kMalformedInput;
        }
        error =
            Diagnostic{"atomic_rename_failed",
                       "failed to publish temporary file: " + std::string(std::strerror(link_err)),
                       0U, 0U, 0U};
        return Verdict::kInternalError;
      }
      ::unlink(tmp_path_.c_str());
    } else {
      std::error_code ec;
      std::filesystem::rename(tmp_path_, out_path_, ec);
      if (ec) {
        Cleanup();
        error =
            Diagnostic{"atomic_rename_failed",
                       "failed to rename temporary file into place: " + ec.message(), 0U, 0U, 0U};
        return Verdict::kInternalError;
      }
    }
#endif
    committed_ = true;
    tmp_path_.clear();
    return Verdict::kClean;
  }

private:
  bool WriteRaw(const char* data, std::size_t size, Diagnostic& error) {
    std::size_t offset = 0U;
#ifdef _WIN32
    while (offset < size) {
      const std::size_t chunk_sz = std::min<std::size_t>(size - offset, 16ULL * 1024ULL * 1024ULL);
      DWORD written = 0UL;
      if (!WriteFile(handle_, data + offset, static_cast<DWORD>(chunk_sz), &written, nullptr) ||
          written == 0UL) {
        const DWORD write_err = GetLastError();
        error = Diagnostic{"file_write_failed",
                           "failed to write temporary file: " + PathToUtf8(tmp_path_) +
                               " (Win32 error " +
                               Uint64ToDecimal(static_cast<std::uint64_t>(write_err)) + ")",
                           0U, 0U, 0U};
        return false;
      }
      offset += static_cast<std::size_t>(written);
    }
#else
    while (offset < size) {
      const ssize_t written = ::write(fd_, data + offset, size - offset);
      if (written <= 0) {
        if (written < 0 && errno == EINTR) {
          continue;
        }
        const int write_err = (written < 0) ? errno : EIO;
        error = Diagnostic{"file_write_failed",
                           "failed to write temporary file: " + PathToUtf8(tmp_path_) + " (" +
                               std::strerror(write_err) + ")",
                           0U, 0U, 0U};
        return false;
      }
      offset += static_cast<std::size_t>(written);
    }
#endif
    return true;
  }

  void Cleanup() noexcept {
#ifdef _WIN32
    if (handle_ != INVALID_HANDLE_VALUE) {
      CloseHandle(handle_);
      handle_ = INVALID_HANDLE_VALUE;
    }
#else
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
#endif
    if (!committed_ && !tmp_path_.empty()) {
      std::error_code rm_ec;
      std::filesystem::remove(tmp_path_, rm_ec);
      tmp_path_.clear();
    }
  }

  std::filesystem::path out_path_;
  std::filesystem::path tmp_path_;
  std::string buffer_;
  bool force_ = false;
  bool committed_ = false;
#ifdef _WIN32
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
  int fd_ = -1;
#endif
};

struct StreamWriteContext {
  AtomicStreamWriter* writer = nullptr;
  Diagnostic* error = nullptr;
};

bool WriteEventSink(void* ctx, const Event& ev) {
  auto* wctx = static_cast<StreamWriteContext*>(ctx);
  AppendTraceEventJsonl(ev, wctx->writer->Buffer());
  return wctx->writer->FlushIfFull(*wctx->error);
}

StreamReplayResult TranslateLineError(LineStatus status, std::size_t line_num, std::size_t eof_col,
                                      const std::filesystem::path& path,
                                      std::optional<Model> model) {
  switch (status) {
    case LineStatus::kEmptyFile:
      return MakeInputError(Verdict::kMalformedInput, "empty_trace",
                            "trace file is empty; header line is required", 1U, 1U, 0U, model);
    case LineStatus::kUtf8Bom:
      return MakeInputError(Verdict::kMalformedInput, "utf8_bom", "UTF-8 BOM is forbidden", 1U, 1U,
                            0U, model);
    case LineStatus::kEofWithoutNewline:
      return MakeInputError(Verdict::kMalformedInput, "missing_trailing_newline",
                            "non-empty trace file must end with a trailing newline", line_num,
                            eof_col, 0U, model);
    case LineStatus::kLineTooLong:
      return MakeInputError(Verdict::kResourceExhaustion, "max_line_bytes_exceeded",
                            "line exceeds configured max_line_bytes limit", line_num, 1U, 0U,
                            model);
    case LineStatus::kFileTooLarge:
      return MakeInputError(Verdict::kResourceExhaustion, "max_file_bytes_exceeded",
                            "trace file grew beyond configured max_file_bytes limit while reading",
                            0U, 0U, 0U, model);
    case LineStatus::kIoError:
      return MakeInputError(Verdict::kInternalError, "file_read_failed",
                            "I/O error while reading trace file: " + PathToUtf8(path), 0U, 0U, 0U,
                            model);
    case LineStatus::kLine:
    case LineStatus::kEof:
      return MakeInputError(Verdict::kInternalError, "unexpected_line_status",
                            "unexpected internal line reader state", line_num, 1U, 0U, model);
  }
  return MakeInputError(Verdict::kInternalError, "unexpected_line_status",
                        "unexpected internal line reader state", line_num, 1U, 0U, model);
}

}  // namespace

Limits StreamingLimits() noexcept {
  Limits limits;
  limits.max_file_bytes = 512ULL * 1024ULL * 1024ULL;
  limits.max_events = 1000000U;
  limits.max_line_bytes = 16ULL * 1024ULL;
  limits.max_nesting_depth = 16U;
  limits.max_object_keys = 32U;
  limits.max_string_bytes = 256U;
  limits.max_actors = 4096U;
  limits.max_bays = 4096U;
  limits.default_queue_limit = 4096U;
  limits.max_queue_limit = 4096U;
  return limits;
}

StreamReplayResult ReplayStreamFileWithModel(const std::filesystem::path& path,
                                             const ReplayOptions& options, const Limits& limits) {
  std::error_code ec;
  const auto status = std::filesystem::status(path, ec);
  if (ec || !std::filesystem::exists(status)) {
    return MakeInputError(Verdict::kMalformedInput, "file_not_found",
                          "trace file does not exist: " + PathToUtf8(path), 0U, 0U);
  }
  if (!std::filesystem::is_regular_file(status)) {
    return MakeInputError(Verdict::kMalformedInput, "not_regular_file",
                          "trace path is not a regular file: " + PathToUtf8(path), 0U, 0U);
  }
  const std::uintmax_t file_size = std::filesystem::file_size(path, ec);
  if (ec) {
    return MakeInputError(Verdict::kInternalError, "stat_failed",
                          "failed to inspect trace file size: " + PathToUtf8(path), 0U, 0U);
  }
  if (file_size > static_cast<std::uintmax_t>(limits.max_file_bytes)) {
    return MakeInputError(Verdict::kResourceExhaustion, "max_file_bytes_exceeded",
                          "trace file exceeds configured max_file_bytes limit", 0U, 0U);
  }

  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return MakeInputError(Verdict::kMalformedInput, "file_open_failed",
                          "failed to open trace file: " + PathToUtf8(path), 0U, 0U);
  }

  BoundedLineReader reader(ifs, limits);
  std::string_view line;
  std::size_t line_num = 0U;
  std::size_t eof_col = 0U;

  // Read and validate header line.
  const LineStatus hstatus = reader.NextLine(line, line_num, eof_col);
  if (hstatus != LineStatus::kLine) {
    return TranslateLineError(hstatus, line_num, eof_col, path, std::nullopt);
  }

  TraceHeader header;
  ParseResult parse_err;
  if (!ParseTraceHeaderLine(line, line_num, limits, header, parse_err)) {
    return MakeInputError(parse_err.verdict, std::move(parse_err.error.code),
                          std::move(parse_err.error.message), parse_err.error.line,
                          parse_err.error.col, parse_err.error.event_id);
  }
  if (!header.ordered) {
    return MakeInputError(Verdict::kMalformedInput, "streaming_requires_ordered_trace",
                          "streaming mode requires header \"ordered\" to be true", line_num, 1U, 0U,
                          header.model);
  }

  const std::size_t effective_queue_limit = std::min(header.queue_limit, options.queue_limit);
  ReplayOptions eff_opts = options;
  eff_opts.queue_limit = effective_queue_limit;
  eff_opts.record_frames = false;

  std::optional<RetryMachine> retry_machine;
  std::optional<DispatchMachine> dispatch_machine;
  if (header.model == Model::kDispatch) {
    dispatch_machine.emplace(eff_opts);
  } else {
    retry_machine.emplace(eff_opts);
  }

  CompactEventIdSet seen_ids(limits.max_events, header.event_count);
  std::priority_queue<VirtualTick, std::vector<VirtualTick>, std::greater<VirtualTick>>
      in_flight_deliveries;
  bool queue_overflow = false;
  Diagnostic queue_diag;

  std::uint64_t events_seen = 0ULL;
  bool has_prev_event = false;
  VirtualTick prev_tick = 0ULL;
  EventId prev_event_id = 0ULL;
  bool machine_stopped = false;
  Event ev;

  for (;;) {
    const LineStatus lstatus = reader.NextLine(line, line_num, eof_col);
    if (lstatus == LineStatus::kEof) {
      break;
    }
    if (lstatus != LineStatus::kLine) {
      return TranslateLineError(lstatus, line_num, eof_col, path, header.model);
    }

    if (events_seen >= static_cast<std::uint64_t>(limits.max_events)) {
      return MakeInputError(Verdict::kResourceExhaustion, "max_events_exceeded",
                            "trace exceeds configured max_events limit", line_num, 1U, 0U,
                            header.model);
    }

    if (!ParseTraceEventLine(line, line_num, header.model, limits, &InsertIntoCompactSet, &seen_ids,
                             ev, parse_err)) {
      return MakeInputError(parse_err.verdict, std::move(parse_err.error.code),
                            std::move(parse_err.error.message), parse_err.error.line,
                            parse_err.error.col, parse_err.error.event_id, header.model);
    }

    if (has_prev_event &&
        (ev.tick < prev_tick || (ev.tick == prev_tick && ev.event_id <= prev_event_id))) {
      return MakeInputError(
          Verdict::kMalformedInput, "out_of_order_event",
          "event violates strict monotonic (tick, event_id) order in streaming mode", line_num, 1U,
          ev.event_id, header.model);
    }
    prev_tick = ev.tick;
    prev_event_id = ev.event_id;
    has_prev_event = true;
    ++events_seen;

    // Incremental delayed-event queue-limit check: pop entries delivered at or
    // before this event's emit_tick before admitting the new interval.
    if (!queue_overflow && ev.emit_tick.has_value() && *ev.emit_tick < ev.tick) {
      const VirtualTick emit_at = *ev.emit_tick;
      while (!in_flight_deliveries.empty() && in_flight_deliveries.top() <= emit_at) {
        in_flight_deliveries.pop();
      }
      in_flight_deliveries.push(ev.tick);
      if (in_flight_deliveries.size() > effective_queue_limit) {
        queue_overflow = true;
        queue_diag = Diagnostic{"simulated_queue_overflow",
                                "simulated in-flight queue exceeded queue_limit (" +
                                    std::to_string(effective_queue_limit) + ")",
                                0U, 0U, ev.event_id};
        machine_stopped = true;
      }
    }

    if (!machine_stopped) {
      const bool is_last = (events_seen == header.event_count);
      if (retry_machine.has_value()) {
        if (!retry_machine->Step(ev, is_last, nullptr) || retry_machine->stopped()) {
          machine_stopped = true;
        }
      } else {
        if (!dispatch_machine->Step(ev, is_last, nullptr) || dispatch_machine->stopped()) {
          machine_stopped = true;
        }
      }
    }
  }

  if (events_seen != header.event_count) {
    return MakeInputError(Verdict::kMalformedInput, "event_count_mismatch",
                          "header event_count (" + Uint64ToDecimal(header.event_count) +
                              ") does not match parsed event count (" +
                              Uint64ToDecimal(events_seen) + ")",
                          1U, 1U, 0U, header.model);
  }

  StreamReplayResult out;
  out.model = header.model;
  out.has_model = true;
  out.input_error = false;
  if (queue_overflow) {
    out.result.verdict = Verdict::kResourceExhaustion;
    out.result.diagnostic = std::move(queue_diag);
    return out;
  }

  if (retry_machine.has_value()) {
    out.result = std::move(retry_machine->mutable_result());
  } else {
    out.result = std::move(dispatch_machine->mutable_result());
  }
  return out;
}

ReplayResult ReplayStreamFile(const std::filesystem::path& path, const ReplayOptions& options,
                              const Limits& limits) {
  return ReplayStreamFileWithModel(path, options, limits).result;
}

Verdict GenerateStreamFile(Model model, std::uint64_t seed, std::uint64_t event_count,
                           std::size_t rover_count, std::string_view profile,
                           const std::filesystem::path& out_path, bool force, Diagnostic& error) {
  const Limits stream_limits = StreamingLimits();
  StreamGenerateParams params;
  params.model = model;
  params.seed = seed;
  params.event_count = event_count;
  params.rover_count = rover_count;
  params.profile = profile;
  params.max_events = stream_limits.max_events;

  TraceHeader header;
  const Verdict hv = PrepareStreamTraceHeader(params, header, error);
  if (hv != Verdict::kClean) {
    return hv;
  }

  AtomicStreamWriter writer;
  const Verdict open_v = writer.Open(out_path, force, error);
  if (open_v != Verdict::kClean) {
    return open_v;
  }

  AppendTraceHeaderJsonl(header, event_count, /*is_ordered=*/true, writer.Buffer());
  if (!writer.FlushIfFull(error)) {
    return Verdict::kInternalError;
  }

  StreamWriteContext wctx{&writer, &error};
  const Verdict gv = StreamGenerateEvents(params, &WriteEventSink, &wctx, error);
  if (gv != Verdict::kClean) {
    return gv;
  }

  return writer.Commit(error);
}

}  // namespace replayfold
