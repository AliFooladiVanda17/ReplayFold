#include "replayfold/solver_prove.hpp"

#include "crc32c.hpp"
#include "pal.hpp"
#include "replayfold/proof_bundle.hpp"
#include "safe_io.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if !RF_PAL_WINDOWS
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#endif

namespace replayfold {
namespace {

std::string JsonEsc(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char ch_raw : s) {
    const unsigned char ch = static_cast<unsigned char>(ch_raw);
    switch (ch) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (ch < 0x20U) {
          static constexpr char kHex[] = "0123456789abcdef";
          out += "\\u00";
          out.push_back(kHex[(ch >> 4U) & 0x0FU]);
          out.push_back(kHex[ch & 0x0FU]);
        } else {
          out.push_back(static_cast<char>(ch));
        }
    }
  }
  return out;
}

std::string_view SolverName(SolverKind k) noexcept {
  switch (k) {
    case SolverKind::kZ3:
      return "z3";
    case SolverKind::kCvc5:
      return "cvc5";
    case SolverKind::kTlc:
      return "tlc";
    case SolverKind::kAuto:
    default:
      return "auto";
  }
}

std::optional<std::filesystem::path> FindExecutableOnPath(std::string_view name) {
  std::string path_owned;
#if RF_PAL_WINDOWS
  char* raw_env = nullptr;
  std::size_t raw_len = 0U;
  if (_dupenv_s(&raw_env, &raw_len, "PATH") != 0 || raw_env == nullptr) {
    return std::nullopt;
  }
  path_owned.assign(raw_env);
  std::free(raw_env);
  if (path_owned.empty()) {
    return std::nullopt;
  }
#else
  const char* path_env = std::getenv("PATH");
  if (path_env == nullptr || *path_env == '\0') {
    return std::nullopt;
  }
  path_owned.assign(path_env);
#endif
  const std::string_view path_view(path_owned);
#if RF_PAL_WINDOWS
  constexpr char kSep = ';';
  // Note: intentionally exclude .bat/.cmd on Windows to avoid cmd.exe shell interpretation.
  const std::array<std::string, 2> suffixes = {std::string(name) + ".exe", std::string(name)};
#else
  constexpr char kSep = ':';
  const std::array<std::string, 1> suffixes = {std::string(name)};
#endif
  std::string_view pv = path_view;
  while (!pv.empty()) {
    const std::size_t idx = pv.find(kSep);
    const std::string_view dir = (idx == std::string_view::npos) ? pv : pv.substr(0U, idx);
    pv = (idx == std::string_view::npos) ? std::string_view{} : pv.substr(idx + 1U);
    if (dir.empty()) {
      continue;
    }
    const std::filesystem::path base = pal::Utf8ToPath(dir);
    for (const auto& sfx : suffixes) {
      std::error_code ec;
      const std::filesystem::path cand = base / sfx;
      if (std::filesystem::is_regular_file(cand, ec) && !std::filesystem::is_symlink(cand, ec)) {
#if !RF_PAL_WINDOWS
        if (::access(cand.c_str(), X_OK) != 0) {
          continue;
        }
#endif
        return cand;
      }
    }
  }
  return std::nullopt;
}

bool ExtractEmbeddedChunks(const std::vector<std::uint8_t>& raw, std::string& out_smt,
                           std::string& out_tla) {
  out_smt.clear();
  out_tla.clear();
  if (raw.size() < kRfbdHeaderBytes || raw[0] != 'R' || raw[1] != 'F' || raw[2] != 'B' ||
      raw[3] != 'D') {
    return false;
  }
  std::size_t off = pal::ReadLe16(raw.data() + 12U);
  if (off < kRfbdHeaderBytes || off > raw.size()) {
    return false;
  }
  while (off + 20U <= raw.size()) {
    const std::uint16_t ctype = pal::ReadLe16(raw.data() + off);
    const std::uint32_t plen = pal::ReadLe32(raw.data() + off + 4U);
    if (plen > raw.size() - off - 20U) {
      break;
    }
    const std::span<const std::uint8_t> crc_region(raw.data() + off, 16U + plen);
    if (cpg_detail::Crc32cComputeConstexpr(crc_region) !=
        pal::ReadLe32(raw.data() + off + 16U + plen)) {
      break;
    }
    const char* p = reinterpret_cast<const char*>(raw.data() + off + 16U);
    if (ctype == static_cast<std::uint16_t>(RfbdChunkType::kSmtExport)) {
      out_smt.assign(p, plen);
    } else if (ctype == static_cast<std::uint16_t>(RfbdChunkType::kTlaExport)) {
      out_tla.assign(p, plen);
    } else if (ctype == static_cast<std::uint16_t>(RfbdChunkType::kEofTrailer)) {
      break;
    }
    off += 20U + plen;
  }
  return !out_smt.empty() || !out_tla.empty();
}

