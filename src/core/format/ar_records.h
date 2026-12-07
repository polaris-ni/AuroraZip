#pragma once

/// @file src/core/format/ar_records.h
/// @brief Engine-internal `ar` reader entry point shared by the `ar` and `deb` containers.
///
/// A `.deb` **is** an `ar` archive with three well-known members, so both format rows read
/// the same bytes through one parser: `ar.cpp` owns the grammar and registers `Format::Ar`,
/// `deb.cpp` registers `Format::Deb` and asks this factory for a reader that reports the
/// `.deb` identity. Keeping one parser means GNU `//` tables, BSD `#1/` names, the symbol
/// table skip and the size/padding accounting cannot disagree between the two rows.

#include "az/format/archive.h"
#include "az/format/format.h"

namespace az::format::ar {

/// @brief Open an `ar` archive and label its metadata as `format`.
/// @param options Path and open flags from the registry.
/// @param format Which row this reader serves (`Format::Ar` or `Format::Deb`).
/// @return Reader, or the parse error from the member walk.
auto open_archive(const OpenOptions &options, Format format) -> Result<std::unique_ptr<IArchiveReader>>;

}  // namespace az::format::ar
