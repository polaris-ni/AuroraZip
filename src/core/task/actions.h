#pragma once

/// @file src/core/task/actions.h
/// @brief Internal entry points for the v2 convert/merge actions.
///
/// The public dispatcher is `task::run`; these helpers exist only so the two streaming
/// pipelines live beside each other and runner.cpp stays a dispatcher instead of growing
/// two more hundred-line bodies.

#include "az/task.h"

#include <cctype>
#include <cstdint>
#include <string_view>

namespace az::task::detail {

/// @brief Parse "16m" / "1g" / "65536" into bytes; empty means zero.
/// @param text Size spec from `--volume`.
/// @param out Parsed byte count.
/// @return Success, or CliOptionInvalid on malformed input.
inline auto parse_size(std::string_view text, std::uint64_t &out) -> Result<void> {
    if (text.empty()) {
        out = 0;
        return Result<void>::success();
    }
    std::uint64_t value = 0;
    std::size_t index = 0;
    while (index < text.size() && std::isdigit(static_cast<unsigned char>(text[index])) != 0) {
        value = value * 10 + static_cast<std::uint64_t>(text[index] - '0');
        ++index;
    }
    if (index == 0) {
        return Result<void>::failure(
            make_error(AzErrorCode::CliOptionInvalid, "volume size must start with a number"));
    }
    std::uint64_t scale = 1;
    if (index < text.size()) {
        const char suffix = static_cast<char>(std::tolower(static_cast<unsigned char>(text[index])));
        switch (suffix) {
        case 'k':
            scale = 1024;
            break;
        case 'm':
            scale = 1024 * 1024;
            break;
        case 'g':
            scale = 1024 * 1024 * 1024;
            break;
        default:
            return Result<void>::failure(
                make_error(AzErrorCode::CliOptionInvalid, "volume size suffix must be k, m or g"));
        }
        if (index + 1 != text.size()) {
            return Result<void>::failure(make_error(AzErrorCode::CliOptionInvalid, "trailing text after volume size"));
        }
    }
    out = value * scale;
    return Result<void>::success();
}

/// @brief Re-pack one source archive into the target format (JobSpec v2 `convert`).
/// @param job Compiled job; `archive` is the output, `inputs[0]` the source.
/// @param hooks Control/event services.
/// @param exit_out Exit class written on every return path.
/// @return Success or the first hard error.
[[nodiscard]] auto convert(const JobSpec &job, const Hooks &hooks, AzExit &exit_out) -> Result<void>;

/// @brief Join split volumes and optionally re-split (JobSpec v2 `merge`).
/// @param job Compiled job; `archive` is the output, `inputs` the volume entry points.
/// @param hooks Control/event services.
/// @param exit_out Exit class written on every return path.
/// @return Success or the first hard error.
[[nodiscard]] auto merge(const JobSpec &job, const Hooks &hooks, AzExit &exit_out) -> Result<void>;

}  // namespace az::task::detail