#if RF_PAL_WINDOWS
std::wstring QuoteWinArg(const std::wstring& arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
    return arg;
  }
  std::wstring out = L"\"";
  for (std::size_t i = 0U; i < arg.size(); ++i) {
    std::size_t bs = 0U;
    while (i < arg.size() && arg[i] == L'\\') {
      ++bs;
      ++i;
    }
    if (i == arg.size()) {
      out.append(bs * 2U, L'\\');
      break;
    }
    if (arg[i] == L'"') {
      out.append(bs * 2U + 1U, L'\\');
      out.push_back(L'"');
    } else {
      out.append(bs, L'\\');
      out.push_back(arg[i]);
    }
  }
  out.push_back(L'"');
  return out;
}
#endif

struct ExecResult {
  bool launched = false;
  bool timed_out = false;
  bool stdout_truncated = false;
  int exit_code = -1;
  std::string stdout_buf;
  std::string stderr_buf;
};

ExecResult RunSolverSubprocess(const std::filesystem::path& exe,
                               const std::vector<std::filesystem::path>& file_args,
                               const std::vector<std::string>& extra_flags,
                               const std::filesystem::path& working_dir, std::uint32_t timeout_ms,
                               std::size_t max_output_bytes) {
  ExecResult res;
#if RF_PAL_WINDOWS
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE out_rd = nullptr;
  HANDLE out_wr = nullptr;
  HANDLE err_rd = nullptr;
  HANDLE err_wr = nullptr;
  if (!::CreatePipe(&out_rd, &out_wr, &sa, 0)) {
    return res;
  }
  if (!::CreatePipe(&err_rd, &err_wr, &sa, 0)) {
    ::CloseHandle(out_rd);
    ::CloseHandle(out_wr);
    return res;
  }
  ::SetHandleInformation(out_rd, HANDLE_FLAG_INHERIT, 0);
  ::SetHandleInformation(err_rd, HANDLE_FLAG_INHERIT, 0);

  std::wstring cmdline = QuoteWinArg(exe.wstring());
  for (const auto& fl : extra_flags) {
    cmdline.push_back(L' ');
    cmdline += QuoteWinArg(pal::Utf8ToPath(fl).wstring());
  }
  for (const auto& fa : file_args) {
    cmdline.push_back(L' ');
    cmdline += QuoteWinArg(fa.wstring());
  }

  HANDLE null_in = ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                 OPEN_EXISTING, 0, nullptr);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = out_wr;
  si.hStdError = err_wr;
  si.hStdInput = (null_in != INVALID_HANDLE_VALUE) ? null_in : nullptr;

  PROCESS_INFORMATION pi{};
  const wchar_t* cwd_ptr = working_dir.empty() ? nullptr : working_dir.c_str();
  const BOOL ok = ::CreateProcessW(exe.c_str(), cmdline.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW, nullptr, cwd_ptr, &si, &pi);
  ::CloseHandle(out_wr);
  ::CloseHandle(err_wr);
  if (null_in != INVALID_HANDLE_VALUE) {
    ::CloseHandle(null_in);
  }
  if (!ok) {
    ::CloseHandle(out_rd);
    ::CloseHandle(err_rd);
    return res;
  }
  res.launched = true;

  auto drain_win = [](HANDLE h, std::string& dst, std::size_t cap, bool* trunc) {
    char tmp[4096];
    DWORD got = 0;
    while (::ReadFile(h, tmp, sizeof(tmp), &got, nullptr) && got > 0) {
      if (dst.size() < cap) {
        const std::size_t keep = std::min<std::size_t>(got, cap - dst.size());
        dst.append(tmp, keep);
        if (keep < got && trunc != nullptr) {
          *trunc = true;
        }
      } else if (trunc != nullptr) {
        *trunc = true;
      }
    }
  };
  std::string out_s;
  std::string err_s;
  bool out_trunc = false;
  std::thread out_reader(drain_win, out_rd, std::ref(out_s), max_output_bytes, &out_trunc);
  std::thread err_reader(drain_win, err_rd, std::ref(err_s), max_output_bytes, nullptr);

  const DWORD wait_rc = ::WaitForSingleObject(pi.hProcess, timeout_ms);
  if (wait_rc == WAIT_TIMEOUT) {
    res.timed_out = true;
    ::TerminateProcess(pi.hProcess, 124);
    ::WaitForSingleObject(pi.hProcess, 2000);
  }
  DWORD ec = 1;
  ::GetExitCodeProcess(pi.hProcess, &ec);
  res.exit_code = static_cast<int>(ec);
  ::CloseHandle(pi.hThread);
  ::CloseHandle(pi.hProcess);
  // Join reader threads strictly BEFORE closing pipe read handles (zero handle-reuse race).
  out_reader.join();
  err_reader.join();
  ::CloseHandle(out_rd);
  ::CloseHandle(err_rd);
  res.stdout_truncated = out_trunc;
  res.stdout_buf = std::move(out_s);
  res.stderr_buf = std::move(err_s);
  return res;
