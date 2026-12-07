#pragma once

/// @file az/fs/listfile.h
/// @brief `@listfile` parsing for batch inputs (FR-CMP-11, 02 §4).
///
/// The CLI hands any positional value starting with `@` here. Encoding is detected, not
/// guessed away: a BOM always wins (UTF-8, UTF-16LE, UTF-16BE); without one the bytes are
/// tried as strict UTF-8 first and fall back to the system ANSI code page, so both a
/// modern editor's default file and an old ANSI list load without extra switches.
///
/// The 10 万行 ≤ 2 s requirement is met by decoding the whole file once and scanning it
/// byte-wise; no per-line allocation or regex pass.

#include <cstddef>
#include <string>
#include <vector>

#include "az/error.h"

namespace az::fs {

/// @brief One parsed list file.
struct ListFile {
    std::vector<std::string> paths;  ///< UTF-8 entries, file order preserved
    std::string encoding;            ///< detected label: utf-8-bom / utf-16le / utf-16be / utf-8 / ansi
    std::size_t lines = 0;           ///< non-empty lines kept
};

/// @brief Read and decode an `@listfile`.
///
/// Rules: one path per line, CR/LF/CRLF all accepted, empty lines skipped, no quote or
/// comment syntax (a name may contain spaces and `#` verbatim). Relative paths stay
/// relative -- the caller resolves them against its base directory.
///
/// @param path List file path.
/// @return Parsed paths, or IoDiskFull when the file cannot be read (the engine's file
///         access convention) / JobspecInvalid for an undecodable byte sequence.
[[nodiscard]] auto read_list_file(const std::string &path) -> Result<ListFile>;

}  // namespace az::fs
