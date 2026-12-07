/// @file src/core/codepage/codepage.cpp
/// @brief Entry-name code page detection and conversion (FR-EXT-04, 01 §7).
///
/// Two independent signals decide a legacy code page: whether the byte stream is
/// structurally legal for it, and whether the characters it produces look like that
/// language. The second one is what separates GBK from Big5 on the same bytes -- both are
/// structurally plausible, but only one decoding yields everyday characters.
///
/// Conversion is delegated to the platform (Windows code pages, POSIX iconv _.so), so the
/// product ships no character tables of its own and accepts exactly what the host already
/// knows how to render.

#include "az/codepage.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <iconv.h>
#endif

namespace az::codepage {
namespace {

/// @brief Structural rule per code page: how long the unit at `p` is, 0 when illegal.
///
/// Only the byte skeleton is checked here; whether the code *assigns* a character to that
/// skeleton is the platform converter's business, and the frequency factor's.
auto unit_length(unsigned cp, std::string_view bytes, std::size_t at) -> std::size_t {
    const auto lead = static_cast<unsigned char>(bytes[at]);
    if (lead < 0x80U) {
        return 1;
    }
    if (at + 1 >= bytes.size()) {
        return 0;
    }
    const auto trail = static_cast<unsigned char>(bytes[at + 1]);
    switch (cp) {
        case 936:  // GBK
            return (lead >= 0x81U && lead <= 0xFEU && trail >= 0x40U && trail <= 0xFEU && trail != 0x7FU) ? 2 : 0;
        case 950:  // Big5
            return (lead >= 0x81U && lead <= 0xFEU &&
                    ((trail >= 0x40U && trail <= 0x7EU) || (trail >= 0xA1U && trail <= 0xFEU)))
                       ? 2
                       : 0;
        case 932:  // Shift_JIS (half-width katakana is a single byte)
            if (lead >= 0xA1U && lead <= 0xDFU) {
                return 1;
            }
            return ((lead >= 0x81U && lead <= 0x9FU) || (lead >= 0xE0U && lead <= 0xFCU)) &&
                           ((trail >= 0x40U && trail <= 0x7EU) || (trail >= 0x80U && trail <= 0xFCU))
                       ? 2
                       : 0;
        case 949:  // EUC-KR
            return (lead >= 0x81U && lead <= 0xFEU && trail >= 0x41U && trail <= 0xFEU) ? 2 : 0;
        default:
            return 0;
    }
}

/// @brief Append one code point as UTF-8.
void append_utf8(std::string &out, char32_t point) {
    if (point <= 0x7FU) {
        out.push_back(static_cast<char>(point));
    } else if (point <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | (point >> 6)));
        out.push_back(static_cast<char>(0x80U | (point & 0x3FU)));
    } else if (point <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | (point >> 12)));
        out.push_back(static_cast<char>(0x80U | ((point >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (point & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | (point >> 18)));
        out.push_back(static_cast<char>(0x80U | ((point >> 12) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((point >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (point & 0x3FU)));
    }
}

constexpr std::string_view AURORA_K_REPLACEMENT = "\xEF\xBF\xBD";

/// @brief Length of the well-formed UTF-8 sequence starting at `bytes`, 0 when broken.
auto utf8_unit(std::string_view bytes, std::size_t at) -> std::size_t {
    const auto lead = static_cast<unsigned char>(bytes[at]);
    std::size_t length = 0;
    char32_t point = 0;
    if (lead < 0x80U) {
        return 1;
    }
    if ((lead & 0xE0U) == 0xC0U) {
        length = 2;
        point = lead & 0x1FU;
    } else if ((lead & 0xF0U) == 0xE0U) {
        length = 3;
        point = lead & 0x0FU;
    } else if ((lead & 0xF8U) == 0xF0U) {
        length = 4;
        point = lead & 0x07U;
    } else {
        return 0;
    }
    if (at + length > bytes.size()) {
        return 0;
    }
    for (std::size_t i = 1; i < length; ++i) {
        const auto next = static_cast<unsigned char>(bytes[at + i]);
        if ((next & 0xC0U) != 0x80U) {
            return 0;
        }
        point = (point << 6) | (next & 0x3FU);
    }
    // Reject overlong forms, surrogates and out-of-range values (Unicode 15 table 3-7).
    const bool overlong = (length == 2 && point < 0x80U) || (length == 3 && point < 0x800U) ||
                          (length == 4 && point < 0x10000U);
    if (overlong || (point >= 0xD800U && point <= 0xDFFFU) || point > 0x10FFFFU) {
        return 0;
    }
    return length;
}

// Frequency models: the most common characters of each language, roughly in frequency
// order. Membership is all the scorer needs -- the bigram factor below turns the same set
// into an n-gram signal (two everyday characters next to each other are plausible; a name
// that decodes into random rare ideographs is not).
constexpr std::string_view AURORA_K_PROFILE_ZH = "\xE7\x9A\x84\xE4\xB8\x80\xE6\x98\xAF\xE4\xB8\x8D\xE4\xBA\x86\xE4\xBA\xBA\xE6\x88\x91\xE5\x9C\xA8\xE6\x9C\x89\xE4\xBB\x96\xE8\xBF\x99\xE4\xB8\xBA\xE4\xB9\x8B\xE5\xA4\xA7\xE6\x9D\xA5\xE4\xBB\xA5\xE4\xB8\xAA\xE4\xB8\xAD\xE4\xB8\x8A\xE4\xBB\xAC\xE5\x88\xB0\xE8\xAF\xB4\xE5\x9B\xBD\xE5\x92\x8C\xE5\x9C\xB0\xE4\xB9\x9F\xE5\xAD\x90\xE6\x97\xB6\xE9\x81\x93\xE5\x87\xBA\xE8\x80\x8C\xE8\xA6\x81\xE4\xBA\x8E\xE5\xB0\xB1\xE4\xB8\x8B\xE5\xBE\x97\xE5\x8F\xAF\xE4\xBD\xA0\xE5\xB9\xB4\xE7\x94\x9F\xE8\x87\xAA\xE4\xBC\x9A\xE9\x82\xA3\xE5\x90\x8E\xE8\x83\xBD\xE5\xAF\xB9\xE7\x9D\x80\xE4\xBA\x8B\xE5\x85\xB6\xE9\x87\x8C\xE6\x89\x80\xE5\x8E\xBB\xE8\xA1\x8C\xE8\xBF\x87\xE5\xAE\xB6\xE5\x8D\x81\xE7\x94\xA8\xE5\x8F\x91\xE5\xA4\xA9\xE5\xA6\x82\xE7\x84\xB6\xE4\xBD\x9C\xE6\x96\xB9\xE6\x88\x90\xE8\x80\x85\xE5\xA4\x9A\xE6\x97\xA5\xE9\x83\xBD\xE4\xB8\x89\xE5\xB0\x8F\xE5\x86\x9B\xE4\xBA\x8C\xE6\x97\xA0\xE5\x90\x8C\xE4\xB9\x88\xE7\xBB\x8F\xE6\xB3\x95\xE5\xBD\x93\xE8\xB5\xB7\xE4\xB8\x8E\xE5\xA5\xBD\xE7\x9C\x8B\xE5\xAD\xA6\xE8\xBF\x9B\xE7\xA7\x8D\xE5\xB0\x86\xE8\xBF\x98\xE5\x88\x86\xE6\xAD\xA4\xE5\xBF\x83\xE5\x89\x8D\xE9\x9D\xA2\xE5\x8F\x88\xE5\xAE\x9A\xE8\xA7\x81\xE5\x8F\xAA\xE4\xB8\xBB\xE6\xB2\xA1\xE5\x85\xAC\xE4\xBB\x8E\xE7\x9F\xA5\xE5\x85\xA8\xE4\xB8\xA4\xE9\x97\xB4\xE6\xA0\xB7\xE8\xAF\xB7\xE8\xB0\xA2\xE6\x96\x87\xE6\x8A\xA5\xE4\xBB\xB6\xE5\x9B\xBE\xE7\x89\x87\xE9\x9F\xB3\xE8\xA7\x86\xE9\xA2\x91\xE9\xA1\xB9\xE7\x9B\xAE\xE8\xAE\xA1\xE5\x88\x92\xE6\x80\xBB\xE7\xBB\x93\xE8\xAE\xAE\xE8\xAE\xB0\xE5\xBD\x95\xE6\x95\xB0\xE6\x8D\xAE\xE5\xA4\x87\xE4\xBB\xBD\xE8\xB5\x84\xE6\x96\x99\xE6\xA1\xA3\xE6\xB5\x8B\xE6\x9E\x9C\xE5\xB8\x83\xE7\x89\x88\xE6\x9C\xAC\xE6\x9B\xB4\xE6\x96\xB0\xE6\x98\x8E\xE6\x88\xB7\xE9\x85\x8D\xE7\xBD\xAE\xE7\xB3\xBB\xE7\xBB\x9F\xE6\x9C\x8D\xE5\x8A\xA1\xE7\xAE\xA1\xE7\x90\x86\xE5\xBF\x97\xE9\x94\x99\xE8\xAF\xAF\xE8\xAD\xA6\xE5\x91\x8A\xE4\xBF\xA1\xE8\xBD\xBD\xE4\xBC\xA0\xE8\xBF\x81\xE6\x81\xA2\xE5\xA4\x8D\xE5\x88\xA0\xE9\x99\xA4\xE5\x88\x9B\xE5\xBB\xBA\xE7\xBC\x96\xE8\xBE\x91\xE6\x89\x93\xE5\xBC\x80\xE4\xBF\x9D\xE5\xAD\x98\xE5\x85\xB3\xE9\x97\xAD\xE9\x80\x80\xE7\x99\xBB\xE6\xB3\xA8\xE5\x86\x8C\xE8\xB4\xA6\xE5\x8F\xB7\xE5\xAF\x86\xE7\xA0\x81\xE6\x9D\x83\xE9\x99\x90\xE8\xA7\x92\xE8\x89\xB2\xE5\x9B\xA2\xE9\x98\x9F\xE5\x8D\x8F\xE6\xB5\x81\xE7\xA8\x8B\xE5\xAE\xA1\xE6\x89\xB9\xE5\x90\x88\xE8\xB4\xA2\xE6\x94\xB6\xE7\xA5\xA8\xE8\xA1\xA8\xE6\x9E\x90\xE5\xAD\xA3\xE5\xBA\xA6\xE6\x9C\x88\xE5\x91\xA8\xE9\x80\x9A\xE6\xB6\x88\xE6\x81\xAF\xE6\x8F\x90\xE9\x86\x92\xE5\xBE\x85\xE5\x8A\x9E\xE4\xBB\xBB\xE5\xAE\x89\xE6\x8E\x92\xE8\x81\x94\xE5\x9D\x80\xE7\x94\xB5\xE8\xAF\x9D\xE9\x82\xAE\xE7\xBD\x91\xE7\xBB\x9C\xE8\xAE\xBE\xE5\x8A\xA0\xE8\xA7\xA3\xE9\x92\xA5\xE8\xAF\x81\xE4\xB9\xA6\xE7\xAD\xBE\xE5\x90\x8D\xE9\xAA\x8C\xE6\xA0\xA1\xE7\x85\xA7\xE5\x88\xB6\xE7\xA7\xBB\xE5\x8A\xA8\xE9\x87\x8D\xE5\x91\xBD\xE8\xAF\x95\xE6\xB8\x85\xE5\x8D\x95";
constexpr std::string_view AURORA_K_PROFILE_ZH_TW = "\xE7\x9A\x84\xE4\xB8\x80\xE6\x98\xAF\xE4\xB8\x8D\xE4\xBA\x86\xE4\xBA\xBA\xE6\x88\x91\xE5\x9C\xA8\xE6\x9C\x89\xE4\xBB\x96\xE9\x80\x99\xE7\x82\xBA\xE4\xB9\x8B\xE5\xA4\xA7\xE4\xBE\x86\xE4\xBB\xA5\xE5\x80\x8B\xE4\xB8\xAD\xE4\xB8\x8A\xE5\x80\x91\xE5\x88\xB0\xE8\xAA\xAA\xE5\x9C\x8B\xE5\x92\x8C\xE5\x9C\xB0\xE4\xB9\x9F\xE5\xAD\x90\xE6\x99\x82\xE9\x81\x93\xE5\x87\xBA\xE8\x80\x8C\xE8\xA6\x81\xE6\x96\xBC\xE5\xB0\xB1\xE4\xB8\x8B\xE5\xBE\x97\xE5\x8F\xAF\xE4\xBD\xA0\xE5\xB9\xB4\xE7\x94\x9F\xE8\x87\xAA\xE6\x9C\x83\xE9\x82\xA3\xE5\xBE\x8C\xE8\x83\xBD\xE5\xB0\x8D\xE8\x91\x97\xE4\xBA\x8B\xE5\x85\xB6\xE8\xA3\xA1\xE6\x89\x80\xE5\x8E\xBB\xE8\xA1\x8C\xE9\x81\x8E\xE5\xAE\xB6\xE5\x8D\x81\xE7\x94\xA8\xE7\x99\xBC\xE5\xA4\xA9\xE5\xA6\x82\xE7\x84\xB6\xE4\xBD\x9C\xE6\x96\xB9\xE6\x88\x90\xE8\x80\x85\xE5\xA4\x9A\xE6\x97\xA5\xE9\x83\xBD\xE4\xB8\x89\xE5\xB0\x8F\xE8\xBB\x8D\xE4\xBA\x8C\xE7\x84\xA1\xE5\x90\x8C\xE9\xBA\xBC\xE7\xB6\x93\xE6\xB3\x95\xE7\x95\xB6\xE8\xB5\xB7\xE8\x88\x87\xE5\xA5\xBD\xE7\x9C\x8B\xE5\xAD\xB8\xE9\x80\xB2\xE7\xA8\xAE\xE5\xB0\x87\xE9\x82\x84\xE5\x88\x86\xE6\xAD\xA4\xE5\xBF\x83\xE5\x89\x8D\xE9\x9D\xA2\xE5\x8F\x88\xE5\xAE\x9A\xE8\xA6\x8B\xE5\x8F\xAA\xE4\xB8\xBB\xE6\xB2\x92\xE5\x85\xAC\xE5\xBE\x9E\xE7\x9F\xA5\xE5\x85\xA8\xE5\x85\xA9\xE9\x96\x93\xE6\xA8\xA3\xE8\xAB\x8B\xE8\xAC\x9D\xE6\x96\x87\xE5\xA0\xB1\xE4\xBB\xB6\xE5\x9C\x96\xE7\x89\x87\xE9\x9F\xB3\xE8\xA6\x96\xE9\xA0\xBB\xE9\xA0\x85\xE7\x9B\xAE\xE8\xA8\x88\xE5\x8A\x83\xE7\xB8\xBD\xE7\xB5\x90\xE8\xAD\xB0\xE8\xA8\x98\xE9\x8C\x84\xE6\x95\xB8\xE6\x93\x9A\xE5\x82\x99\xE4\xBB\xBD\xE8\xB3\x87\xE6\x96\x99\xE6\xAA\x94\xE6\xB8\xAC\xE6\x9E\x9C\xE5\xB8\x83\xE7\x89\x88\xE6\x9C\xAC\xE6\x9B\xB4\xE6\x96\xB0\xE6\x98\x8E\xE6\x88\xB6\xE9\x85\x8D\xE7\xBD\xAE\xE7\xB3\xBB\xE7\xB5\xB1\xE6\x9C\x8D\xE5\x8B\x99\xE7\xAE\xA1\xE7\x90\x86\xE8\xAA\x8C\xE9\x8C\xAF\xE8\xAA\xA4\xE8\xAD\xA6\xE5\x91\x8A\xE4\xBF\xA1\xE8\xBC\x89\xE5\x82\xB3\xE9\x81\xB7\xE6\x81\xA2\xE5\xBE\xA9\xE5\x88\xAA\xE9\x99\xA4\xE5\x89\xB5\xE5\xBB\xBA\xE7\xB7\xA8\xE8\xBC\xAF\xE6\x89\x93\xE9\x96\x8B\xE4\xBF\x9D\xE5\xAD\x98\xE9\x97\x9C\xE9\x96\x89\xE9\x80\x80\xE7\x99\xBB\xE8\xA8\xBB\xE5\x86\x8A\xE8\xB3\xAC\xE8\x99\x9F\xE5\xAF\x86\xE7\xA2\xBC\xE6\xAC\x8A\xE9\x99\x90\xE8\xA7\x92\xE8\x89\xB2\xE5\x9C\x98\xE9\x9A\x8A\xE5\x8D\x94\xE6\xB5\x81\xE7\xA8\x8B\xE5\xAF\xA9\xE6\x89\xB9\xE5\x90\x88\xE8\xB2\xA1\xE6\x94\xB6\xE7\xA5\xA8\xE8\xA1\xA8\xE6\x9E\x90\xE5\xAD\xA3\xE5\xBA\xA6\xE6\x9C\x88\xE9\x80\xB1\xE9\x80\x9A\xE6\xB6\x88\xE6\x81\xAF\xE6\x8F\x90\xE9\x86\x92\xE5\xBE\x85\xE8\xBE\xA6\xE4\xBB\xBB\xE5\xAE\x89\xE6\x8E\x92\xE8\x81\xAF\xE7\xB9\xAB\xE5\x9D\x80\xE9\x9B\xBB\xE8\xA9\xB1\xE9\x83\xB5\xE7\xB6\xB2\xE7\xB5\xA1\xE8\xA8\xAD\xE5\x8A\xA0\xE8\xA7\xA3\xE9\x91\xB0\xE8\xAD\x89\xE6\x9B\xB8\xE7\xB0\xBD\xE5\x90\x8D\xE9\xA9\x97\xE6\xA0\xA1\xE7\x85\xA7\xE8\xA4\x87\xE8\xA3\xBD\xE7\xA7\xBB\xE5\x8B\x95\xE9\x87\x8D\xE5\x91\xBD\xE5\xB0\x88\xE6\xA1\x88\xE8\xA9\xA6\xE4\xBD\x88\xE6\xB8\x85\xE5\x96\xAE";
constexpr std::string_view AURORA_K_PROFILE_JA = "\xE3\x81\xAE\xE3\x81\xAB\xE3\x82\x92\xE3\x81\xAF\xE3\x81\x8C\xE3\x81\xA7\xE3\x81\xA6\xE3\x81\xA8\xE3\x81\x97\xE3\x82\x8C\xE3\x81\x95\xE3\x81\x82\xE3\x82\x8B\xE3\x82\x82\xE3\x81\x93\xE3\x81\xAA\xE3\x81\x84\xE3\x81\x8B\xE3\x82\x89\xE3\x81\xBE\xE3\x82\x88\xE3\x82\x8A\xE3\x81\xB8\xE3\x82\x84\xE3\x81\xA0\xE3\x81\x99\xE3\x81\x9F\xE3\x81\x8D\xE3\x81\x9D\xE3\x82\x8F\xE3\x81\xB2\xE5\xB9\xB4\xE6\x9C\x88\xE6\x97\xA5\xE6\x99\x82\xE5\x88\x86\xE7\xA7\x92\xE4\xBC\x9A\xE7\xA4\xBE\xE5\xAD\xA6\xE6\xA0\xA1\xE9\x9B\xBB\xE8\xA9\xB1\xE7\x95\xAA\xE5\x8F\xB7\xE5\x90\x8D\xE5\x89\x8D\xE4\xBD\x8F\xE6\x89\x80\xE6\x9D\xB1\xE4\xBA\xAC\xE9\x83\xBD\xE5\xA4\xA7\xE9\x98\xAA\xE5\xBA\x9C\xE8\xB3\x87\xE6\x96\x99\xE7\x94\xBB\xE5\x83\x8F\xE9\x9F\xB3\xE5\xA3\xB0\xE5\x8B\x95\xE8\xAD\xB0\xE8\xA8\x98\xE9\x8C\xB2\xE8\xA8\x88\xE5\xA0\xB1\xE5\x91\x8A\xE6\x9B\xB8\xE4\xBD\x9C\xE6\x88\x90\xE6\x9B\xB4\xE6\x96\xB0\xE5\x89\x8A\xE9\x99\xA4\xE7\xA2\xBA\xE8\xAA\x8D\xE8\xA8\xAD\xE5\xAE\x9A\xE7\xAE\xA1\xE7\x90\x86\xE6\x83\x85\xE5\x87\xA6\xE7\xB5\x90\xE6\x9E\x9C\xE8\xA1\xA8\xE7\xA4\xBA\xE4\xBF\x9D\xE5\xAD\x98\xE8\xAA\xAD\xE8\xBE\xBC\xE8\xA6\x8F\xE8\xBF\xBD\xE5\x8A\xA0\xE7\xB7\xA8\xE9\x9B\x86\xE5\x86\x99\xE7\x9C\x9F\xE6\x96\x87\xE7\x9B\xAE\xE6\xAC\xA1\xE7\xA7\xBB\xE8\xA4\x87\xE8\xA3\xBD\xE5\xA4\x89\xE5\x9C\xA7\xE7\xB8\xAE\xE5\xB1\x95\xE9\x96\x8B\xE6\x9A\x97\xE5\x8C\x96\xE8\xA7\xA3\xE7\xBD\xB2\xE6\xA4\x9C\xE8\xA8\xBC\xE8\xAA\xAC\xE6\x98\x8E\xE4\xBA\x8B";
constexpr std::string_view AURORA_K_PROFILE_KO = "\xEC\x9D\xB4\xEA\xB0\x80\xEC\x9D\x84\xEC\x9D\x98\xEC\x97\x90\xEB\x8A\x94\xEB\xA5\xBC\xEB\x8B\xA4\xED\x95\x98\xEA\xB3\xA0\xEC\xA7\x80\xEC\x96\xB4\xEC\x84\x9C\xEB\xA1\x9C\xED\x95\x9C\xEB\x90\x98\xEA\xB8\xB0\xEC\x82\xAC\xEC\x8B\x9C\xEB\x8F\x84\xEB\xA6\xAC\xEC\x88\x98\xEC\xA0\x95\xEB\xB3\xB4\xEA\xB2\x8C\xEB\x82\x98\xEB\x8C\x80\xEB\xB6\x80\xEB\xAA\xA8\xEB\x8B\x88\xEA\xB5\xAC\xEC\xA0\x80\xEC\x9E\x90\xEA\xB2\x83\xEB\x93\xB1\xEA\xB7\xB8\xEB\xAC\xB4\xEC\x9A\xB0\xEC\xA3\xBC\xEA\xB5\xAD\xED\x95\x99\xEC\x9B\x90\xED\x9A\x8C\xEB\x85\x84\xEC\x9B\x94\xEC\x9D\xBC\xEA\xB0\x84\xEB\xB6\x84\xEC\xB4\x88\xEB\xA3\x8C\xED\x99\x94\xEB\xA9\xB4\xEC\x9D\x8C\xEC\x84\xB1\xEB\x8F\x99\xEC\x98\x81\xEC\x83\x81\xEB\xA1\x9D\xEA\xB3\x84\xED\x9A\x8D\xEC\x9E\x91\xEA\xB0\xB1\xEC\x8B\xA0\xEC\x82\xAD\xEC\xA0\x9C\xEC\x84\xA4\xEA\xB4\x80\xEC\xB2\x98\xEA\xB2\xB0\xEA\xB3\xBC\xED\x91\x9C\xEC\x9E\xA5\xEC\x97\xB4\xEC\x83\x88\xEC\xB6\x94\xED\x8E\xB8\xEC\xA7\x91\xEC\xA7\x84\xEB\xAC\xB8\xEB\xAA\xA9\xEC\xB0\xA8\xEB\xB3\xB5\xEB\xA6\x84\xEB\xB3\x80\xEA\xB2\xBD\xEC\x95\x95\xEC\xB6\x95\xED\x92\x80\xEC\x95\x94\xED\x98\xB8\xEB\xAA\x85\xEA\xB2\x80\xEC\xA6\x9D\xEB\x8D\xB0\xED\x84\xB0\xEC\x9A\x94\xEC\x95\xBD";

/// @brief Split UTF-8 text into sequences (the profile half of a membership test).
auto split_utf8(std::string_view text) -> std::vector<std::string_view> {
    std::vector<std::string_view> units;
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t length = utf8_unit(text, at);
        const std::size_t safe = length == 0 ? 1 : length;
        units.push_back(text.substr(at, safe));
        at += safe;
    }
    return units;
}

/// @brief Membership set for one code page's frequency model.
auto profile_of(unsigned cp) -> const std::unordered_set<std::string_view> & {
    static const std::unordered_set<std::string_view> AURORA_K_SET_ZH = [] {
        const std::vector<std::string_view> units = split_utf8(AURORA_K_PROFILE_ZH);
        return std::unordered_set<std::string_view>(units.begin(), units.end());
    }();
    static const std::unordered_set<std::string_view> AURORA_K_SET_ZH_TW = [] {
        const std::vector<std::string_view> units = split_utf8(AURORA_K_PROFILE_ZH_TW);
        return std::unordered_set<std::string_view>(units.begin(), units.end());
    }();
    static const std::unordered_set<std::string_view> AURORA_K_SET_JA = [] {
        const std::vector<std::string_view> units = split_utf8(AURORA_K_PROFILE_JA);
        return std::unordered_set<std::string_view>(units.begin(), units.end());
    }();
    static const std::unordered_set<std::string_view> AURORA_K_SET_KO = [] {
        const std::vector<std::string_view> units = split_utf8(AURORA_K_PROFILE_KO);
        return std::unordered_set<std::string_view>(units.begin(), units.end());
    }();
    static const std::unordered_set<std::string_view> AURORA_K_SET_NONE;
    switch (cp) {
        case 936:
            return AURORA_K_SET_ZH;
        case 950:
            return AURORA_K_SET_ZH_TW;
        case 932:
            return AURORA_K_SET_JA;
        case 949:
            return AURORA_K_SET_KO;
        default:
            return AURORA_K_SET_NONE;
    }
}

/// @brief Fraction of bytes that form legal units for this code page.
auto structural_score(std::string_view bytes, unsigned cp) -> double {
    if (bytes.empty()) {
        return 1.0;
    }
    std::size_t valid = 0;
    std::size_t at = 0;
    while (at < bytes.size()) {
        const std::size_t length = unit_length(cp, bytes, at);
        if (length == 0) {
            ++at;
            continue;
        }
        valid += length;
        at += length;
    }
    return static_cast<double>(valid) / static_cast<double>(bytes.size());
}

/// @brief How much the decoded text looks like this code page's language.
///
/// Unigram membership dominates; the bigram term only applies when at least two non-ASCII
/// characters are available, because a single ideograph carries no adjacent-pair evidence.
auto frequency_score(std::string_view bytes, unsigned cp) -> double {
    const std::string text = decode(bytes, cp);
    const std::vector<std::string_view> units = split_utf8(text);
    const auto &profile = profile_of(cp);
    std::vector<std::string_view> cjk;
    cjk.reserve(units.size());
    for (const auto unit : units) {
        if (unit.size() > 1) {
            cjk.push_back(unit);
        }
    }
    if (cjk.empty()) {
        return 0.0;
    }
    std::size_t hits = 0;
    for (const auto unit : cjk) {
        if (profile.contains(unit)) {
            ++hits;
        }
    }
    const double unigram = static_cast<double>(hits) / static_cast<double>(cjk.size());
    if (cjk.size() < 2) {
        return unigram;
    }
    std::size_t pairs = 0;
    std::size_t pair_hits = 0;
    for (std::size_t i = 1; i < cjk.size(); ++i) {
        ++pairs;
        if (profile.contains(cjk[i - 1]) && profile.contains(cjk[i])) {
            ++pair_hits;
        }
    }
    const double bigram = static_cast<double>(pair_hits) / static_cast<double>(pairs);
    return (0.7 * unigram) + (0.3 * bigram);
}

/// @brief Two-factor candidate score for one name.
auto score_name(std::string_view bytes, unsigned cp) -> double {
    return (0.5 * structural_score(bytes, cp)) + (0.5 * frequency_score(bytes, cp));
}

/// @brief Byte weight of one name (empty names cannot be weighted).
auto weight_of(std::string_view bytes) -> std::size_t {
    return bytes.empty() ? 1 : bytes.size();
}

#ifndef _WIN32
/// @brief Platform converter name for a Windows code page number.
auto iconv_name(unsigned cp) -> const char * {
    switch (cp) {
        case 936:
            return "GBK";
        case 950:
            return "BIG5";
        case 932:
            return "CP932";
        case 949:
            return "EUC-KR";
        default:
            return nullptr;
    }
}

/// @brief Run iconv over the whole buffer, replacing every illegal byte with U+FFFD.
auto iconv_convert(std::string_view bytes, const char *from, const char *to, const char *replacement) -> std::string {
    iconv_t handle = ::iconv_open(to, from);
    if (handle == reinterpret_cast<iconv_t>(-1)) {  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): iconv 的失败哨兵就是 (iconv_t)-1，没有第二种表达方式
        return {};
    }
    std::vector<char> work(bytes.begin(), bytes.end());
    char *input = work.data();
    std::size_t left = work.size();
    std::string out;
    char buffer[512];
    while (left > 0) {
        char *output = buffer;
        std::size_t room = sizeof(buffer);
        const std::size_t converted = ::iconv(handle, &input, &left, &output, &room);
        out.append(buffer, sizeof(buffer) - room);  // integer arithmetic, no pointer subtraction
        if (converted != static_cast<std::size_t>(-1)) {
            continue;
        }
        if (errno == E2BIG) {
            continue;
        }
        if (errno == EILSEQ && left > 0) {
            out += replacement;
            ++input;  // skip the offending byte and keep going (best effort)
            --left;
            continue;
        }
        if (errno == EINVAL && left > 0) {
            out += replacement;  // truncated trailing sequence
            break;
        }
        break;
    }
    ::iconv_close(handle);
    return out;
}
#endif

#ifdef _WIN32
/// @brief Convert one structural unit (1 or 2 bytes) into UTF-8, empty when unmapped.
auto unit_to_utf8(unsigned cp, std::string_view bytes) -> std::string {
    wchar_t wide = 0;
    if (::MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), &wide, 1) != 1) {
        return {};
    }
    std::string out;
    append_utf8(out, static_cast<char32_t>(wide));
    return out;
}
#endif

}  // namespace

