/// @file src/core/fs/enumerate.cpp
/// @brief Filesystem enumeration, wildcard filter and link policy (FR-CMP-05/08).
///
/// The walk is post-order in discovery but pre-order in output: a directory entry is
/// emitted only after its subtree proved non-empty, and always before its children, so
/// archives get the conventional "dirs first" layout without a second pass.
///
/// Determinism: children are sorted by name, so the same tree always yields the same
/// entry order regardless of filesystem iteration order.

#include "az/fs/enumerate.h"
#include "az/io/path.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace az::fs {
namespace {

using format::EntryKind;

bool is_separator(char value) { return value == '/' || value == '\\'; }

char fold_ascii(char value) {
    if (value >= 'A' && value <= 'Z') {
        return static_cast<char>(value - 'A' + 'a');
    }
    return value;
}

bool chars_equal(char left, char right, bool ignore_case) {
    return ignore_case ? fold_ascii(left) == fold_ascii(right) : left == right;
}

/// @brief One segment glob: `*` any run inside the segment, `?` exactly one character.
bool match_segment(std::string_view pattern, std::string_view text, bool ignore_case) {
    std::size_t pattern_index = 0;
    std::size_t text_index = 0;
    std::size_t star_index = std::string_view::npos;
    std::size_t star_text = 0;
    while (text_index < text.size()) {
        if (pattern_index < pattern.size() && pattern[pattern_index] == '*') {
            star_index = pattern_index;
            star_text = text_index;
            ++pattern_index;
            continue;
        }
        if (pattern_index < pattern.size() &&
            (pattern[pattern_index] == '?' ||
             chars_equal(pattern[pattern_index], text[text_index], ignore_case))) {
            ++pattern_index;
            ++text_index;
            continue;
        }
        if (star_index != std::string_view::npos) {
            pattern_index = star_index + 1;
            ++star_text;
            text_index = star_text;
            continue;
        }
        return false;
    }
    while (pattern_index < pattern.size() && pattern[pattern_index] == '*') {
        ++pattern_index;
    }
    return pattern_index == pattern.size();
}

auto split_segments(std::string_view text) -> std::vector<std::string_view> {
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t slash = text.find('/', start);
        const std::string_view part = text.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (!part.empty()) {
            parts.push_back(part);
        }
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    return parts;
}

/// @brief Containment test on already-canonical paths.
bool within(const std::filesystem::path &base, const std::filesystem::path &target) {
    const std::string relative = io::to_utf8(target.lexically_relative(base));
    return !relative.empty() && !relative.starts_with("..");
}

auto is_hidden(const std::filesystem::path &path) -> bool {
#ifdef _WIN32
    const DWORD attributes = ::GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_HIDDEN) != 0;
#else
    const std::string leaf = path.filename().string();
    return !leaf.empty() && leaf.front() == '.';
#endif
}

auto is_system(const std::filesystem::path &path) -> bool {
#ifdef _WIN32
    const DWORD attributes = ::GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_SYSTEM) != 0;
#else
    (void)path;
    return false;
#endif
}

