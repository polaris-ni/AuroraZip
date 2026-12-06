#pragma once

/// @file az/engine.h
/// @brief Engine bootstrap: installs codec backends (product + third-party).
///
/// Every azapi entry point initializes through here so GUI, CLI and Shell share the
/// exact same capability set (FR-CLI-08). Safe to call repeatedly (idempotent).

#include "az/error.h"

namespace az {

/// @brief Register all available codec and format backends.
///
/// Threads the product-built `store` codec together with the third-party algorithm
/// libraries (zlib deflate, bzip2, zstd, lz4) linked via cmake/AddThirdParty.cmake.
/// Container semantics stay first-party code (codespec/DESIGN.md AZ-DES-03).
/// @note Thread: any; the first call wins (std::call_once).
/// @note Side-effects: populates az::codec::Registry.
void engine_init();

/// @brief Human-readable capability summary for --info / diagnostics.
/// @return Comma-separated backend names, registration order.
[[nodiscard]] auto engine_codecs() -> std::string;

}  // namespace az
