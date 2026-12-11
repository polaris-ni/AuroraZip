#pragma once

/// @file az/tools/sfx.h
/// @brief Unsigned self-extracting archive packaging (FR-FMT-03, 01 §8).
///
/// A SFX is the current AuroraZip executable with the finished archive and a small
/// footer appended. Windows ignores the PE overlay, so the same binary still runs as
/// the CLI; when it starts without arguments and finds the footer it extracts its own
/// payload. This keeps the stub on the same engine version as the product instead of
/// shipping a second extractor. Code signing and the publisher certificate are a
/// release-pipeline concern and are deliberately out of scope here.

#include <cstdint>
#include <optional>
#include <string>

#include "az/error.h"

namespace az::tools {

/// @brief Footer facts read back from an SFX executable.
struct SfxInfo {
    std::uint64_t archive_offset = 0;  ///< absolute byte offset of the archive
    std::uint64_t archive_size = 0;    ///< archive bytes
    std::uint64_t prompt_offset = 0;   ///< absolute byte offset of the UTF-8 prompt
    std::uint32_t prompt_size = 0;     ///< prompt bytes, 0 when absent
    std::string prompt;                ///< UTF-8 prompt shown before extraction
    std::string suffix;                ///< original archive suffix, e.g. ".zip"
};

/// @brief Inputs for one SFX wrap.
struct SfxOptions {
    std::string template_exe;  ///< executable to copy; empty = current process
    std::string prompt;        ///< UTF-8 text shown before extraction, may be empty
    std::string icon;          ///< .ico path to inject, empty = keep template icon
};

/// @brief Derive the default SFX path from an archive path (`a.zip` -> `a.exe`).
/// @param archive Archive path (UTF-8).
/// @return Output path with the extension replaced.
[[nodiscard]] auto default_sfx_output(const std::string &archive) -> std::string;

/// @brief Path of the running executable.
/// @return UTF-8 path, or empty when the platform cannot report it.
[[nodiscard]] auto current_executable() -> std::string;

/// @brief Read an SFX footer from a file.
/// @param path Candidate executable (UTF-8).
/// @return Footer facts when the magic and offsets are valid; otherwise nullopt.
[[nodiscard]] auto read_sfx_info(const std::string &path) -> std::optional<SfxInfo>;

/// @brief Copy `template_exe`, append the archive and footer, and optionally inject an icon.
/// @param archive Finished archive path (UTF-8).
/// @param output SFX path (UTF-8); must differ from both inputs.
/// @param options Template, prompt and icon; template empty uses the current process.
/// @return Success, or the io/patch error.
[[nodiscard]] auto make_sfx(const std::string &archive, const std::string &output,
                            const SfxOptions &options = {}) -> Result<void>;

/// @brief Copy the archive range out of an SFX into a standalone file.
/// @param self SFX executable path (UTF-8).
/// @param info Footer facts returned by read_sfx_info().
/// @param output Destination archive path (UTF-8).
/// @return Success, or the io error.
[[nodiscard]] auto extract_sfx_payload(const std::string &self, const SfxInfo &info,
                                       const std::string &output) -> Result<void>;

}  // namespace az::tools
