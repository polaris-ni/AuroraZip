#pragma once

/// @file az/update.h
/// @brief Archive update modes (FR-CMP-09, 01 §3.2): add / update / sync / delete / copy.
///
/// Five modes, two writing paths in the spec: zip could rewrite its tail in place, every
/// other container needs a full rewrite. This layer takes the single safe path for all of
/// them: build the new archive in a sibling temporary file and swap it in only when it is
/// complete, so an interrupted update never destroys the original.
///
/// Inputs arrive already resolved. Wildcards, @listfile and the link policy belong to
/// TASK.md T1.10; this layer sees explicit entry names, on-disk paths and (for copy)
/// source archives, which keeps the mode semantics testable on their own.
///
/// The five modes, aligned with 7-Zip:
///  - Add:    append new entries, replace same-named ones unconditionally.
///  - Update: append new entries, replace same-named ones only when the source is newer.
///  - Sync:   mirror the input set -- update, then drop entries the inputs do not cover.
///  - Delete: drop entries matching a name or a directory prefix; inputs are ignored.
///  - Copy:   merge entries coming from other archives (and plain files) into the target.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "az/error.h"
#include "az/format/archive.h"
#include "az/format/format.h"

namespace az {
class EventStream;
namespace extract {
class Control;
}
}  // namespace az

namespace az::update {

/// @brief The five update modes.
enum class Mode : std::uint8_t {
    Add = 0,  ///< create or extend; same-named entries are replaced
    Update,   ///< extend; same-named entries are replaced only when newer
    Sync,     ///< mirror the inputs: update plus delete what is missing
    Delete,   ///< remove matching entries only
    Copy,     ///< merge entries from source archives into the target
};

/// @brief One entry the caller wants to see in the target archive.
///
/// `kind` is authoritative: a Directory input carries no payload, a Symlink carries its
/// target in `link_target`. Filesystem inputs leave `from_archive` empty; Copy inputs name
/// a source archive plus the entry inside it, and their metadata comes from that entry.
struct Input {
    std::string name;                        ///< entry name inside the target archive
    std::string path;                        ///< on-disk source for files; empty for dirs
    format::EntryKind kind = format::EntryKind::File;
    std::int64_t size = -1;                  ///< on-disk size when known (sync compares it)
    std::uint64_t mtime = 0;                 ///< Unix seconds UTC
    std::uint32_t mode_bits = 0;             ///< POSIX permission bits when known
    std::uint32_t win_attributes = 0;        ///< Windows FILE_ATTRIBUTE_* when known
    std::string ntfs_acl;                    ///< self-relative SECURITY_DESCRIPTOR when known
    std::string link_target;                 ///< symlink target
    std::string from_archive;                ///< Copy: source archive path; empty = filesystem
    std::string from_name;                   ///< Copy: entry name inside `from_archive`
};

/// @brief A whole update request.
struct Request {
    Mode mode = Mode::Add;
    std::string archive;                     ///< target archive path
    format::Format format = format::Format::Unknown;  ///< Unknown = probe / extension
    std::vector<Input> inputs;               ///< Add/Update/Sync/Copy entry set
    std::vector<std::string> names;          ///< Delete set: entry names and directory prefixes
    format::CreateOptions create;            ///< codec/level/solid/threads for the rewrite
    /// Optional pause/cancel handle; checked at every read block (FR-EXT-05).
    extract::Control *control = nullptr;
    /// Optional progress stream; emits byte-based Progress/ItemDone events.
    EventStream *events = nullptr;
    std::uint64_t task_id = 0;               ///< event owner id
};

/// @brief What the rewrite actually did, for logs and tests.
struct Report {
    std::size_t added = 0;                   ///< new entries appended
    std::size_t replaced = 0;                ///< existing entries written from an input
    std::size_t kept = 0;                    ///< existing entries copied through unchanged
    std::size_t removed = 0;                 ///< entries dropped (delete / sync)
    std::uint64_t bytes_written = 0;         ///< payload bytes handed to the writer
};

/// @brief Apply one update mode to the target archive.
///
/// Reads the existing archive (when present), decides per entry whether it is kept,
/// replaced or dropped, then rewrites into `<archive>.tmp-<pid>-<n>` and atomically
/// replaces the target. On any failure the temporary file is removed and the original is
/// left untouched.
///
/// @param request Mode, target, inputs and creation options.
/// @return Counters on success; JobspecInvalid for a bad request, FormatUnsupported for a
///         single-member container (gz/xz/...), or the container's own error.
[[nodiscard]] auto apply(const Request &request) -> Result<Report>;

}  // namespace az::update
