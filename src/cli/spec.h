#pragma once

/// @file src/cli/spec.h
/// @brief The single aurorazip CLI declaration table (SPEC.md table 6-1/6-2, TASK.md T4.1).
///
/// The table has static storage because `au::cli::parse` borrows it by address; a
/// function-local temporary would silently degrade flags to false.

#include <string_view>
#include <vector>

#include "aurora/cli/command.h"

namespace az::cli {

/// @brief Action long names, in table order (help is a separate early view).
/// @return Static array; do not modify.
[[nodiscard]] auto action_names() noexcept -> const std::vector<std::string_view> &;

/// @brief The immutable command declaration table.
/// @return Reference to static storage; valid for the process lifetime.
[[nodiscard]] auto command_spec() noexcept -> const aurora::cli::CommandSpec &;

}  // namespace az::cli