/// @brief Link count of a regular file; 1 when unknown.
auto link_count_of(const std::filesystem::path &path) -> unsigned {
#ifdef _WIN32
    const HANDLE handle = ::CreateFileW(path.c_str(), 0,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return 1;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    unsigned count = 1;
    if (::GetFileInformationByHandle(handle, &info) != 0) {
        count = info.nNumberOfLinks;
    }
    ::CloseHandle(handle);
    return count;
#else
    struct stat info {};
    if (::stat(path.c_str(), &info) != 0) {
        return 1;
    }
    return static_cast<unsigned>(info.st_nlink);
#endif
}

struct Meta {
    std::int64_t size = 0;
    std::uint64_t mtime = 0;
    std::uint32_t mode = 0;
    std::uint32_t win_attributes = 0;
    std::string ntfs_acl;
};

#ifdef _WIN32
/// @brief Self-relative security descriptor for @p path, empty when unreadable.
///
/// OWNER/GROUP/DACL are sampled; the SACL is deliberately excluded because reading or
/// restoring audit policy needs SeSecurityPrivilege and is not part of FR-CMP-07's
/// "attributes and ACL" promise. Failure is non-fatal: the archive simply carries no ACL.
auto read_ntfs_acl(const std::filesystem::path &path) -> std::string {
    constexpr DWORD kInfo = OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
    DWORD needed = 0;
    (void)::GetFileSecurityW(path.c_str(), kInfo, nullptr, 0, &needed);
    if (needed < SECURITY_DESCRIPTOR_MIN_LENGTH || needed > 1024U * 1024U) {
        return {};
    }
    std::string out(needed, '\0');
    DWORD got = 0;
    if (::GetFileSecurityW(path.c_str(), kInfo, out.data(), needed, &got) == FALSE || got == 0) {
        return {};
    }
    out.resize(got);
    return out;
}
#endif

auto read_meta(const std::filesystem::path &path) -> Meta {
    Meta meta;
    std::error_code ec;
    const auto status = std::filesystem::status(path, ec);
    if (ec) {
        return meta;
    }
    if (status.type() == std::filesystem::file_type::regular) {
        const auto size = std::filesystem::file_size(path, ec);
        if (!ec) {
            meta.size = static_cast<std::int64_t>(size);
        }
    }
    ec.clear();
    const auto write_time = std::filesystem::last_write_time(path, ec);
    if (!ec) {
        // file_clock to system_clock through the current offset; the pa layer (T1.13)
        // will provide the exact conversion. Second precision is enough for comparison.
        const auto offset = std::filesystem::file_time_type::clock::now().time_since_epoch() -
                            std::chrono::system_clock::now().time_since_epoch();
        const auto unix_time = write_time.time_since_epoch() - offset;
        meta.mtime = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(unix_time).count());
    }
#ifndef _WIN32
    const auto permissions = status.permissions();
    if (permissions != std::filesystem::perms::unknown) {
        meta.mode = static_cast<std::uint32_t>(permissions) & 0x1FFU;
    }
#else
    const DWORD attributes = ::GetFileAttributesW(path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        meta.win_attributes = static_cast<std::uint32_t>(attributes);
    }
    meta.ntfs_acl = read_ntfs_acl(path);
#endif
    return meta;
}

auto make_entry(const std::filesystem::path &path, const std::string &name, EntryKind kind, const Meta &meta)
    -> EnumEntry {
    EnumEntry entry;
    entry.name = name;
    entry.path = io::to_utf8(path);
    entry.kind = kind;
    entry.size = kind == EntryKind::File ? meta.size : 0;
    entry.mtime = meta.mtime;
    entry.mode = meta.mode;
    entry.win_attributes = meta.win_attributes;
    entry.ntfs_acl = meta.ntfs_acl;
    return entry;
}

enum class Drop : std::uint8_t { No = 0, Hidden, System, Pattern };

auto drop_reason(const EnumOptions &options, const std::filesystem::path &path, const std::string &name)
    -> Drop {
    if (options.exclude_hidden && is_hidden(path)) {
        return Drop::Hidden;
    }
    if (options.exclude_system && is_system(path)) {
        return Drop::System;
    }
    const bool excluded = std::ranges::any_of(options.wildcards.exclude, [&](const std::string &pattern) {
        return wildcard_match(name, pattern, options.wildcards.ignore_case);
    });
    return excluded ? Drop::Pattern : Drop::No;
}

void note_drop(EnumReport &report, Drop reason) {
    switch (reason) {
    case Drop::Hidden:
        ++report.hidden_excluded;
        break;
    case Drop::System:
        ++report.system_excluded;
        break;
    case Drop::Pattern:
        ++report.pattern_excluded;
        break;
    case Drop::No:
        break;
    }
}

