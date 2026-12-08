/// @file src/cli/listfiles.h
/// @brief `@listfile` expansion for CLI positional inputs (FR-CLI-05, 02 §4).

#pragma once

#include <string>
#include <vector>

#include "az/error.h"

namespace az::cli {

/// @brief Replace every `@path` input with the entries of that list file.
///
/// Expansion is one level: entries of a list file are treated as literal paths even
/// when they start with `@`, so a malformed file cannot recurse. File order and the
/// order of non-list inputs are preserved; encoding detection belongs to
/// `az::fs::read_list_file`.
/// @param inputs Input paths as parsed from argv; rewritten in place.
/// @return Success, or the list file's error (I/O or encoding) unchanged.
auto expand_listfiles(std::vector<std::string> &inputs) -> Result<void>;

}  // namespace az::cli
