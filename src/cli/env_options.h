#pragma once

/// @file src/cli/env_options.h
/// @brief `AURORAZIP_OPTIONS` corporate-policy injection (FR-CLI-10, 02 §7).
///
/// The environment value is a shell-like word list of **options only**.  Tokens are
/// inserted before the real argv so an explicit user option always wins last-wins.
/// Actions, positionals, `--` and help/version are refused: policy may change defaults,
/// but it may not choose what the user is doing or which file is touched.

#include <string>
#include <string_view>
#include <vector>

namespace az::cli {

/// @brief Split a shell-like option string (`--progress=none --log "a b.log"`).
/// @param value Raw environment value.
/// @param tokens Receives the words, empty quoted words included.
/// @return Empty on success; otherwise a human-readable syntax error.
/// @note Single quotes are literal; double quotes accept `\"` and `\\`; outside quotes
///       a backslash escapes the next character. An unterminated quote is an error.
[[nodiscard]] auto parse_environment_options(std::string_view value, std::vector<std::string> &tokens)
    -> std::string;

/// @brief Reject policy tokens that would select an action, a positional input, `--`
///        or help/version.  Option values (including negative numbers) are allowed.
/// @param tokens Words produced by parse_environment_options().
/// @return Empty when the list is policy-safe; otherwise the offending token and reason.
[[nodiscard]] auto environment_option_error(const std::vector<std::string> &tokens) -> std::string;

}  // namespace az::cli
