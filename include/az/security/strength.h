// SPDX-License-Identifier: MIT
//
// Password strength indicator (SPEC.md FR-SEC-04, codespec 05 §2).
//
// The indicator is advisory only: AuroraZip never refuses a password it was given
// (an archive's password is whatever the creator chose). The score exists so the
// GUI can warn before a user protects new content with something trivially weak.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace az::security {

/// @brief Coarse strength band shown by the meter (05 §2).
enum class Strength {
    Empty,       ///< no password typed yet
    VeryWeak,    ///< < 8 characters, or a well-known default
    Weak,        ///< guessable: one character class, or a common word
    Fair,        ///< mixed classes but short, or long but predictable
    Strong,      ///< long enough with several classes
    VeryStrong,  ///< long, mixed, non-repeating
};

/// @brief Result of one assessment.
struct StrengthReport {
    Strength level = Strength::Empty;  ///< band used for colour and label
    int score = 0;                     ///< 0..100, monotonically increasing with level
    std::size_t length = 0;            ///< number of code points counted

    [[nodiscard]] auto operator==(const StrengthReport &) const -> bool = default;
};

/// @brief Score a password without copying it (bytes are never logged or stored).
/// @param password UTF-8 bytes; may be empty.
/// @return Band, score and length. Length is code points, not bytes.
auto assess(std::string_view password) -> StrengthReport;

/// @brief Stable slug for a band ("very-weak", "fair", ...), used in tests and logs.
/// @param level Band to name.
/// @return Lowercase kebab-case name; never null.
const char *strength_slug(Strength level) noexcept;

/// @brief Lowest score that still belongs to @p level (band boundaries, 05 §2).
/// @param level Band to query.
/// @return Inclusive lower bound on `StrengthReport::score`.
int strength_floor(Strength level) noexcept;

}  // namespace az::security