auto candidates() -> std::span<const unsigned> {
    static constexpr unsigned AURORA_K_CANDIDATES[] = {936, 950, 932, 949};
    return AURORA_K_CANDIDATES;
}

auto is_utf8(std::string_view bytes) noexcept -> bool {
    std::size_t at = 0;
    while (at < bytes.size()) {
        const std::size_t length = utf8_unit(bytes, at);
        if (length == 0) {
            return false;
        }
        at += length;
    }
    return true;
}

auto decode(std::string_view bytes, unsigned cp) -> std::string {
    if (bytes.empty()) {
        return {};
    }
    if (cp == 0) {
        return std::string(bytes);
    }
    if (cp == kUtf8) {
        std::string out;
        out.reserve(bytes.size());
        std::size_t at = 0;
        while (at < bytes.size()) {
            const std::size_t length = utf8_unit(bytes, at);
            if (length == 0) {
                out += AURORA_K_REPLACEMENT;
                ++at;
                continue;
            }
            out.append(bytes.substr(at, length));
            at += length;
        }
        return out;
    }
#ifdef _WIN32
    std::string out;
    out.reserve(bytes.size());
    std::size_t at = 0;
    while (at < bytes.size()) {
        const std::size_t length = unit_length(cp, bytes, at);
        if (length == 0) {
            out += AURORA_K_REPLACEMENT;
            ++at;
            continue;
        }
        std::string unit = unit_to_utf8(cp, bytes.substr(at, length));
        if (unit.empty()) {
            out += AURORA_K_REPLACEMENT;
        } else {
            out += unit;
        }
        at += length;
    }
    return out;
#else
    const char *name = iconv_name(cp);
    if (name == nullptr) {
        return std::string(bytes);
    }
    const std::string replaced = iconv_convert(bytes, name, "UTF-8", AURORA_K_REPLACEMENT.data());
    return replaced.empty() ? std::string(bytes) : replaced;
#endif
}

