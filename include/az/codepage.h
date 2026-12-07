#pragma once

/// @file az/codepage.h
/// @brief Entry-name code page resolution (FR-EXT-04, 01 §7).
///
/// The decision chain is fixed by the spec: container UTF-8 flag -> heuristic detection
/// -> system ANSI code page, with `--codepage` short-circuiting all three. This module is
/// the place where "bytes that used to be a file name" become UTF-8 text; readers hand
/// over the raw bytes plus whatever the container declared, and everything above sees
/// UTF-8 only.
///
/// The heuristic scores each candidate code page (GBK / Big5 / Shift_JIS / EUC-KR) with
/// two factors over the whole archive:
///  - **structural**: how many bytes form a legal double-byte sequence for that code page;
///  - **frequency**: how often the decoded characters hit a compact per-language frequency
///    model (unigram membership plus bigram adjacency).
/// Scores are aggregated per archive by byte weight, the best candidate is picked, and its
/// score doubles as the confidence. Below `kConfidence` the caller is expected to ask the
/// user (the NeedsCodepage interaction, TASK.md T1.14); the best guess is still returned so
/// a non-interactive run can proceed and report what it assumed.
///
/// Conversion itself uses the platform's own tables (Windows `MultiByteToWideChar`, POSIX
/// `iconv`) rather than a bundled character set: the accepted answers are exactly the ones
/// the host can already display, and no new dependency enters the build.

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace az::codepage {

/// @brief Code page number for UTF-8 (the identity case).
inline constexpr unsigned kUtf8 = 65001;
/// @brief Confidence below which the caller should ask the user (01 §7).
inline constexpr double kConfidence = 0.85;

/// @brief Where the chosen code page came from, in spec order.
enum class Source : std::uint8_t {
    Explicit = 0,    ///< `--codepage` said so; detection skipped
    NameFlag,        ///< the container flagged its names as UTF-8
    Utf8Valid,       ///< unflagged bytes that are valid UTF-8
    Heuristic,       ///< ASCII-only sample set, or a scored legacy code page
    AnsiFallback,    ///< nothing decoded: the system code page is the last resort
};

/// @brief One entry name as the container stored it.
struct Sample {
    std::string_view bytes;      ///< raw name bytes (no conversion applied)
    bool flagged_utf8 = false;   ///< container declared UTF-8 (zip bit 11, tar PAX, 7z)
};

/// @brief Detection outcome for one archive.
struct Detection {
    unsigned cp = kUtf8;          ///< chosen code page; 0 means "bytes pass through"
    double confidence = 1.0;      ///< best score, 0..1
    Source source = Source::Utf8Valid;

    /// @brief Whether the caller should ask the user before decoding.
    /// @return true when heuristic certainty fell below kConfidence.
    [[nodiscard]] auto ambiguous() const -> bool { return source == Source::Heuristic && confidence < kConfidence; }
};

/// @brief Candidate legacy code pages the heuristic weighs (Windows numbering).
/// @return {936 GBK, 950 Big5, 932 Shift_JIS, 949 EUC-KR}.
[[nodiscard]] auto candidates() -> std::span<const unsigned>;

/// @brief Resolve one archive's name code page.
///
/// @param samples Entry names as stored, plus their UTF-8 flags.
/// @param explicit_cp `--codepage` value; 0 = detect.
/// @param ansi_cp System code page for the last-resort branch; 0 = pass bytes through.
/// @return Chosen code page, confidence and provenance.
[[nodiscard]] auto detect(std::span<const Sample> samples, unsigned explicit_cp = 0, unsigned ansi_cp = 0) -> Detection;

/// @brief Convert raw bytes from one code page to UTF-8.
///
/// Illegal bytes become U+FFFD instead of failing the whole name, so one bad archive does
/// not turn into a listing error (FR-FMT-05 best-effort). `cp == kUtf8` passes valid UTF-8
/// through and replaces broken sequences; `cp == 0` is the identity conversion.
///
/// @param bytes Source bytes.
/// @param cp Source code page.
/// @return UTF-8 text.
[[nodiscard]] auto decode(std::string_view bytes, unsigned cp) -> std::string;

/// @brief Convert UTF-8 text into one code page.
///
/// Diagnostic/test counterpart of `decode`: it is what builds the legacy-name corpus with
/// the platform's own tables. Unencodable characters become '?'.
///
/// @param utf8 Source text.
/// @param cp Target code page.
/// @return Encoded bytes; empty when the code page is unavailable.
[[nodiscard]] auto encode(std::string_view utf8, unsigned cp) -> std::string;

/// @brief Stable slug for a code page ("utf-8", "gbk", ...).
/// @param cp Code page number.
/// @return Lowercase name; "cp<n>" for unknown values.
[[nodiscard]] auto slug(unsigned cp) -> std::string;

/// @brief Parse a `--codepage` value: a number, or one of the known slugs.
/// @param text "936", "gbk", "big5", "shift-jis", "euc-kr", "utf-8"...
/// @param out Code page written on success.
/// @return false when the text names no known code page.
auto parse(const std::string &text, unsigned &out) noexcept -> bool;

/// @brief The host's ANSI code page (Windows) or 0 when the host has none.
/// @return Code page number for the last-resort branch.
[[nodiscard]] auto system_ansi() -> unsigned;

/// @brief Whether a byte string is strict UTF-8 (no replacement applied).
/// @param bytes Bytes to test.
/// @return true for an empty string and for well-formed UTF-8.
[[nodiscard]] auto is_utf8(std::string_view bytes) noexcept -> bool;

}  // namespace az::codepage