auto included_by_pattern(const EnumOptions &options, const std::string &name) -> bool {
    if (options.wildcards.include.empty()) {
        return true;
    }
    return std::ranges::any_of(options.wildcards.include, [&](const std::string &pattern) {
        return wildcard_match(name, pattern, options.wildcards.ignore_case);
    });
}

auto entry_name(const std::filesystem::path &path, const std::filesystem::path &base) -> std::string {
    std::string text = io::to_utf8(path.lexically_relative(base));
    std::replace(text.begin(), text.end(), '\\', '/');
    if (text == ".") {
        // The base directory itself: its contents land at the archive root, the way
        // "7z a out.zip ." drops the leading "./".
        return {};
    }
    if (text.empty() || text.starts_with("..")) {
        // Outside the base: strip the root/drive so the name stays relative (FR-CMP-10).
        text = io::to_utf8(path.relative_path());
        std::replace(text.begin(), text.end(), '\\', '/');
    }
    while (text.starts_with("./")) {
        text.erase(0, 2);
    }
    return text;
}

struct WalkContext {
    EnumOptions options;
    std::filesystem::path base;
    std::filesystem::path base_canonical;
    std::set<std::filesystem::path> visited;
    EnumReport report;
};

/// @brief Apply the link policy to one symbolic link and maybe emit its target's bytes.
void append_link(WalkContext &ctx, const std::filesystem::path &link, const std::string &name,
                 std::vector<EnumEntry> &out) {
    if (ctx.options.links == LinkPolicy::Skip) {
        ++ctx.report.symlinks_skipped;
        return;
    }
    std::error_code ec;
    const auto target_status = std::filesystem::status(link, ec);
    if (ec) {
        ++ctx.report.symlinks_skipped;
        return;
    }
    if (target_status.type() == std::filesystem::file_type::directory) {
        // Following directory links can build cycles; never follow them, count instead.
        ++ctx.report.symlink_dirs_skipped;
        return;
    }
    if (target_status.type() != std::filesystem::file_type::regular) {
        ++ctx.report.symlinks_skipped;
        return;
    }
    if (const Drop reason = drop_reason(ctx.options, link, name); reason != Drop::No) {
        note_drop(ctx.report, reason);
        return;
    }
    if (!included_by_pattern(ctx.options, name)) {
        ++ctx.report.pattern_excluded;
        return;
    }
    ec.clear();
    const auto target = std::filesystem::canonical(link, ec);
    if (ec || !within(ctx.base_canonical, target)) {
        // 05 §3: expanding a link must not pull bytes from outside the base.
        ++ctx.report.escapes_refused;
        return;
    }
    const Meta meta = read_meta(link);
    out.push_back(make_entry(link, name, EntryKind::File, meta));
    ctx.report.total_bytes += static_cast<std::uint64_t>(meta.size);
}

