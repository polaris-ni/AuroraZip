#pragma once

/// @file az/version.h
/// @brief Product and wire-format version strings (codespec/DESIGN.md §7.2).

#include <string>

namespace az {

/// @brief Product name, used in window titles, CLI banners and temp paths.
inline constexpr const char *kProduct = "AuroraZip";

/// @brief CLI command name as installed on PATH.
inline constexpr const char *kCliCommand = "aurorazip";

/// @brief JobSpec wire schema id (versioned contract, azapi §3.2).
inline constexpr const char *kJobspecSchema = "az.jobspec.v1";

/// @brief JobSpec v2 adds the `convert` and `merge` actions; keys are unchanged.
inline constexpr const char *kJobspecSchemaV2 = "az.jobspec.v2";

/// @brief Build version string.
/// @return Dotted version (falls back to the project default when not injected).
[[nodiscard]] auto version_string() -> std::string;

/// @brief One-line build banner for CLI/GUI diagnostics.
/// @return "<product> <version> (<platform>)".
[[nodiscard]] auto build_banner() -> std::string;

}  // namespace az
