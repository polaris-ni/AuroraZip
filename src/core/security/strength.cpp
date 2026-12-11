// SPDX-License-Identifier: MIT
#include "az/security/strength.h"

#include <algorithm>
#include <array>

namespace az::security {
namespace {

/// @brief Passwords a dictionary attack tries first (lowercase ASCII).
///
/// Deliberately short: the indicator only needs to catch the passwords a user picks
/// when they are not thinking, not to replace a real breach list. A hit caps the band.
constexpr std::array<std::string_view, 18> kCommon = {
    "password", "passwd",   "123456",   "12345678", "123456789", "qwerty",
    "qwertyuiop", "111111", "000000",   "abc123",   "admin",     "letmein",
    "welcome",  "iloveyou", "monkey",   "dragon",   "master",    "azpassword",
};

auto is_ascii_alnum(unsigned char c) -> bool {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

auto is_ascii_digit(unsigned char c) -> bool {
    return c >= '0' && c <= '9';
}

auto is_ascii_letter(unsigned char c) -> bool {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

auto is_ascii_symbol(unsigned char c) -> bool {
    return c > 0x20 && c < 0x7F && !is_ascii_alnum(c);
}

/// @brief Decode one UTF-8 code point, advancing @p i. Invalid bytes count as one unit.
auto next_code_point(std::string_view text, std::size_t &i) -> unsigned int {
    const auto lead = static_cast<unsigned char>(text[i]);
    std::size_t extra = 0;
    unsigned int value = lead;
    if (lead >= 0xF0) {
        extra = 3;
        value = lead & 0x07U;
    } else if (lead >= 0xE0) {
        extra = 2;
        value = lead & 0x0FU;
    } else if (lead >= 0xC0) {
        extra = 1;
        value = lead & 0x1FU;
    }
    if (extra > 0 && i + extra >= text.size()) {
        ++i;
        return lead;  // truncated tail: count the byte, do not read past the end
    }
    for (std::size_t k = 1; k <= extra; ++k) {
        const auto cont = static_cast<unsigned char>(text[i + k]);
        if ((cont & 0xC0U) != 0x80U) {
            ++i;
            return lead;
        }
        value = (value << 6U) | (cont & 0x3FU);
    }
    i += extra + 1;
    return value;
}

/// @brief Number of distinct code points, saturating at @p cap to keep the table small.
auto distinct_code_points(std::string_view text, std::size_t cap) -> std::size_t {
    std::array<unsigned int, 64> seen{};
    std::size_t used = 0;
    std::size_t i = 0;
    while (i < text.size() && used < cap) {
        const unsigned int cp = next_code_point(text, i);
        if (std::find(seen.begin(), seen.begin() + static_cast<std::ptrdiff_t>(used), cp) ==
            seen.begin() + static_cast<std::ptrdiff_t>(used)) {
            seen[used++] = cp;
        }
    }
    return used;
}

/// @brief True when any well-known password occurs in @p lower (case-folded ASCII).
auto has_common_word(std::string_view lower) -> bool {
    return std::any_of(kCommon.begin(), kCommon.end(),
                       [lower](std::string_view word) { return lower.find(word) != std::string_view::npos; });
}

/// @brief Number of runs of three or more identical bytes ("aaa", "1111").
auto repeat_runs(std::string_view text) -> int {
    int runs = 0;
    std::size_t i = 0;
    while (i < text.size()) {
        std::size_t j = i + 1;
        while (j < text.size() && text[j] == text[i]) {
            ++j;
        }
        if (j - i >= 3) {
            ++runs;
        }
        i = j;
    }
    return runs;
}

/// @brief Number of ascending/descending runs of four or more ("abcd", "4321").
auto sequence_runs(std::string_view text) -> int {
    int runs = 0;
    std::size_t i = 0;
    while (i + 3 < text.size()) {
        const auto a = static_cast<unsigned char>(text[i]);
        const auto b = static_cast<unsigned char>(text[i + 1]);
        const bool comparable = (is_ascii_digit(a) && is_ascii_digit(b)) || (is_ascii_letter(a) && is_ascii_letter(b));
        if (!comparable) {
            ++i;
            continue;
        }
        const int step = static_cast<int>(b) - static_cast<int>(a);
        if (step != 1 && step != -1) {
            ++i;
            continue;
        }
        std::size_t j = i + 2;
        while (j < text.size()) {
            const int delta = static_cast<int>(static_cast<unsigned char>(text[j])) -
                              static_cast<int>(static_cast<unsigned char>(text[j - 1]));
            if (delta != step) {
                break;
            }
            ++j;
        }
        if (j - i >= 4) {
            ++runs;
        }
        i = j;
    }
    return runs;
}

auto band_for(int score, std::size_t length, bool common) -> Strength {
    if (length == 0) {
        return Strength::Empty;
    }
    Strength level = Strength::VeryWeak;
    if (score >= 90 && length >= 12 && !common) {
        level = Strength::VeryStrong;
    } else if (score >= 74) {
        level = Strength::Strong;
    } else if (score >= 54) {
        level = Strength::Fair;
    } else if (score >= 28) {
        level = Strength::Weak;
    }
    if (length < 8 && level > Strength::Weak) {
        level = Strength::Weak;  // short is short, however mixed the classes are
    }
    return level;
}

}  // namespace

auto assess(std::string_view password) -> StrengthReport {
    StrengthReport report;
    if (password.empty()) {
        return report;
    }
    // Code-point length, class census, and a lowercase ASCII copy for the dictionary hit.
    std::size_t length = 0;
    bool lower = false;
    bool upper = false;
    bool digit = false;
    bool symbol = false;
    bool other = false;
    std::string folded;
    folded.reserve(password.size());
    std::size_t i = 0;
    while (i < password.size()) {
        const unsigned int cp = next_code_point(password, i);
        ++length;
        if (cp < 0x80) {
            const auto c = static_cast<unsigned char>(cp);
            lower = lower || (c >= 'a' && c <= 'z');
            upper = upper || (c >= 'A' && c <= 'Z');
            digit = digit || is_ascii_digit(c);
            symbol = symbol || is_ascii_symbol(c);
            folded.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
        } else {
            other = true;
        }
    }
    int classes = 0;
    for (const bool present : {lower, upper, digit, symbol, other}) {
        classes += present ? 1 : 0;
    }
    const std::size_t distinct = distinct_code_points(password, 64);
    const int common = has_common_word(folded) ? 1 : 0;
    int score = std::min<int>(56, static_cast<int>(length) * 4);
    score += std::min(30, (classes - 1) * 10);
    score += static_cast<int>((distinct * 14) / std::max<std::size_t>(1, length));
    score -= 8 * repeat_runs(password);
    score -= 10 * sequence_runs(password);
    score -= 35 * common;
    score = std::clamp(score, 0, 100);

    report.length = length;
    report.score = score;
    report.level = band_for(score, length, common != 0);
    return report;
}

auto strength_slug(Strength level) noexcept -> const char * {
    switch (level) {
    case Strength::Empty:
        return "empty";
    case Strength::VeryWeak:
        return "very-weak";
    case Strength::Weak:
        return "weak";
    case Strength::Fair:
        return "fair";
    case Strength::Strong:
        return "strong";
    case Strength::VeryStrong:
        return "very-strong";
    }
    return "empty";
}

auto strength_floor(Strength level) noexcept -> int {
    switch (level) {
    case Strength::Empty:
        return 0;
    case Strength::VeryWeak:
        return 0;
    case Strength::Weak:
        return 28;
    case Strength::Fair:
        return 54;
    case Strength::Strong:
        return 74;
    case Strength::VeryStrong:
        return 90;
    }
    return 0;
}

}  // namespace az::security
