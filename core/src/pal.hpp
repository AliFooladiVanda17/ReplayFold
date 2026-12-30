#pragma once

// Internal Platform Abstraction Layer (PAL) for ReplayFold core & C ABI wrapper.
// Never included from public headers under core/include/replayfold/ or sdk/*/include/replayfold/.

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#if defined(_WIN32)
#define RF_PAL_WINDOWS 1
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#define RF_PAL_WINDOWS 0
#include <time.h>
#include <unistd.h>
#endif

namespace replayfold::pal {

// Strict byte-shift little-endian codecs (endian-independent, zero unaligned UB).
inline std::uint16_t ReadLe16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>(
      static_cast<std::uint16_t>(p[0]) |
      static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8U));
}

inline std::uint32_t ReadLe32(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U) |
         (static_cast<std::uint32_t>(p[2]) << 16U) | (static_cast<std::uint32_t>(p[3]) << 24U);
}

inline std::uint64_t ReadLe64(const std::uint8_t* p) noexcept {
  return static_cast<std::uint64_t>(ReadLe32(p)) |
         (static_cast<std::uint64_t>(ReadLe32(p + 4U)) << 32U);
}

inline void WriteLe16(std::uint8_t* p, std::uint16_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v & 0xFFU);
  p[1] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
}

inline void WriteLe32(std::uint8_t* p, std::uint32_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v & 0xFFU);
  p[1] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
  p[2] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
  p[3] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
}

inline void WriteLe64(std::uint8_t* p, std::uint64_t v) noexcept {
  WriteLe32(p, static_cast<std::uint32_t>(v & 0xFFFFFFFFULL));
  WriteLe32(p + 4U, static_cast<std::uint32_t>((v >> 32U) & 0xFFFFFFFFULL));
}

inline std::uint64_t CurrentProcessId() noexcept {
#if RF_PAL_WINDOWS
  return static_cast<std::uint64_t>(::GetCurrentProcessId());
#else
  return static_cast<std::uint64_t>(::getpid());
#endif
}

inline std::uint64_t MonotonicTimeNs() noexcept {
#if RF_PAL_WINDOWS
  LARGE_INTEGER freq{};
  LARGE_INTEGER counter{};
  if (::QueryPerformanceFrequency(&freq) && ::QueryPerformanceCounter(&counter) &&
      freq.QuadPart > 0 && counter.QuadPart >= 0) {
    const std::uint64_t q = static_cast<std::uint64_t>(counter.QuadPart / freq.QuadPart);
    const std::uint64_t r = static_cast<std::uint64_t>(counter.QuadPart % freq.QuadPart);
    return q * 1000000000ULL + (r * 1000000000ULL) / static_cast<std::uint64_t>(freq.QuadPart);
  }
  return 0ULL;
#else
  struct timespec ts = {};
  if (::clock_gettime(CLOCK_MONOTONIC, &ts) == 0 && ts.tv_sec >= 0 && ts.tv_nsec >= 0) {
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL +
           static_cast<std::uint64_t>(ts.tv_nsec);
  }
  return 0ULL;
#endif
}

// Saves and restores errno (and Win32 GetLastError() on Windows).
class ErrnoGleGuard {
public:
  ErrnoGleGuard() noexcept
      : saved_errno_(errno)
#if RF_PAL_WINDOWS
        ,
        saved_gle_(::GetLastError())
#endif
  {
  }

  ~ErrnoGleGuard() noexcept {
    errno = saved_errno_;
#if RF_PAL_WINDOWS
    ::SetLastError(saved_gle_);
#endif
  }

  ErrnoGleGuard(const ErrnoGleGuard&) = delete;
  ErrnoGleGuard& operator=(const ErrnoGleGuard&) = delete;

private:
  int saved_errno_;
#if RF_PAL_WINDOWS
  DWORD saved_gle_;
#endif
};

// Converts a UTF-8 byte view to std::filesystem::path without char8_t strict-aliasing UB.
inline std::filesystem::path Utf8ToPath(std::string_view utf8) {
  std::u8string u8;
  u8.reserve(utf8.size());
  for (char ch : utf8) {
    u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(ch)));
  }
  return std::filesystem::path(u8);
}

// Formats a filesystem path as UTF-8 without throwing on unpaired Windows UTF-16 surrogates.
inline std::string PathToUtf8Safe(const std::filesystem::path& path) {
  try {
    const std::u8string u8 = path.u8string();
    std::string out;
    out.reserve(u8.size());
    for (char8_t ch : u8) {
      out.push_back(static_cast<char>(static_cast<unsigned char>(ch)));
    }
    return out;
  } catch (...) {
#if RF_PAL_WINDOWS
    const std::wstring& w = path.native();
    if (w.empty()) {
      return {};
    }
    const int need = ::WideCharToMultiByte(CP_UTF8, 0U, w.data(), static_cast<int>(w.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (need > 0) {
      std::string out(static_cast<std::size_t>(need), '\0');
      (void)::WideCharToMultiByte(CP_UTF8, 0U, w.data(), static_cast<int>(w.size()), out.data(),
                                  need, nullptr, nullptr);
      return out;
    }
#endif
    return "<non-utf8-path>";
  }
}

}  // namespace replayfold::pal
