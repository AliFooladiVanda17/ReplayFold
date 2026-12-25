#pragma once

#include "replayfold/trace.hpp"
#include "replayfold/types.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace replayfold::test {

inline int g_checks_passed = 0;
inline int g_checks_failed = 0;
inline int g_tests_passed = 0;
inline int g_tests_failed = 0;
inline int g_current_test_failures = 0;

template <typename T>
std::string FormatValue(const T& value) {
  if constexpr (std::is_same_v<std::decay_t<T>, bool>) {
    return value ? "true" : "false";
  } else if constexpr (std::is_same_v<std::decay_t<T>, Model> ||
                       std::is_same_v<std::decay_t<T>, Policy> ||
                       std::is_same_v<std::decay_t<T>, Verdict> ||
                       std::is_same_v<std::decay_t<T>, Action> ||
                       std::is_same_v<std::decay_t<T>, FaultKind>) {
    return std::string(ToString(value));
  } else if constexpr (std::is_same_v<std::decay_t<T>, std::string> ||
                       std::is_same_v<std::decay_t<T>, std::string_view>) {
    return "\"" + std::string(value) + "\"";
  } else if constexpr (std::is_convertible_v<T, std::string_view>) {
    return "\"" + std::string(std::string_view(value)) + "\"";
  } else if constexpr (requires(std::ostringstream& os, const T& v) { os << v; }) {
    std::ostringstream os;
    os << value;
    return os.str();
  } else {
    return "<unprintable>";
  }
}

inline void RecordCheckResult(bool ok, const char* file, int line, const char* expr,
                              const std::string& detail = {}) {
  if (ok) {
    ++g_checks_passed;
    return;
  }
  ++g_checks_failed;
  ++g_current_test_failures;
  std::cerr << "  FAIL " << file << ":" << line << ": " << expr;
  if (!detail.empty()) {
    std::cerr << " (" << detail << ")";
  }
  std::cerr << "\n";
}

template <typename LhsT, typename RhsT>
void CheckEqImpl(const LhsT& lhs, const RhsT& rhs, const char* file, int line, const char* lhs_expr,
                 const char* rhs_expr) {
  const bool ok = (lhs == rhs);
  if (ok) {
    ++g_checks_passed;
    return;
  }
  std::ostringstream detail;
  detail << lhs_expr << " == " << FormatValue(lhs) << ", " << rhs_expr
         << " == " << FormatValue(rhs);
  RecordCheckResult(false, file, line, "CHECK_EQ failed", detail.str());
}

template <typename LhsT, typename RhsT>
void CheckNeImpl(const LhsT& lhs, const RhsT& rhs, const char* file, int line, const char* lhs_expr,
                 const char* rhs_expr) {
  const bool ok = (lhs != rhs);
  if (ok) {
    ++g_checks_passed;
    return;
  }
  std::ostringstream detail;
  detail << lhs_expr << " == " << FormatValue(lhs) << ", " << rhs_expr
         << " == " << FormatValue(rhs);
  RecordCheckResult(false, file, line, "CHECK_NE failed", detail.str());
}

#define CHECK(expr) \
  ::replayfold::test::RecordCheckResult(static_cast<bool>(expr), __FILE__, __LINE__, #expr)
#define CHECK_TRUE(expr) CHECK(expr)
#define CHECK_FALSE(expr)                                                             \
  ::replayfold::test::RecordCheckResult(!static_cast<bool>(expr), __FILE__, __LINE__, \
                                        "!(" #expr ")")
#define CHECK_EQ(lhs, rhs) \
  ::replayfold::test::CheckEqImpl((lhs), (rhs), __FILE__, __LINE__, #lhs, #rhs)
#define CHECK_NE(lhs, rhs) \
  ::replayfold::test::CheckNeImpl((lhs), (rhs), __FILE__, __LINE__, #lhs, #rhs)

inline void RunTest(std::string_view name, const std::function<void()>& fn) {
  g_current_test_failures = 0;
  try {
    fn();
  } catch (const std::exception& ex) {
    RecordCheckResult(false, __FILE__, __LINE__, "uncaught std::exception", ex.what());
  } catch (...) {
    RecordCheckResult(false, __FILE__, __LINE__, "uncaught non-standard exception");
  }
  if (g_current_test_failures == 0) {
    ++g_tests_passed;
    std::cout << "[PASS] " << name << "\n";
  } else {
    ++g_tests_failed;
    std::cout << "[FAIL] " << name << " (" << g_current_test_failures << " failed checks)\n";
  }
}

inline int SummarizeAndExitCode(std::string_view suite_name) {
  const int total_tests = g_tests_passed + g_tests_failed;
  std::cout << "[SUMMARY] " << suite_name << ": " << g_tests_passed << "/" << total_tests
            << " tests passed, " << g_tests_failed << " failed (" << g_checks_passed
            << " checks passed, " << g_checks_failed << " checks failed)\n";
  if (total_tests == 0 || g_tests_failed > 0 || g_checks_failed > 0) {
    return 1;
  }
  return 0;
}

class ScopedTempDir {
public:
  explicit ScopedTempDir(std::string_view prefix) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
#ifdef _WIN32
    const auto pid = static_cast<std::uint64_t>(_getpid());
#else
    const auto pid = static_cast<std::uint64_t>(getpid());
#endif
    static std::atomic<std::uint64_t> counter{0ULL};
    const std::uint64_t id = counter.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
    path_ = std::filesystem::temp_directory_path() /
            (std::string(prefix) + "-" + std::to_string(pid) + "-" + std::to_string(now) + "-" +
             std::to_string(id));
    std::error_code ec;
    std::filesystem::create_directories(path_, ec);
  }

  ScopedTempDir(const ScopedTempDir&) = delete;
  ScopedTempDir& operator=(const ScopedTempDir&) = delete;

  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }

private:
  std::filesystem::path path_;
};

// Minimal strict helper for verifying JSON objects contain no bare CR and only LF.
inline bool HasBareCr(std::string_view text) noexcept {
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r') {
      return true;
    }
  }
  return false;
}

}  // namespace replayfold::test