#else
  int out_fd[2] = {-1, -1};
  int err_fd[2] = {-1, -1};
  if (::pipe(out_fd) != 0) {
    return res;
  }
  if (::pipe(err_fd) != 0) {
    ::close(out_fd[0]);
    ::close(out_fd[1]);
    return res;
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(out_fd[0]);
    ::close(out_fd[1]);
    ::close(err_fd[0]);
    ::close(err_fd[1]);
    return res;
  }
  if (pid == 0) {
    ::setpgid(0, 0);
    if (!working_dir.empty() && ::chdir(working_dir.c_str()) != 0) {
      _exit(126);
    }
    const int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::close(devnull);
    }
    ::dup2(out_fd[1], STDOUT_FILENO);
    ::dup2(err_fd[1], STDERR_FILENO);
    ::close(out_fd[0]);
    ::close(out_fd[1]);
    ::close(err_fd[0]);
    ::close(err_fd[1]);
    std::vector<std::string> argv_s;
    argv_s.push_back(exe.string());
    for (const auto& fl : extra_flags) {
      argv_s.push_back(fl);
    }
    for (const auto& fa : file_args) {
      argv_s.push_back(fa.string());
    }
    std::vector<char*> argv_p;
    argv_p.reserve(argv_s.size() + 1U);
    for (auto& a : argv_s) {
      argv_p.push_back(a.data());
    }
    argv_p.push_back(nullptr);
    ::execv(exe.c_str(), argv_p.data());
    _exit(127);
  }
  ::close(out_fd[1]);
  ::close(err_fd[1]);
  res.launched = true;
  auto drain_posix = [](int fd, std::string& dst, std::size_t cap, bool* trunc) {
    char tmp[4096];
    for (;;) {
      const ssize_t got = ::read(fd, tmp, sizeof(tmp));
      if (got < 0 && errno == EINTR) {
        continue;
      }
      if (got <= 0) {
        break;
      }
      const std::size_t n = static_cast<std::size_t>(got);
      if (dst.size() < cap) {
        const std::size_t keep = std::min<std::size_t>(n, cap - dst.size());
        dst.append(tmp, keep);
        if (keep < n && trunc != nullptr) {
          *trunc = true;
        }
      } else if (trunc != nullptr) {
        *trunc = true;
      }
    }
  };
  std::string out_s;
  std::string err_s;
  bool out_trunc = false;
  std::thread out_reader(drain_posix, out_fd[0], std::ref(out_s), max_output_bytes, &out_trunc);
  std::thread err_reader(drain_posix, err_fd[0], std::ref(err_s), max_output_bytes, nullptr);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  int status = 0;
  for (;;) {
    const pid_t w = ::waitpid(pid, &status, WNOHANG);
    if (w == pid) {
      break;
    }
    if (w < 0 && errno != EINTR) {
      break;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      res.timed_out = true;
      ::kill(-pid, SIGKILL);
      while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
      }
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  // Join reader threads strictly BEFORE closing pipe read fds (zero fd-reuse race).
  out_reader.join();
  err_reader.join();
  ::close(out_fd[0]);
  ::close(err_fd[0]);
  res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
  res.stdout_truncated = out_trunc;
  res.stdout_buf = std::move(out_s);
  res.stderr_buf = std::move(err_s);
  return res;
#endif
}

