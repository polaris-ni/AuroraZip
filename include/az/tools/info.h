#pragma once

/// @file az/tools/info.h
/// @brief Archive facts and the comment slot (FR-TOOL-07, 01 §10, 03 §8).
///
/// `inspect` is the data source for `-i/--info` and the GUI property panel: one call gives
/// the container format, the size ledger, the entry mix and whatever comment the archive
/// carries. It reads the directory only; payloads are never decoded, so the cost is
/// proportional to the number of entries, not to the archive's size.
///
/// Comments are a zip feature. 7z has no archive-level comment field in its header format
/// and tar has no such concept, so those containers report an empty comment and refuse a
/// write with `FormatUnsupported` rather than inventing a private extension other tools
/// would not read.

#include <cstdint>
#include <string>
#include <string_view>

#include "az/error.h"
#include "az/format/archive.h"
#include "az/format/format.h"

namespace az::tools {

/// @brief Entry counts by kind.
struct EntryStats {
    std::uint64_t files = 0;
    std::uint64_t directories = 0;
    std::uint64_t links = 0;
    std::uint64_t others = 0;

    /// @brief Sum of all kinds.
    /// @return Entry count.
    [[nodiscard]] auto total() const -> std::uint64_t { return files + directories + links + others; }
};

/// @brief One archive's facts.
struct Info {
    std::string path;                            ///< the path that was opened
    format::Format format = format::Format::Unknown;
    std::int64_t file_size = -1;                 ///< bytes on disk
    format::ArchiveMeta meta;                    ///< container-level facts
    EntryStats entries;                          ///< listing breakdown
};

/// @brief Read one archive's facts.
/// @param path Archive path (or its first volume).
/// @param format Explicit format, or Unknown to probe.
/// @return Info, or the probe/open/listing error.
[[nodiscard]] auto inspect(const std::string &path, format::Format format = format::Format::Unknown) -> Result<Info>;

/// @brief Read the archive comment.
///
/// Equivalent to `inspect(path).meta.comment`, but does not walk the entry list.
/// @param path Archive path.
/// @param format Explicit format, or Unknown to probe.
/// @return Comment bytes (may be empty), or the open error.
[[nodiscard]] auto read_comment(const std::string &path, format::Format format = format::Format::Unknown)
    -> Result<std::string>;

/// @brief Replace the archive comment in place.
///
/// Only zip supports this; the patch edits the EOCD record, so no entry is recompressed and
/// the operation is O(comment size). Volume sets are refused: the comment belongs to the
/// whole archive, and the tool layer only has the joined scratch copy.
/// @param path Archive path.
/// @param comment New comment; at most 65535 bytes.
/// @return Success, FormatUnsupported for other containers, or the io/patch error.
[[nodiscard]] auto write_comment(const std::string &path, std::string_view comment) -> Result<void>;

}  // namespace az::tools
