#pragma once

/// @file az/fs/sanitize.h
/// @brief Single-point archive path sanitising (FR-SEC-03, invariant I-5, 05 §3).
///
/// Every name an archive can turn into a write goes through `sanitize_path`, and every
/// name an update writes back into an archive goes through the same function with an
/// empty destination root. The rules are intentionally lexical first: `..`, absolute
/// paths, drive prefixes, UNC forms and NTFS alternate data streams are rejected before
/// the filesystem is touched. Only then is the joined target resolved and compared with
/// the resolved root, so a pre-existing junction/symlink cannot redirect a write outside
/// the extraction directory.

#include <filesystem>
#include <string>
#include <string_view>

#include "az/error.h"

namespace az::fs {

/// @brief A validated archive name and the destination it may be written to.
struct SafePath {
    std::string name;                ///< normalised relative name, '/' separators, UTF-8
    std::filesystem::path full;      ///< `root / name`; equals `name` when root is empty
};

/// @brief Validate an archive entry name and resolve its destination.
///
/// `dest_root` is the extraction root for reads, or empty when validating a name that
/// will be stored back into an archive (update/add flows).
/// @param dest_root Destination root in UTF-8; empty means "name only".
/// @param entry_name Raw entry name from an archive or the caller.
/// @return Normalised name plus full path, or `PathEscapeDetected` for every refused form.
[[nodiscard]] auto sanitize_path(std::string_view dest_root, std::string_view entry_name)
    -> Result<SafePath>;

/// @brief Whether a symlink target would leave the directory it is created in.
///
/// Absolute paths, drive prefixes, UNC forms and a `..` that climbs above the creation
/// directory are escapes. A target that stays inside (`a/../b`) is allowed.
/// @param link_target Raw symlink target text.
/// @return true when the target must be refused.
[[nodiscard]] auto link_target_escapes(std::string_view link_target) -> bool;

}  // namespace az::fs