std::optional<std::filesystem::path> CreateExclusiveTempDir(Diagnostic& error) {
  std::error_code ec;
  const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
  if (ec) {
    error = {"temp_dir_failed", "failed to resolve temp directory", 0U, 0U, 0U};
    return std::nullopt;
  }
#if RF_PAL_WINDOWS
  for (std::uint64_t attempt = 0ULL; attempt < 64ULL; ++attempt) {
    const std::filesystem::path cand =
        base / ("rf_prove_" + std::to_string(pal::CurrentProcessId()) + "_" +
                std::to_string(pal::MonotonicTimeNs()) + "_" + std::to_string(attempt));
    if (::CreateDirectoryW(cand.c_str(), nullptr)) {
      return cand;
    }
    if (::GetLastError() != ERROR_ALREADY_EXISTS) {
      break;
    }
  }
  error = {"temp_dir_failed", "failed to create exclusive temp directory", 0U, 0U, 0U};
  return std::nullopt;
#else
  std::string tmpl = (base / "rf_prove_XXXXXX").string();
  if (::mkdtemp(tmpl.data()) == nullptr) {
    error = {"temp_dir_failed", "mkdtemp failed", 0U, 0U, 0U};
    return std::nullopt;
  }
  (void)::chmod(tmpl.c_str(), 0700);
  return std::filesystem::path(tmpl);
#endif
}

