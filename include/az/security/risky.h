// SPDX-License-Identifier: MIT
//
// Risky-entry scan (SPEC.md FR-SEC-08, codespec 05 §5).
//
// "Risky" means: opening the entry would execute code or attach behaviour without the
// user seeing contents first — an .exe, a .lnk, a .ps1, ... The scan is advisory: it
// never decides on its own that an archive must not be unpacked, it produces the list a
// caller shows before extracting (GUI dialog: continue / exclude these entries).
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace az::security {

/// @brief What counts as risky for one task.
///
/// The builtin list is always the base; `extra` adds entries and `allowed` removes them,
/// so a user can both widen and narrow the net from the settings page (05 §5).
struct RiskyPolicy {
    bool warn = true;                    ///< false disables the scan entirely
    bool skip = false;                   ///< extractors drop risky entries instead of warning
    std::vector<std::string> extra;      ///< normalized extensions to add (no dot, lowercase)
    std::vector<std::string> allowed;    ///< normalized extensions to exempt
};

/// @brief Extensions the product ships with (no dot, lowercase).
/// @return Static list; includes scripts, installers, shortcuts, and shell-adjacent types.
auto builtin_risky_extensions() -> const std::vector<std::string> &;

/// @brief Normalize one list entry the way a user might type it.
///
/// Accepts `exe`, `.exe`, `*.EXE`, `*.exe`, and comma-free fragments; drops windows-invalid
/// padding. An entry that does not look like an extension normalizes to an empty string.
/// @param entry Raw text from settings or a config file.
/// @return Lowercase extension without dot, or empty when unusable.
auto normalize_extension(std::string_view entry) -> std::string;

/// @brief Split a comma/semicolon/whitespace separated extension list.
/// @param text e.g. "exe, .scr; *.ps1".
/// @return Normalized, de-duplicated, order-preserving extensions (empty ones dropped).
auto parse_extension_list(std::string_view text) -> std::vector<std::string>;

/// @brief Extension of an archive entry path, Windows-style.
///
/// Strips directories, an alternate-data-stream suffix and trailing dots/spaces (both are
/// ignored by the Windows loader, so `evil.exe.` must still be caught), then lowercases.
/// @param entry_path Path as stored in the archive.
/// @return Extension without dot; empty for names without one.
auto extension_of(std::string_view entry_path) -> std::string;

/// @brief Decide whether one entry would be flagged.
/// @param entry_path Path as stored in the archive.
/// @param policy Builtin list plus user adjustments; `policy.warn == false` returns false.
/// @return true when the entry's extension is risky and not exempted.
auto is_risky(std::string_view entry_path, const RiskyPolicy &policy) -> bool;

/// @brief Keep only the entries worth warning about, in order.
/// @param paths Entry paths (directories are passed in too; they have no extension).
/// @param policy Scan policy.
/// @return Flagged paths, de-duplicated.
auto flagged(const std::vector<std::string> &paths, const RiskyPolicy &policy) -> std::vector<std::string>;

}  // namespace az::security
