#pragma once

/// @file az/io/archive.h
/// @brief Open one archive for reading, joining volume sets on the way (01 §6/§8).
///
/// Both the extraction path and the integrity test start the same way: a `.001` set (or a
/// base name) has to become one seekable file, the bytes have to be classified, and the
/// registry has to hand back a reader. Keeping that sequence in one place means `-t` and
/// `-x` cannot disagree about which parts belong to the archive or which format it is.

#include <cstdint>
#include <memory>
#include <string>

#include "az/error.h"
#include "az/format/archive.h"
#include "az/format/format.h"
#include "az/io/tempdir.h"

namespace az::io {

/// @brief A reader plus everything it needs to stay alive.
struct OpenedArchive {
    std::unique_ptr<format::IArchiveReader> reader;
    format::Format format = format::Format::Unknown;  ///< resolved container
    std::string path;                                 ///< the path the reader opened
    /// Scratch directory holding the joined file; null when no join happened. Must outlive
    /// `reader`, which is why it lives here instead of in the caller.
    std::unique_ptr<TempDir> joined;
};

/// @brief Discover, join and open one archive.
/// @param archive Path to the archive or to its first volume.
/// @param format Explicit format, or Unknown to probe the first bytes.
/// @param task_id Owner id used to name the task temp directory when joining.
/// @param recover_index Ask the container to rebuild a damaged index (repair only, FR-TOOL-04).
/// @return Reader bundle, or the io/probe/open error.
[[nodiscard]] auto open_archive(const std::string &archive, format::Format format = format::Format::Unknown,
                                std::uint64_t task_id = 0, bool recover_index = false,
                                PasswordRef password = nullptr) -> Result<OpenedArchive>;

}  // namespace az::io