/// @brief Walk one directory; returns its entries with the directory itself first.
///
/// Every directory that passes the filters keeps its entry even when its subtree is
/// empty, so an intentionally empty directory is not silently lost. Include patterns
/// filter files only, which is what lets `--include *.txt` still produce the tree.
auto walk_directory(WalkContext &ctx, const std::filesystem::path &dir, const std::string &name)
    -> std::vector<EnumEntry> {
    std::vector<EnumEntry> out;
    std::error_code ec;
    const auto canonical_dir = std::filesystem::weakly_canonical(dir, ec);
    if (!ec && !ctx.visited.insert(canonical_dir).second) {
        ++ctx.report.cycles_skipped;
        return out;
    }

    std::vector<std::filesystem::directory_entry> children;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        children.push_back(*it);
    }
    if (ec) {
        std::string message = "cannot read directory \"";
        message += io::to_utf8(dir);
        message += '"';
        ctx.report.warnings.push_back(std::move(message));
        return out;
    }
    std::ranges::sort(children, [](const auto &left, const auto &right) {
        return io::to_utf8(left.path().filename()) < io::to_utf8(right.path().filename());
    });

    for (const auto &child : children) {
        const std::string leaf = io::to_utf8(child.path().filename());
        std::string child_name = name;
        if (!child_name.empty()) {
            child_name += '/';
        }
        child_name += leaf;
        std::error_code status_ec;
        const auto status = child.symlink_status(status_ec);
        if (status_ec) {
            std::string message = "cannot stat \"";
            message += io::to_utf8(child.path());
            message += '"';
            ctx.report.warnings.push_back(std::move(message));
            continue;
        }
        switch (status.type()) {
        case std::filesystem::file_type::symlink:
            append_link(ctx, child.path(), child_name, out);
            break;
        case std::filesystem::file_type::directory: {
            if (const Drop reason = drop_reason(ctx.options, child.path(), child_name); reason != Drop::No) {
                note_drop(ctx.report, reason);
                break;
            }
            if (!ctx.options.recursive) {
                out.push_back(make_entry(child.path(), child_name, EntryKind::Directory, read_meta(child.path())));
                break;
            }
            auto subtree = walk_directory(ctx, child.path(), child_name);
            out.insert(out.end(), std::make_move_iterator(subtree.begin()), std::make_move_iterator(subtree.end()));
            break;
        }
        case std::filesystem::file_type::regular: {
            if (const Drop reason = drop_reason(ctx.options, child.path(), child_name); reason != Drop::No) {
                note_drop(ctx.report, reason);
                break;
            }
            if (!included_by_pattern(ctx.options, child_name)) {
                ++ctx.report.pattern_excluded;
                break;
            }
            if (link_count_of(child.path()) > 1) {
                ++ctx.report.hardlinks_seen;
            }
            const Meta meta = read_meta(child.path());
            out.push_back(make_entry(child.path(), child_name, EntryKind::File, meta));
            ctx.report.total_bytes += static_cast<std::uint64_t>(meta.size);
            break;
        }
        default:
            ++ctx.report.special_skipped;
            break;
        }
    }

    if (!name.empty()) {
        out.insert(out.begin(), make_entry(dir, name, EntryKind::Directory, read_meta(dir)));
    }
    return out;
}

}  // namespace

auto wildcard_match(const std::string &name, const std::string &pattern, bool ignore_case) -> bool {
    if (name.empty() || pattern.empty()) {
        return false;
    }
    std::string normalized;
    normalized.reserve(pattern.size());
    for (const char value : pattern) {
        normalized.push_back(is_separator(value) ? '/' : value);
    }
    while (!normalized.empty() && normalized.front() == '/') {
        normalized.erase(normalized.begin());
    }
    if (normalized.empty()) {
        return false;
    }
    const auto pattern_parts = split_segments(normalized);
    const auto name_parts = split_segments(name);
    if (pattern_parts.empty() || name_parts.empty()) {
        return false;
    }
    if (pattern_parts.size() == 1) {
        // No separator: match the leaf at any depth (7-Zip rule for -i/-x).
        return match_segment(pattern_parts.front(), name_parts.back(), ignore_case);
    }
    if (pattern_parts.size() != name_parts.size()) {
        return false;
    }
    for (std::size_t i = 0; i < pattern_parts.size(); ++i) {
        if (!match_segment(pattern_parts[i], name_parts[i], ignore_case)) {
            return false;
        }
    }
    return true;
}

auto is_within(const std::string &base, const std::string &target) -> bool {
    std::error_code ec;
    const auto base_path = std::filesystem::weakly_canonical(io::to_path(base), ec);
    if (ec) {
        return false;
    }
    ec.clear();
    const auto target_path = std::filesystem::weakly_canonical(io::to_path(target), ec);
    if (ec) {
        return false;
    }
    return within(base_path, target_path);
}