auto encode(std::string_view utf8, unsigned cp) -> std::string {
    if (utf8.empty()) {
        return {};
    }
    if (cp == kUtf8 || cp == 0) {
        return std::string(utf8);
    }
#ifdef _WIN32
    const int wide_length = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (wide_length <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(wide_length), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), wide_length);
    const int bytes_length =
        ::WideCharToMultiByte(cp, 0, wide.data(), wide_length, nullptr, 0, "?", nullptr);
    if (bytes_length <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(bytes_length), '\0');
    ::WideCharToMultiByte(cp, 0, wide.data(), wide_length, out.data(), bytes_length, "?", nullptr);
    return out;
#else
    const char *name = iconv_name(cp);
    if (name == nullptr) {
        return {};
    }
    return iconv_convert(utf8, "UTF-8", name, "?");
#endif
}

auto detect(std::span<const Sample> samples, unsigned explicit_cp, unsigned ansi_cp) -> Detection {
    Detection result;
    if (explicit_cp != 0) {
        result.cp = explicit_cp;
        result.confidence = 1.0;
        result.source = Source::Explicit;
        return result;
    }
    if (samples.empty()) {
        result.source = Source::Utf8Valid;
        return result;
    }
    if (std::any_of(samples.begin(), samples.end(), [](const Sample &sample) { return sample.flagged_utf8; })) {
        result.source = Source::NameFlag;
        return result;
    }
    const bool all_utf8 = std::all_of(samples.begin(), samples.end(),
                                      [](const Sample &sample) { return is_utf8(sample.bytes); });
    if (all_utf8) {
        result.source = Source::Utf8Valid;
        return result;
    }

    // Aggregate over the names that actually carry non-ASCII bytes: pure ASCII names
    // decode identically under every candidate and would only wash out the signal.
    double best = -1.0;
    double second = -1.0;
    unsigned best_cp = 0;
    std::size_t considered = 0;
    for (const unsigned cp : candidates()) {
        double sum = 0.0;
        std::size_t weight = 0;
        for (const Sample &sample : samples) {
            const bool ascii = std::all_of(sample.bytes.begin(), sample.bytes.end(),
                                           [](char byte) { return static_cast<unsigned char>(byte) < 0x80U; });
            if (ascii) {
                continue;
            }
            const std::size_t bytes = weight_of(sample.bytes);
            sum += score_name(sample.bytes, cp) * static_cast<double>(bytes);
            weight += bytes;
        }
        if (weight != 0) {
            considered = weight;
        }
        const double aggregate = weight == 0 ? 0.0 : sum / static_cast<double>(weight);
        if (aggregate > best) {
            second = best;
            best = aggregate;
            best_cp = cp;
        } else if (aggregate > second) {
            second = aggregate;
        }
    }
    if (considered == 0 || best <= 0.0) {
        result.cp = ansi_cp;
        result.confidence = 0.0;
        result.source = Source::AnsiFallback;
        return result;
    }
    result.cp = best_cp;
    result.confidence = std::min(best, 1.0);
    result.source = Source::Heuristic;
    return result;
}

