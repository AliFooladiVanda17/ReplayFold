#pragma once

#include "replayfold/types.hpp"

#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace replayfold {

// Handle-based regular-file reader (rejects symlinks/reparse points and directories
// without a stat-then-open TOCTOU window).
Verdict ReadRegularFileSafe(const std::filesystem::path& path, std::uint64_t max_bytes,
                            std::vector<std::uint8_t>& out_bytes, Diagnostic& error);

// Atomic temp-file-and-rename writer (rejects symlinks/reparse points, enforces
// no-clobber when force_overwrite is false, never leaves partial target files).
Verdict WriteBytesFileSafe(const std::filesystem::path& path, std::span<const std::uint8_t> bytes,
                           bool force_overwrite, Diagnostic& error);

// Checks that dir_path exists as a real non-symlink/non-reparse-point directory
// (creating it if absent).
Verdict EnsureRealDirectorySafe(const std::filesystem::path& dir_path, Diagnostic& error);

}  // namespace replayfold