bool HasExactStandaloneLine(std::string_view stdout_text, std::string_view target) noexcept {
  std::size_t pos = 0U;
  while (pos < stdout_text.size()) {
    const std::size_t nl = stdout_text.find('\n', pos);
    const std::size_t end = (nl == std::string_view::npos) ? stdout_text.size() : nl;
    std::string_view ln = stdout_text.substr(pos, end - pos);
    while (!ln.empty() && (ln.front() == ' ' || ln.front() == '\t' || ln.front() == '\r')) {
      ln.remove_prefix(1U);
    }
    while (!ln.empty() && (ln.back() == ' ' || ln.back() == '\t' || ln.back() == '\r')) {
      ln.remove_suffix(1U);
    }
    if (ln == target) {
      return true;
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1U;
  }
  return false;
}

struct ScopedDir {
  std::filesystem::path dir;
  explicit ScopedDir(const std::filesystem::path& p) : dir(p) {}
  ~ScopedDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

bool IsBlankOnly(std::string_view s) noexcept {
  for (const char ch : s) {
    if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
      return false;
    }
  }
  return true;
}

bool HasUnexpectedSectionHeader(std::string_view body) noexcept {
  std::size_t pos = 0U;
  while (pos < body.size()) {
    const std::size_t nl = body.find('\n', pos);
    const std::size_t end = (nl == std::string_view::npos) ? body.size() : nl;
    std::string_view ln = body.substr(pos, end - pos);
    if (!ln.empty() && ln.back() == '\r') {
      ln.remove_suffix(1U);
    }
    if (ln.size() >= 9U && ln.starts_with("=== ") && ln.ends_with(" ===")) {
      return true;
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1U;
  }
  return false;
}

bool IsWindowsReservedName(std::string_view name) noexcept {
  std::string up;
  up.reserve(name.size());
  for (const char c : name) {
    up.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
  }
  if (up == "CON" || up == "PRN" || up == "AUX" || up == "NUL" || up == "CONIN$" ||
      up == "CONOUT$" || up == "CLOCK$") {
    return true;
  }
  if (up.size() == 4U && (up.starts_with("COM") || up.starts_with("LPT")) && up[3] >= '0' &&
      up[3] <= '9') {
    return true;
  }
  return false;
}

bool ExtractTlaModuleName(std::string_view tla_module, std::string& out_name) {
  std::size_t pos = 0U;
  std::string found;
  while (pos < tla_module.size()) {
    const std::size_t nl = tla_module.find('\n', pos);
    const std::size_t end = (nl == std::string_view::npos) ? tla_module.size() : nl;
    std::string_view ln = tla_module.substr(pos, end - pos);
    if (!ln.empty() && ln.back() == '\r') {
      ln.remove_suffix(1U);
    }
    if (ln.starts_with("---- MODULE ") && ln.ends_with(" ----") && ln.size() > 17U) {
      if (!found.empty()) {
        return false;  // Duplicate MODULE header in one file.
      }
      const std::string_view nm = ln.substr(12U, ln.size() - 17U);
      if (nm.empty() || nm.size() > 128U) {
        return false;
      }
      for (std::size_t i = 0U; i < nm.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(nm[i]);
        const bool ok_first = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_';
        const bool ok_rest = ok_first || (ch >= '0' && ch <= '9');
        if (i == 0U ? !ok_first : !ok_rest) {
          return false;
        }
      }
      if (IsWindowsReservedName(nm)) {
        return false;
      }
      found.assign(nm);
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1U;
  }
  if (found.empty()) {
    return false;
  }
  out_name = std::move(found);
  return true;
}

}  // namespace

Verdict SplitAndValidateTlaExportChunk(std::string_view tla_text, TlaBundleParts& out_parts,
                                       Diagnostic& error) {
  out_parts = TlaBundleParts{};
  constexpr std::string_view kHdrNdjson = "=== trace.ndjson ===\n";
  constexpr std::string_view kHdrTla = "=== TraceSpec.tla ===\n";
  constexpr std::string_view kHdrCfg = "=== TraceSpec.cfg ===\n";

  const std::size_t p_nd = tla_text.find(kHdrNdjson);
  const std::size_t p_tla = tla_text.find(kHdrTla);
  const std::size_t p_cfg = tla_text.find(kHdrCfg);
  if (p_nd != 0U || p_tla == std::string_view::npos || p_cfg == std::string_view::npos ||
      !(p_nd < p_tla && p_tla < p_cfg)) {
    error = {"invalid_tla_chunk",
             "embedded TLA+ chunk must start with ordered ndjson/tla/cfg section headers", 0U, 0U,
             0U};
    return Verdict::kMalformedInput;
  }
  if (tla_text.find(kHdrNdjson, p_nd + kHdrNdjson.size()) != std::string_view::npos ||
      tla_text.find(kHdrTla, p_tla + kHdrTla.size()) != std::string_view::npos ||
      tla_text.find(kHdrCfg, p_cfg + kHdrCfg.size()) != std::string_view::npos) {
    error = {"duplicate_tla_section", "embedded TLA+ chunk contains duplicate section header", 0U,
             0U, 0U};
    return Verdict::kMalformedInput;
  }

  const std::string_view nd_part =
      tla_text.substr(p_nd + kHdrNdjson.size(), p_tla - (p_nd + kHdrNdjson.size()));
  const std::string_view tla_part =
      tla_text.substr(p_tla + kHdrTla.size(), p_cfg - (p_tla + kHdrTla.size()));
  const std::string_view cfg_part = tla_text.substr(p_cfg + kHdrCfg.size());

  if (HasUnexpectedSectionHeader(nd_part) || HasUnexpectedSectionHeader(tla_part) ||
      HasUnexpectedSectionHeader(cfg_part)) {
    error = {"unexpected_tla_section", "embedded TLA+ chunk contains unexpected section header", 0U,
             0U, 0U};
    return Verdict::kMalformedInput;
  }
  if (IsBlankOnly(tla_part) || IsBlankOnly(cfg_part)) {
    error = {"empty_tla_section", "embedded TLA+ module or config section is empty", 0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }
  std::string module_name;
  if (!ExtractTlaModuleName(tla_part, module_name)) {
    error = {"invalid_tla_module_name",
             "embedded TLA+ module must declare a single valid ASCII MODULE header", 0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }
  out_parts.module_name = std::move(module_name);
  out_parts.ndjson_trace.assign(nd_part);
  out_parts.tla_module.assign(tla_part);
  out_parts.tla_cfg.assign(cfg_part);
  return Verdict::kClean;
}

Verdict RunBundleSolverProve(const std::filesystem::path& bundle_path,
                             const SolverProveOptions& options, SolverProveResult& out_result,
                             Diagnostic& error) {
  out_result = SolverProveResult{};
  out_result.solver_requested = std::string(SolverName(options.solver));

  ProofBundleVerifyOptions vopts;
  vopts.recheck_monitor = true;
  std::vector<std::uint8_t> raw;
  Verdict v = ReadRegularFileSafe(bundle_path, vopts.limits.max_bundle_bytes, raw, error);
  if (v != Verdict::kClean) {
    return v;
  }
  // Verify and extract strictly from the SAME in-memory buffer (zero verify-then-reread TOCTOU).
  ProofBundleSummary bsum;
  v = VerifyProofBundleBytes(raw, vopts, bsum, error);
  if (v != Verdict::kClean) {
    return v;
  }
  out_result.bundle_merkle_root_hex = DigestToHex(bsum.trace_merkle_root);
  out_result.bundle_verdict = std::string(ToString(bsum.verdict));

  std::string smt_text;
  std::string tla_text;
  const bool has_embedded = ExtractEmbeddedChunks(raw, smt_text, tla_text);

  // Pick solver candidate list without shell interpolation.
  std::vector<SolverKind> candidates;
  if (options.solver == SolverKind::kAuto) {
    candidates = {SolverKind::kZ3, SolverKind::kCvc5, SolverKind::kTlc};
  } else {
    candidates = {options.solver};
  }

  std::optional<std::filesystem::path> exe_path;
  SolverKind chosen = options.solver;
  for (const SolverKind cand : candidates) {
    if (cand == SolverKind::kTlc) {
      if (auto p = FindExecutableOnPath("tlc"); p.has_value()) {
        exe_path = p;
        chosen = cand;
        break;
      }
      continue;
    }
    const std::string_view nm = (cand == SolverKind::kZ3) ? "z3" : "cvc5";
    if (auto p = FindExecutableOnPath(nm); p.has_value()) {
      exe_path = p;
      chosen = cand;
      break;
    }
  }

  if (!exe_path.has_value()) {
    // Honest unavailable status — NEVER fabricate a proof result!
    out_result.solver_available = false;
    out_result.status = "SOLVER_UNAVAILABLE";
    out_result.offline_command =
        (options.solver == SolverKind::kTlc)
            ? "replayfold export-tla <trace> --spec <spec> --out-dir tla_out && tlc TraceSpec.tla"
            : "replayfold export-smt <trace> --spec <spec> --out query.smt2 && z3 query.smt2  # or "
              "cvc5 query.smt2";
    return Verdict::kClean;
  }

  const bool wants_tla = (chosen == SolverKind::kTlc);
  if (!has_embedded || (wants_tla && tla_text.empty())) {
    out_result.status = "NO_EMBEDDED_ARTIFACT";
    out_result.offline_command =
        "replayfold export-tla <trace> --spec <spec> --out-dir tla_out && java -cp tla2tools.jar "
        "tlc2.TLC TraceSpec.tla";
    return Verdict::kClean;
  }
  if (!wants_tla && smt_text.empty()) {
    out_result.status = "NO_EMBEDDED_ARTIFACT";
    out_result.offline_command =
        "replayfold export-smt <trace> --spec <spec> --out query.smt2 && z3 query.smt2";
    return Verdict::kClean;
  }

  out_result.solver_available = true;
  out_result.solver_used = std::string(SolverName(chosen));
  const auto td_opt = CreateExclusiveTempDir(error);
  if (!td_opt.has_value()) {
    out_result.status = "ERROR";
    return Verdict::kInternalError;
  }
  ScopedDir cleanup(*td_opt);
  const std::filesystem::path& td_path = *td_opt;

  ExecResult er;
  if (chosen == SolverKind::kZ3 || chosen == SolverKind::kCvc5) {
    const std::filesystem::path smt_file = td_path / "query.smt2";
    const std::span<const std::uint8_t> bytes(
        reinterpret_cast<const std::uint8_t*>(smt_text.data()), smt_text.size());
    v = WriteBytesFileSafe(smt_file, bytes, true, error);
    if (v != Verdict::kClean) {
      out_result.status = "ERROR";
      return v;
    }
    er = RunSolverSubprocess(*exe_path, {smt_file.filename()}, {}, td_path, options.timeout_ms,
                             options.max_output_bytes);
  } else {
    // Split combined kTlaExport chunk strictly and write <ModuleName>.tla/.cfg so TLC matches the
    // declared `---- MODULE <Name> ----` header (e.g. BundleTraceSpec in existing .rfbundle v1).
    TlaBundleParts parts;
    v = SplitAndValidateTlaExportChunk(tla_text, parts, error);
    if (v != Verdict::kClean) {
      out_result.status = "ERROR";
      return v;
    }
    const std::filesystem::path nd_file = td_path / "trace.ndjson";
    const std::filesystem::path tla_file = td_path / (parts.module_name + ".tla");
    const std::filesystem::path cfg_file = td_path / (parts.module_name + ".cfg");
    v = WriteBytesFileSafe(nd_file,
                           std::span<const std::uint8_t>(
                               reinterpret_cast<const std::uint8_t*>(parts.ndjson_trace.data()),
                               parts.ndjson_trace.size()),
                           true, error);
    if (v == Verdict::kClean) {
      v = WriteBytesFileSafe(tla_file,
                             std::span<const std::uint8_t>(
                                 reinterpret_cast<const std::uint8_t*>(parts.tla_module.data()),
                                 parts.tla_module.size()),
                             true, error);
    }
    if (v == Verdict::kClean) {
      v = WriteBytesFileSafe(
          cfg_file,
          std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(parts.tla_cfg.data()),
                                        parts.tla_cfg.size()),
          true, error);
    }
    if (v != Verdict::kClean) {
      out_result.status = "ERROR";
      return v;
    }
    er = RunSolverSubprocess(*exe_path, {tla_file.filename()},
                             {"-config", cfg_file.filename().string()}, td_path, options.timeout_ms,
                             options.max_output_bytes);
  }

  out_result.exit_code = er.exit_code;
  out_result.timed_out = er.timed_out;
  const std::string combined = er.stdout_buf.empty() ? er.stderr_buf : er.stdout_buf;
  out_result.output_excerpt = combined.substr(0U, std::min<std::size_t>(combined.size(), 4096U));
  if (!er.launched) {
    out_result.status = "ERROR";
  } else if (er.timed_out) {
    out_result.status = "TIMEOUT";
  } else if (er.stdout_truncated) {
    out_result.status = "ERROR";
  } else if (er.exit_code == 0 && HasExactStandaloneLine(er.stdout_buf, "unsat")) {
    out_result.status = "PROVED_UNSAT";
  } else if (er.exit_code == 0 && HasExactStandaloneLine(er.stdout_buf, "sat")) {
    out_result.status = "COUNTEREXAMPLE_SAT";
  } else if (er.exit_code == 0) {
    out_result.status = "CHECKED_OK";
  } else {
    out_result.status = "ERROR";
  }
  return Verdict::kClean;
}

std::string SerializeSolverProveJson(const SolverProveResult& result) {
  std::ostringstream os;
  os << "{\"command\":\"prove\",\"solver_requested\":\"" << JsonEsc(result.solver_requested)
     << "\",\"solver_used\":\"" << JsonEsc(result.solver_used) << "\",\"status\":\""
     << JsonEsc(result.status)
     << "\",\"solver_available\":" << (result.solver_available ? "true" : "false")
     << ",\"timed_out\":" << (result.timed_out ? "true" : "false")
     << ",\"exit_code\":" << result.exit_code << ",\"bundle_merkle_root\":\""
     << JsonEsc(result.bundle_merkle_root_hex) << "\",\"bundle_verdict\":\""
     << JsonEsc(result.bundle_verdict) << "\",\"output_excerpt\":\""
     << JsonEsc(result.output_excerpt) << "\",\"offline_command\":\""
     << JsonEsc(result.offline_command) << "\"}";
  return os.str();
}

}  // namespace replayfold
