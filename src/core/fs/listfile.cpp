/// @file src/core/fs/listfile.cpp
/// @brief `@listfile` decoding (FR-CMP-11, 02 §4).
///
/// One read, one decode, one byte-wise line scan: a 100 000-line list is a few MB and
/// parses well inside the 2 s budget without building an index or a regex.

#include "az/fs/listfile.h"
#include "az/io/path.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace az::fs {
namespace {

/// @brief Read the whole file; false when it cannot be opened.
auto read_all(const std::string &path, std::vector<std::uint8_t> &bytes) -> bool {
    std::FILE *file = io::fopen_utf8(path, "rb");
    if (file == nullptr) {
        return false;
    }
    std::uint8_t buffer[64 * 1024];
    for (;;) {
        const std::size_t got = std::fread(buffer, 1, sizeof(buffer), file);
        bytes.insert(bytes.end(), buffer, std::next(buffer, static_cast<std::ptrdiff_t>(got)));
        if (got < sizeof(buffer)) {
            break;
        }
    }
    std::fclose(file);
    return true;
}

/// @brief Strict UTF-8 check (no overlongs, no lone surrogates, no > U+10FFFF).
auto is_valid_utf8(const std::string &text) -> bool {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto lead = static_cast<unsigned char>(text[i]);
        std::size_t width = 0;
        std::uint32_t code_point = 0;
        if (lead < 0x80U) {
            ++i;
            continue;
        }
        if ((lead & 0xE0U) == 0xC0U) {
            width = 2;
            code_point = lead & 0x1FU;
        } else if ((lead & 0xF0U) == 0xE0U) {
            width = 3;
            code_point = lead & 0x0FU;
        } else if ((lead & 0xF8U) == 0xF0U) {
            width = 4;
            code_point = lead & 0x07U;
        } else {
            return false;
        }
        if (i + width > text.size()) {
            return false;
        }
        for (std::size_t j = 1; j < width; ++j) {
            const auto continuation = static_cast<unsigned char>(text[i + j]);
            if ((continuation & 0xC0U) != 0x80U) {
                return false;
            }
            code_point = (code_point << 6) | (continuation & 0x3FU);
        }
        if ((width == 2 && code_point < 0x80U) || (width == 3 && code_point < 0x800U) ||
            (width == 4 && code_point < 0x10000U)) {
            return false;
        }
        if (code_point > 0x10FFFFU || (code_point >= 0xD800U && code_point <= 0xDFFFU)) {
            return false;
        }
        i += width;
    }
    return true;
}