auto slug(unsigned cp) -> std::string {
    switch (cp) {
        case 0:
            return "raw";
        case kUtf8:
            return "utf-8";
        case 936:
            return "gbk";
        case 950:
            return "big5";
        case 932:
            return "shift-jis";
        case 949:
            return "euc-kr";
        case 1200:
            return "utf-16le";
        default:
            return "cp" + std::to_string(cp);
    }
}

auto parse(const std::string &text, unsigned &out) noexcept -> bool {
    if (text.empty()) {
        return false;
    }
    struct Row {
        const char *name;
        unsigned cp;
    };
    static constexpr Row AURORA_K_ROWS[] = {{.name = "utf-8", .cp = kUtf8},
                                           {.name = "utf8", .cp = kUtf8},
                                           {.name = "gbk", .cp = 936},
                                           {.name = "cp936", .cp = 936},
                                           {.name = "gb2312", .cp = 936},
                                           {.name = "big5", .cp = 950},
                                           {.name = "cp950", .cp = 950},
                                           {.name = "shift-jis", .cp = 932},
                                           {.name = "sjis", .cp = 932},
                                           {.name = "cp932", .cp = 932},
                                           {.name = "euc-kr", .cp = 949},
                                           {.name = "cp949", .cp = 949}};
    for (const Row &row : AURORA_K_ROWS) {
        if (text == row.name) {
            out = row.cp;
            return true;
        }
    }
    unsigned value = 0;
    for (const char digit : text) {
        if (digit < '0' || digit > '9') {
            return false;
        }
        value = (value * 10) + static_cast<unsigned>(digit - '0');
        if (value > 65535) {
            return false;
        }
    }
    out = value;
    return value != 0;
}

auto system_ansi() -> unsigned {
#ifdef _WIN32
    return ::GetACP();
#else
    return 0;
#endif
}

}  // namespace az::codepage
