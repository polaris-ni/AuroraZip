/// @file include/az/exit_map.h
/// @brief Single source for AzErrorCode -> process exit class (SPEC.md table 6-3,
///        codespec/specification/02-cli.md §5). All front-ends share this table.

#pragma once

#include <string_view>

#include "az/error.h"
#include "az/jobspec.h"

namespace az {

/// @brief Map an engine error onto the shared exit-code class.
/// @param code Error code to translate.
/// @return 1 for recoverable/partial, 2 for fatal, 7 for command line, 8 for OOM, 255 for cancel.
[[nodiscard]] auto exit_for(AzErrorCode code) -> AzExit;

/// @brief Convenience overload for structured errors.
/// @param error Error carrying the code.
/// @return Same mapping as `exit_for(error.code)`.
[[nodiscard]] auto exit_for(const Error &error) -> AzExit;

/// @brief Stable label used by tests, logs and `--debug` diagnostics.
/// @param exit Exit class.
/// @return "ok", "warning", "fatal", "command-line", "out-of-memory" or "cancelled".
[[nodiscard]] auto exit_name(AzExit exit) -> std::string_view;

}  // namespace az
