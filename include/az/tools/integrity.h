#pragma once

/// @file az/tools/integrity.h
/// @brief Whole-archive integrity test (FR-TOOL-03, 01 §10): decode everything, write nothing.
///
/// The difference between `-t` and extraction is the destination: this path drains each
/// entry into a discard counter, so a damaged payload surfaces as a checksum error without
/// a single byte reaching the disk. Failures are per entry and indexed, which is what both
/// the CLI report and the GUI's "which file is broken" list need.
///
/// What counts as verified: every entry the container gives a checksum for ends with
/// `DecompressSink::finish()`, which is where zip/7z/tar validate their CRC; the decoded
/// byte count is compared with the declared size as an independent check. Entries without
/// a checksum (some tar members, containers with no CRC) are counted as checked-by-size
/// only, which the report states honestly through `unchecksummed`.
///
/// Volumes: a `.001` set is joined into the task temp directory first, exactly like
/// extraction (TASK.md T1.13 owns that path), because readers still open one file.

#include <cstdint>
#include <string>
#include <vector>

#include "az/crypto/password.h"
#include "az/error.h"
#include "az/events.h"
#include "az/extract.h"
#include "az/format/format.h"

namespace az::tools {

/// @brief One integrity run.
struct TestRequest {
    std::string archive;                             ///< archive path (UTF-8), or its `.001` part
    format::Format format = format::Format::Unknown; ///< Unknown = probe the bytes
    PasswordRef password = nullptr;                  ///< decryption (T2.1 fills this in)
    extract::Control *control = nullptr;             ///< optional pause/cancel handle
    EventStream *events = nullptr;                   ///< optional progress stream
    std::uint64_t task_id = 0;                       ///< event owner id
};

/// @brief One entry that failed verification.
struct TestFailure {
    std::uint64_t index = 0;         ///< entry ordinal in the archive listing
    std::string entry;               ///< entry name as stored (UTF-8)
    AzErrorCode code = AzErrorCode::Unknown;
    std::string message;             ///< ASCII-safe detail from the reader
};

/// @brief What `-t` found.
struct TestReport {
    format::Format format = format::Format::Unknown;
    std::uint64_t entries = 0;        ///< entries in the listing
    std::uint64_t checked = 0;        ///< payloads fully decoded
    std::uint64_t unchecksummed = 0;  ///< files with no container checksum (size-only check)
    std::uint64_t bytes = 0;          ///< plaintext bytes decoded
    std::vector<TestFailure> failures;
    bool cancelled = false;

    /// @brief Whether everything verified.
    /// @return true with no failures and no cancellation.
    [[nodiscard]] auto ok() const -> bool { return failures.empty() && !cancelled; }
};

/// @brief Decode every entry and verify it.
///
/// Directory and link entries are not decoded: a container that stores a payload for them
/// is unusual enough that a failure there would be noise, and the sizes they declare are
/// not payload sizes. A per-entry failure never aborts the run (best-effort, FR-EXT-07);
/// an archive that cannot be listed fails the call.
///
/// @param request Archive, optional password/control/events.
/// @return Report (possibly with failures), or the archive-level error.
[[nodiscard]] auto test(const TestRequest &request) -> Result<TestReport>;

}  // namespace az::tools
