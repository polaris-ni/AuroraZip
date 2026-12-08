/// @file src/cli/rules.h
/// @brief Pure grammar rules that `au::cli` deliberately leaves to the caller:
///        short-group leading action, attached-value recheck and last-wins
///        warnings (SPEC.md §6.1 rules 2-4, codespec/specification/02-cli.md §2).

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "aurora/cli/args.h"
#include "aurora/cli/command.h"

namespace az::cli {

/// @brief Rule two: a mixed short group (`-vf`) must start with an action.
/// @param spec The CLI declaration table.
/// @param argc Argument count (including argv[0]).
/// @param argv Raw argument vector.
/// @return Human-readable violation, or empty when every group is acceptable.
/// @note A single short option, an attached value (`-z5`, `-psecret`) and a
///       repeated identical flag (`-vv`, verbosity) are not mixed groups.
[[nodiscard]] auto short_group_error(const aurora::cli::CommandSpec &spec, int argc,
                                     const char *const *argv) -> std::string;

/// @brief Rule three recheck: the value-taking short option's attached tail.
/// @param spec The CLI declaration table.
/// @param token A short token such as `-z5n` or `-az5`.
/// @return Empty when the tail is a plausible attached value; otherwise the
///         error text. Boolean-only groups are accepted.
[[nodiscard]] auto attached_value_error(const aurora::cli::CommandSpec &spec,
                                        std::string_view token) -> std::string;

/// @brief Rule four: rewrite argv so every single-value option keeps only its last
///        occurrence (au::cli rejects duplicate single options before last-wins can apply).
/// @param spec The CLI declaration table.
/// @param argc Argument count (including argv[0]).
/// @param argv Raw argument vector.
/// @return Token vector without argv[0], ready for `parse(spec, tokens)`.
/// @note Short groups are expanded to individual options; `--` keeps the rest verbatim.
[[nodiscard]] auto normalize_last_wins(const aurora::cli::CommandSpec &spec, int argc,
                                        const char *const *argv) -> std::vector<std::string>;

/// @brief Rule four: collect stderr warnings for repeated last-wins options.
/// @param spec The CLI declaration table.
/// @param argc Argument count (including argv[0]).
/// @param argv Raw argument vector.
/// @return One warning line per overridden occurrence, in declaration order.
/// @note `--verbose` (counted), `--include/--exclude` (repeatable lists) and
///       list-arity options are intentionally silent.
[[nodiscard]] auto last_wins_warnings(const aurora::cli::CommandSpec &spec, int argc,
                                      const char *const *argv) -> std::vector<std::string>;

}  // namespace az::cli