void append_utf8(std::string &out, std::uint32_t code_point) {
    if (code_point < 0x80U) {
        out.push_back(static_cast<char>(code_point));
    } else if (code_point < 0x800U) {
        out.push_back(static_cast<char>(0xC0U | (code_point >> 6)));
        out.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
    } else if (code_point < 0x10000U) {
        out.push_back(static_cast<char>(0xE0U | (code_point >> 12)));
        out.push_back(static_cast<char>(0x80U | ((code_point >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | (code_point >> 18)));
        out.push_back(static_cast<char>(0x80U | ((code_point >> 12) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((code_point >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
    }
}

/// @brief UTF-16 (either byte order) to UTF-8; lone surrogates become U+FFFD.
void utf16_to_utf8(const std::vector<std::uint8_t> &bytes, std::size_t start, bool big_endian, std::string &out) {
    std::size_t i = start;
    while (i + 1 < bytes.size()) {
        auto unit_at = [&bytes, big_endian](std::size_t index) -> std::uint32_t {
            return big_endian ? (static_cast<std::uint32_t>(bytes[index]) << 8) | bytes[index + 1]
                              : static_cast<std::uint32_t>(bytes[index]) | (static_cast<std::uint32_t>(bytes[index + 1]) << 8);
        };
        const std::uint32_t unit = unit_at(i);
        i += 2;
        std::uint32_t code_point = unit;
        if (unit >= 0xD800U && unit <= 0xDBFFU) {
            if (i + 1 >= bytes.size()) {
                code_point = 0xFFFDU;  // truncated pair
            } else {
                const std::uint32_t low = unit_at(i);
                i += 2;
                if (low >= 0xDC00U && low <= 0xDFFFU) {
                    code_point = 0x10000U + ((unit - 0xD800U) << 10) + (low - 0xDC00U);
                } else {
                    code_point = 0xFFFDU;  // high surrogate without a low one
                }
            }
        } else if (unit >= 0xDC00U && unit <= 0xDFFFU) {
            code_point = 0xFFFDU;  // lone low surrogate
        }
        append_utf8(out, code_point);
    }
}

/// @brief System code page bytes to UTF-8 (POSIX: pass the bytes through).
auto ansi_to_utf8(const std::vector<std::uint8_t> &bytes, std::size_t start) -> std::string {
#ifdef _WIN32
    if (bytes.size() <= start) {
        return {};
    }
    const auto *source = reinterpret_cast<const char *>(  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): Win32 只收 char*
        std::next(bytes.data(), static_cast<std::ptrdiff_t>(start)));
    const auto source_length = static_cast<int>(bytes.size() - start);
    const int wide_length = ::MultiByteToWideChar(CP_ACP, 0, source, source_length, nullptr, 0);
    if (wide_length <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(wide_length), L'\0');
    ::MultiByteToWideChar(CP_ACP, 0, source, source_length, wide.data(), wide_length);
    const int utf8_length =
        ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_length, nullptr, 0, nullptr, nullptr);
    if (utf8_length <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(utf8_length), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_length, out.data(), utf8_length, nullptr, nullptr);
    return out;
#else
    std::string out(bytes.begin(), bytes.end());
    out.erase(0, start);
    return out;
#endif
}

/// @brief Split on CR/LF/CRLF, dropping empty lines only.
auto split_lines(const std::string &text) -> std::vector<std::string> {
    std::vector<std::string> lines;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        if (i != text.size() && text[i] != '\n') {
            continue;
        }
        std::size_t end = i;
        if (end > start && text[end - 1] == '\r') {
            --end;
        }
        if (end > start) {
            lines.emplace_back(text, start, end - start);
        }
        start = i + 1;
    }
    return lines;
}

}  // namespace

auto read_list_file(const std::string &path) -> Result<ListFile> {
    std::vector<std::uint8_t> bytes;
    if (!read_all(path, bytes)) {
        return Result<ListFile>::failure(make_error(AzErrorCode::IoDiskFull,
                                                    "list file cannot be opened: \"" + path + "\"",
                                                    "check the path and the read permission"));
    }

    ListFile result;
    std::string text;
    if (bytes.size() >= 3 && bytes[0] == 0xEFU && bytes[1] == 0xBBU && bytes[2] == 0xBFU) {
        result.encoding = "utf-8-bom";
        text.assign(bytes.begin() + 3, bytes.end());
    } else if (bytes.size() >= 2 && bytes[0] == 0xFFU && bytes[1] == 0xFEU) {
        result.encoding = "utf-16le";
        utf16_to_utf8(bytes, 2, false, text);
    } else if (bytes.size() >= 2 && bytes[0] == 0xFEU && bytes[1] == 0xFFU) {
        result.encoding = "utf-16be";
        utf16_to_utf8(bytes, 2, true, text);
    } else {
        text.assign(bytes.begin(), bytes.end());
        if (is_valid_utf8(text)) {
            result.encoding = "utf-8";
        } else {
            result.encoding = "ansi";
            text = ansi_to_utf8(bytes, 0);
            if (text.empty() && !bytes.empty()) {
                return Result<ListFile>::failure(
                    make_error(AzErrorCode::JobspecInvalid,
                               "list file \"" + path + "\" is neither valid UTF-8 nor decodable in the system code page",
                               "re-save it as UTF-8 (BOM optional) or UTF-16"));
            }
        }
    }

    result.paths = split_lines(text);
    result.lines = result.paths.size();
    return Result<ListFile>::success(std::move(result));
}

}  // namespace az::fs
