/// @file src/gui/archive_io.h
/// @brief GUI-side archive reads: enumerate entries for the list, and
/// materialise dragged
///        entries on disk (03-gui.md §3/§4, TASK.md T5.7).
///
/// Both calls go through the C ABI (`az_archive_list` / `az_archive_extract`)
/// and never touch engine headers, so the front-end keeps invariant I-2. They
/// are synchronous and thread-safe: the GUI runs them on a worker (`au::async`)
/// while the frame loop keeps painting, and only the result crosses back to the
/// main thread.
#pragma once

#include <string>
#include <vector>

#include "az/crypto/password.h"
#include "gui/entry_index.h"

namespace azgui {

/// @brief Outcome of one listing attempt.
struct ArchiveListResult {
    std::vector<EntryInfo> entries;  ///< entries in archive order (empty on failure)
    std::string error;  ///< human-readable failure text; empty on success
    int status = 0;  ///< az_status value (0 = AZ_OK)
    int code = 0;  ///< az::AzErrorCode value from `az_last_error` (0 = unknown)
};

/// @brief Enumerate one archive through `az_archive_list`.
/// @param path Archive path (UTF-8, may be a first volume).
/// @param password Optional secret for header-encrypted containers.
/// @return Entries plus a failure description; never throws.
[[nodiscard]] auto list_archive(const std::string &path, const az::SecureBuffer *password) -> ArchiveListResult;

/// @brief Outcome of one drag-out materialisation.
struct ArchiveExtractResult {
    bool ok = false;  ///< every named entry landed on disk
    int status = 0;  ///< az_status value (0 = AZ_OK, 1 = partial)
    std::string error;  ///< failure text; empty when ok
};

/// @brief Extract the named entries under `out_dir` through
/// `az_archive_extract`.
///
/// Directory names select their subtree, so a dragged folder brings its
/// contents.
/// @param archive Archive path (UTF-8).
/// @param out_dir Destination directory (created when missing).
/// @param names Entry names exactly as `list_archive` reported them.
/// @param password Optional secret for encrypted payloads.
/// @return What the engine reported, plus a failure description.
[[nodiscard]] auto extract_entries(const std::string &archive, const std::string &out_dir,
                                   const std::vector<std::string> &names, const az::SecureBuffer *password)
    -> ArchiveExtractResult;

}  // namespace azgui
