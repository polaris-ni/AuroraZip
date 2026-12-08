/// @file src/core/fs/sanitize.cpp
/// @brief Single-point archive path sanitising (FR-SEC-03, I-5, 05 §3).

#include "az/fs/sanitize.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "az/io/path.h"

namespace az::fs {
namespace {

namespace stdfs = std::filesystem;

auto refuse(std::string_view raw, std::string_view reason) -> Result<SafePath> {
    return Result<SafePath>::failure(
        make_error(AzErrorCode::PathEscapeDetected, "path sanitizer refused \"" + std::string{raw} + "\": " + std::string{reason},
                   "rename the entry or refuse the archive"));
}

/// @brief Whether `target` is strictly below `base` after both were canonicalised.
auto is_below(const stdfs::path &base, const stdfs::path &target) -> bool {
    std::string base_text = io::to_utf8(base);
    std::string target_text = io::to_utf8(target);
#ifdef _WIN32
    const auto fold = [](std::string &text) {
        for (char &value : text) {
            value = static_cast<char>(std::tolower(static_cast<unsigned char>(value)));
        }
    };
    fold(base_text);
    fold(target_text);
#endif
    if (target_text.size() <= base_text.size() ||
        target_text.compare(0, base_text.size(), base_text) != 0) {
        return false;
    }
    if (base_text.back() == '/' || base_text.back() == '\\') {
        // Filesystem roots already end with a separator (`/`, `C:/`).
        return true;
    }
    const char separator = target_text[base_text.size()];
    return separator == '/' || separator == '\\';
}

/// @brief Split a colon-suffixed component, accepting only the unnamed `::$DATA` stream.
auto strip_default_stream(std::string component) -> std::optional<std::string> {
    const std::size_t colon = component.find(':');
    if (colon == std::string::npos) {
        return component;
    }
    if (component.compare(colon, std::string::npos, "::$DATA") != 0) {
        return std::nullopt;
    }
    component.erase(colon);
    return component;
}

}  // namespace

auto sanitize_path(std::string_view dest_root, std::string_view entry_name) -> Result<SafePath> {
    const std::string raw{entry_name};
    if (raw.find('\0') != std::string::npos) {
        return refuse(raw, "NUL byte in entry name");
    }
    std::string text = raw;
    std::replace(text.begin(), text.end(), '\\', '/');
    while (!text.empty() && text.back() == '/') {
        text.pop_back();
    }
    if (text.empty()) {
        return refuse(raw, "empty entry name");
    }
    if (text.front() == '/') {
        // Covers POSIX absolute paths, UNC (`//server/share`) and `\\?\` / `\\.\`.
        return refuse(raw, "absolute or UNC path");
    }
    if (text.size() >= 2 && text[1] == ':' &&
        std::isalpha(static_cast<unsigned char>(text[0])) != 0) {
        return refuse(raw, "drive-letter prefix");
    }

    std::string normalized;
    std::size_t start = 0;
    for (;;) {
        const std::size_t slash = text.find('/', start);
        const std::size_t end = slash == std::string::npos ? text.size() : slash;
        const std::string component = text.substr(start, end - start);
        if (component == "..") {
            return refuse(raw, "\"..\" component");
        }
        if (!component.empty() && component != ".") {
            auto safe_component = strip_default_stream(component);
            if (!safe_component) {
                return refuse(raw, "NTFS alternate data stream");
            }
            if (safe_component->empty()) {
                return refuse(raw, "component reduces to nothing");
            }
            if (!normalized.empty()) {
                normalized.push_back('/');
            }
            normalized += *safe_component;
        }
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    if (normalized.empty()) {
        return refuse(raw, "name reduces to nothing");
    }

    SafePath result;
    result.name = normalized;
    if (dest_root.empty()) {
        result.full = io::to_path(result.name);
        return Result<SafePath>::success(std::move(result));
    }

    const stdfs::path root = io::to_path(dest_root);
    result.full = root / io::to_path(result.name);
    std::error_code ec;
    const stdfs::path canonical_root = stdfs::weakly_canonical(root, ec);
    if (ec) {
        return Result<SafePath>::failure(
            make_error(AzErrorCode::IoDiskFull, "path sanitizer cannot resolve the destination root",
                       "check the extraction directory"));
    }
    ec.clear();
    const stdfs::path canonical_target = stdfs::weakly_canonical(result.full, ec);
    if (ec || !is_below(canonical_root, canonical_target)) {
        // Existing junctions/symlinks under the root are resolved here, so an archive
        // cannot write through one of them into a directory outside the target.
        return refuse(raw, "resolved destination leaves the extraction root");
    }
    ec.clear();
    const stdfs::file_status status = stdfs::symlink_status(result.full, ec);
    if (!ec && stdfs::is_symlink(status)) {
        return refuse(raw, "destination is a symbolic link");
    }
    ec.clear();
    const std::size_t links = stdfs::hard_link_count(result.full, ec);
    if (!ec && stdfs::is_regular_file(status) && links > 1) {
        // A hard link cannot be resolved to its other names; rewriting one inside the
        // root would silently modify a file outside it.
        return refuse(raw, "destination has multiple hard links");
    }
    return Result<SafePath>::success(std::move(result));
}

auto link_target_escapes(std::string_view link_target) -> bool {
    std::string text{link_target};
    std::replace(text.begin(), text.end(), '\\', '/');
    if (text.empty() || text.front() == '/') {
        return true;
    }
    if (text.size() >= 2 && text[1] == ':') {
        return true;
    }
    int depth = 0;
    std::size_t start = 0;
    for (;;) {
        const std::size_t slash = text.find('/', start);
        const std::size_t end = slash == std::string::npos ? text.size() : slash;
        const std::string component = text.substr(start, end - start);
        if (component == "..") {
            --depth;
            if (depth < 0) {
                return true;
            }
        } else if (!component.empty() && component != ".") {
            ++depth;
        }
        if (slash == std::string::npos) {
            return false;
        }
        start = slash + 1;
    }
}

}  // namespace az::fs
