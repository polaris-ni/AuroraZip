/// @file src/core/io/path.cpp
/// @brief Native path conversion, long-path prefix, UNC and placeholder detection (01 §6/§8).

#include "az/io/path.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>
#include <string_view>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace az::io {
namespace {

#ifdef _WIN32
auto widen(std::string_view utf8) -> std::wstring {
    if (utf8.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

auto narrow(const wchar_t *text, int length) -> std::string {
    if (text == nullptr || length <= 0) {
        return {};
    }
    const int needed = ::WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text, length, out.data(), needed, nullptr, nullptr);
    return out;
}
#endif

/// @brief Length threshold above which Win32 needs the explicit long-path prefix.
constexpr std::size_t AURORA_K_EXTENDED_THRESHOLD = 248;

auto is_absolute_text(std::string_view text) -> bool {
#ifdef _WIN32
    return text.size() >= 3 && std::isalpha(static_cast<unsigned char>(text[0])) != 0 && text[1] == ':' &&
           (text[2] == '\\' || text[2] == '/');
#else
    return !text.empty() && text.front() == '/';
#endif
}

}  // namespace

auto to_path(std::string_view utf8) -> std::filesystem::path {
    std::u8string text;
    text.reserve(utf8.size());
    for (const char byte : utf8) {
        text.push_back(static_cast<char8_t>(static_cast<unsigned char>(byte)));
    }
    return std::filesystem::path{text};
}

auto to_utf8(const std::filesystem::path &path) -> std::string {
    const std::u8string text = path.u8string();
    return {reinterpret_cast<const char *>(text.data()), text.size()};  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): char8_t 与 char 同为 8 位字符类型，u8string 的字节即 UTF-8 字节
}

auto is_unc(std::string_view utf8) -> bool {
#ifdef _WIN32
    return utf8.size() >= 2 && ((utf8[0] == '\\' && utf8[1] == '\\') || (utf8[0] == '/' && utf8[1] == '/'));
#else
    static_cast<void>(utf8);
    return false;
#endif
}

auto needs_extended(std::string_view utf8) -> bool {
#ifdef _WIN32
    if (utf8.size() >= 4 && utf8[0] == '\\' && utf8[1] == '\\' && (utf8[2] == '?' || utf8[2] == '.')) {
        return false;  // already extended / device path
    }
    if (!is_absolute_text(utf8)) {
        return false;  // relative paths are resolved by the caller, not here
    }
    const bool trailing = !utf8.empty() && (utf8.back() == '.' || utf8.back() == ' ');
    return utf8.size() >= AURORA_K_EXTENDED_THRESHOLD || trailing;
#else
    static_cast<void>(utf8);
    return false;
#endif
}

auto extended(std::string_view utf8) -> std::string {
    if (!needs_extended(utf8)) {
        return std::string(utf8);
    }
    std::string out = R"(\\?\)";
    std::string text(utf8);
    std::replace(text.begin(), text.end(), '/', '\\');
    out.append(text);
    return out;
}

auto fopen_utf8(std::string_view utf8, const char *mode) -> std::FILE * {
#ifdef _WIN32
    const std::wstring wide = widen(extended(utf8));
    if (wide.empty() || mode == nullptr) {
        return nullptr;
    }
    std::wstring wide_mode(mode, mode + std::strlen(mode));
    return ::_wfopen(wide.c_str(), wide_mode.c_str());
#else
    if (mode == nullptr) {
        return nullptr;
    }
    return std::fopen(extended(utf8).c_str(), mode);
#endif
}

auto placeholder_state(std::string_view utf8) -> Placeholder {
#ifdef _WIN32
    const std::wstring wide = widen(extended(utf8));
    if (wide.empty()) {
        return Placeholder::No;
    }
    const DWORD attributes = ::GetFileAttributesW(wide.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        return Placeholder::No;
    }
    if ((attributes & FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS) != 0) {
        return Placeholder::RecallOnDataAccess;
    }
    if ((attributes & FILE_ATTRIBUTE_OFFLINE) != 0) {
        return Placeholder::Offline;
    }
    return Placeholder::No;
#else
    static_cast<void>(utf8);
    return Placeholder::No;
#endif
}

auto effective_threads(int requested, std::string_view path) -> int {
    if (is_unc(path)) {
        return 1;  // one network stream: more workers only queue on each other
    }
    return requested;
}

}  // namespace az::io
