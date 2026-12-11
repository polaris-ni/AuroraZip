// SPDX-License-Identifier: MIT
#include "az/security/risky.h"

#include <algorithm>
#include <array>
#include <cctype>

namespace az::security {
namespace {

/// @brief Shipped list (05 §5). Kept sorted for the binary search in is_risky().
const std::vector<std::string> &shipped() {
    static const std::vector<std::string> list = [] {
        std::vector<std::string> v = {
            // Executables and loadable code
            "exe", "com", "scr", "pif", "dll", "ocx", "cpl", "drv", "sys", "efi", "xll",
            // Installers and patches
            "msi", "msp", "mst", "msu", "appx", "msix", "appxbundle", "msixbundle",
            // Shell scripts and script hosts
            "bat", "cmd", "ps1", "psm1", "psd1", "vbs", "vbe", "js", "jse", "wsf", "wsh",
            "hta", "htc", "sh", "bash", "zsh", "py", "pyw", "pl", "rb", "jar", "class",
            // Shortcuts, registration, and auto-run descriptors
            "lnk", "url", "reg", "scf", "inf", "application", "appref-ms", "gadget",
            // Documents whose handlers are known to run embedded code
            "docm", "xlsm", "pptm", "xlam", "dotm", "xltm", "potm",
        };
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
        return v;
    }();
    return list;
}

auto lower_ascii(std::string_view text) -> std::string {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

auto contains_sorted(const std::vector<std::string> &sorted, const std::string &value) -> bool {
    return std::binary_search(sorted.begin(), sorted.end(), value);
}

auto sorted_copy(const std::vector<std::string> &values) -> std::vector<std::string> {
    std::vector<std::string> out;
    out.reserve(values.size());
    for (const auto &value : values) {
        const std::string normalized = normalize_extension(value);
        if (!normalized.empty()) {
            out.push_back(normalized);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

}  // namespace

auto builtin_risky_extensions() -> const std::vector<std::string> & {
    return shipped();
}

auto normalize_extension(std::string_view entry) -> std::string {
    std::string_view text = entry;
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == ',' ||
                             text.front() == ';' || text.front() == '"' || text.front() == '\'')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == ',' ||
                             text.back() == ';' || text.back() == '"' || text.back() == '\'' ||
                             text.back() == '.')) {
        text.remove_suffix(1);
    }
    if (text.rfind("*.", 0) == 0) {
        text.remove_prefix(2);
    } else if (!text.empty() && text.front() == '*') {
        text.remove_prefix(1);
    }
    if (!text.empty() && text.front() == '.') {
        text.remove_prefix(1);
    }
    if (text.empty()) {
        return {};
    }
    std::string out = lower_ascii(text);
    const bool usable = std::all_of(out.begin(), out.end(), [](unsigned char c) {
        return std::isalnum(c) != 0 || c == '-' || c == '_';
    });
    return usable ? out : std::string{};
}

auto parse_extension_list(std::string_view text) -> std::vector<std::string> {
    std::vector<std::string> out;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        const bool split = i == text.size() || text[i] == ',' || text[i] == ';' || text[i] == ' ' ||
                           text[i] == '\t' || text[i] == '\n' || text[i] == '\r';
        if (!split) {
            continue;
        }
        if (i > start) {
            std::string extension = normalize_extension(text.substr(start, i - start));
            if (!extension.empty() && std::find(out.begin(), out.end(), extension) == out.end()) {
                out.push_back(std::move(extension));
            }
        }
        start = i + 1;
    }
    return out;
}

auto extension_of(std::string_view entry_path) -> std::string {
    const std::size_t slash = entry_path.find_last_of("/\\");
    std::string_view name = slash == std::string_view::npos ? entry_path : entry_path.substr(slash + 1);
    // An alternate data stream ("name.exe:payload") is not part of the name Windows sees.
    if (const std::size_t colon = name.find(':'); colon != std::string_view::npos) {
        name = name.substr(0, colon);
    }
    while (!name.empty() && (name.back() == '.' || name.back() == ' ')) {
        name.remove_suffix(1);  // Windows ignores these when resolving the handler
    }
    const std::size_t dot = name.find_last_of('.');
    if (dot == std::string_view::npos || dot + 1 >= name.size() || dot == 0) {
        return {};
    }
    return lower_ascii(name.substr(dot + 1));
}

auto is_risky(std::string_view entry_path, const RiskyPolicy &policy) -> bool {
    if (!policy.warn) {
        return false;
    }
    const std::string extension = extension_of(entry_path);
    if (extension.empty()) {
        return false;
    }
    const std::vector<std::string> allowed = sorted_copy(policy.allowed);
    if (contains_sorted(allowed, extension)) {
        return false;
    }
    if (contains_sorted(shipped(), extension)) {
        return true;
    }
    const std::vector<std::string> extra = sorted_copy(policy.extra);
    return contains_sorted(extra, extension);
}

auto flagged(const std::vector<std::string> &paths, const RiskyPolicy &policy) -> std::vector<std::string> {
    std::vector<std::string> out;
    if (!policy.warn) {
        return out;
    }
    for (const auto &path : paths) {
        if (is_risky(path, policy) && std::find(out.begin(), out.end(), path) == out.end()) {
            out.push_back(path);
        }
    }
    return out;
}

}  // namespace az::security