auto enumerate(const std::vector<std::string> &roots, const EnumOptions &options) -> Result<EnumReport> {
    if (roots.empty()) {
        return Result<EnumReport>::failure(
            make_error(AzErrorCode::JobspecInvalid, "no inputs given", "name files or directories to add"));
    }

    WalkContext ctx{.options = options};
    std::error_code ec;
    ctx.base = options.base_dir.empty() ? std::filesystem::current_path(ec)
                                        : std::filesystem::absolute(io::to_path(options.base_dir), ec);
    if (ec) {
        return Result<EnumReport>::failure(
            make_error(AzErrorCode::IoDiskFull, "cannot resolve the base directory", "check the working directory"));
    }
    ctx.base = ctx.base.lexically_normal();
    ec.clear();
    ctx.base_canonical = std::filesystem::weakly_canonical(ctx.base, ec);
    if (ec) {
        ctx.base_canonical = ctx.base;
    }

    for (const std::string &root : roots) {
        ec.clear();
        const auto path = std::filesystem::absolute(io::to_path(root), ec).lexically_normal();
        if (ec) {
            return Result<EnumReport>::failure(
                make_error(AzErrorCode::JobspecInvalid, "cannot resolve input \"" + root + "\""));
        }
        ec.clear();
        const auto status = std::filesystem::symlink_status(path, ec);
        if (ec || status.type() == std::filesystem::file_type::not_found) {
            return Result<EnumReport>::failure(make_error(
                AzErrorCode::JobspecInvalid, "input does not exist: \"" + root + "\"",
                "relative inputs resolve against the base directory"));
        }
        const std::string name = entry_name(path, ctx.base);
        switch (status.type()) {
        case std::filesystem::file_type::symlink:
            append_link(ctx, path, name, ctx.report.entries);
            break;
        case std::filesystem::file_type::directory: {
            if (const Drop reason = drop_reason(options, path, name); reason != Drop::No) {
                note_drop(ctx.report, reason);
                break;
            }
            auto subtree = walk_directory(ctx, path, name);
            ctx.report.entries.insert(ctx.report.entries.end(), std::make_move_iterator(subtree.begin()),
                                      std::make_move_iterator(subtree.end()));
            break;
        }
        case std::filesystem::file_type::regular: {
            if (const Drop reason = drop_reason(options, path, name); reason != Drop::No) {
                note_drop(ctx.report, reason);
                break;
            }
            if (!included_by_pattern(options, name)) {
                ++ctx.report.pattern_excluded;
                break;
            }
            if (link_count_of(path) > 1) {
                ++ctx.report.hardlinks_seen;
            }
            const Meta meta = read_meta(path);
            ctx.report.entries.push_back(make_entry(path, name, EntryKind::File, meta));
            ctx.report.total_bytes += static_cast<std::uint64_t>(meta.size);
            break;
        }
        default:
            ++ctx.report.special_skipped;
            break;
        }
    }

    EnumReport report = std::move(ctx.report);
    if (report.symlinks_skipped > 0) {
        report.warnings.push_back(std::to_string(report.symlinks_skipped) +
                                  " symbolic links skipped (--follow-links expands file links)");
    }
    if (report.symlink_dirs_skipped > 0) {
        report.warnings.push_back(std::to_string(report.symlink_dirs_skipped) +
                                  " directory links skipped (following them can build cycles)");
    }
    if (report.escapes_refused > 0) {
        report.warnings.push_back(std::to_string(report.escapes_refused) +
                                  " link targets refused (resolve outside the base directory)");
    }
    if (report.hardlinks_seen > 0) {
        report.warnings.push_back(std::to_string(report.hardlinks_seen) +
                                  " paths with multiple hard links stored as regular files");
    }
    if (report.cycles_skipped > 0) {
        report.warnings.push_back(std::to_string(report.cycles_skipped) + " directory cycles skipped");
    }
    if (report.special_skipped > 0) {
        report.warnings.push_back(std::to_string(report.special_skipped) +
                                  " special files skipped (fifo/socket/device)");
    }
    return Result<EnumReport>::success(std::move(report));
}

}  // namespace az::fs
