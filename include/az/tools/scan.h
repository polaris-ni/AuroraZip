#pragma once

/// @file az/tools/scan.h
/// @brief Optional antivirus pre-scan before extraction (FR-EXT-08, 01 §10).
///
/// The engine never links an antivirus SDK. On Windows the hook runs the locally
/// installed Microsoft Defender command line (`MpCmdRun.exe`) as a separate process,
/// with a bounded wait; on other platforms the hook reports `Unavailable` and the
/// caller continues. A scan that cannot run, times out or returns an unexpected code
/// is a warning, not an extraction blocker: FR-EXT-08 explicitly says a failed scan
/// must not stop the unpack. A positive detection is reported as `Threat`; callers
/// decide whether to warn or ask before proceeding.

#include <cstdint>
#include <string>

namespace az::tools {

/// @brief Outcome class of one advisory scan.
enum class ScanVerdict : int {
    Clean = 0,      ///< scanner ran and found nothing
    Threat,         ///< scanner reported malware (Defender exit code 2)
    Unavailable,    ///< no supported scanner on this host
    Failed,         ///< scanner ran but timed out or returned an error
};

/// @brief One scan request.
struct ScanSettings {
    /// Scanner executable. Empty means auto-detect (Defender on Windows).
    std::string command;
    /// Upper bound on the child process; 0 uses the default 60 s.
    std::uint32_t timeout_ms = 60000;
};

/// @brief Result of an advisory scan.
struct ScanResult {
    ScanVerdict verdict = ScanVerdict::Unavailable;  ///< classification
    int exit_code = -1;                              ///< child exit code, -1 when not run
    std::string scanner;                             ///< executable that was invoked
    std::string message;                             ///< ASCII detail for logs/status
};

/// @brief Locate the default scanner for this host.
/// @return UTF-8 executable path, or empty when none is installed.
[[nodiscard]] auto default_scanner() -> std::string;

/// @brief Scan one file without blocking extraction on failure.
/// @param path File to scan (UTF-8).
/// @param settings Scanner and timeout; empty command auto-detects.
/// @return Verdict plus diagnostic detail; never throws.
[[nodiscard]] auto scan_file(const std::string &path, const ScanSettings &settings = {}) -> ScanResult;

}  // namespace az::tools
