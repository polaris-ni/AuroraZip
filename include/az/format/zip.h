#pragma once

/// @file az/format/zip.h
/// @brief zip-only operations that are not part of the generic container interface.
///
/// The archive comment (FR-TOOL-07) lives in the EOCD record, so editing it is a
/// format-specific in-place patch rather than a rewrite; keeping the function here means
/// the tool layer does not have to know zip's record layout.

#include <string>
#include <string_view>

#include "az/error.h"

namespace az::format::zip {

/// @brief Replace the archive comment in place (no recompression, no rewrite).
///
/// The EOCD record must be the last structure in the file, which is what every writer
/// produces; a file with trailing bytes after the comment is rejected rather than patched,
/// because appending a longer comment would then overwrite whatever follows.
///
/// @param path UTF-8 path to a zip archive.
/// @param comment New comment; at most 65535 bytes, stored verbatim.
/// @return Success, JobspecInvalid for an oversized comment, FormatCorrupt when no EOCD is
///         at the end of the file, or the io error.
[[nodiscard]] auto set_comment(const std::string &path, std::string_view comment) -> Result<void>;

}  // namespace az::format::zip
