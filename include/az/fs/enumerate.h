#pragma once

/// @file az/fs/enumerate.h
/// @brief Input-side resolution: filesystem walk, wildcard filter, link policy
///        (FR-CMP-05/08, 01 §3.1 "枚举(通配/列表文件/链接策略) → 过滤").
///
/// The compression and update pipelines take an already-resolved entry list, so this is
/// the layer that turns user intent (roots plus --include/--exclude plus a link policy)
/// into `EntryInfo`-shaped records. Path safety at write time still belongs to T2.2; what
/// this layer guarantees is that a followed link cannot pull bytes from outside the base
/// directory, and that every emitted name is relative and '/'-separated.
///
/// Wildcards follow 7-Zip's two-tier rule (FR-CMP-05, "语义与 7-Zip 对齐"):
///  - a pattern without a separator matches the entry's leaf name at any depth
///    (`*.tmp` drops `a/b.tmp` as well as `x.tmp`);
///  - a pattern with separators matches the whole relative name segment by segment,
///    so `build/*` covers `build/a.o` but not `build/sub/a.o`.
/// `*` matches any run (including none) inside one segment, `?` exactly one character;
/// both stop at a separator. Matching folds ASCII case on Windows only, mirroring the
/// filesystem the names came from.

#include <cstdint>
#include <string>
#include <vector>

#include "az/error.h"
#include "az/format/archive.h"

namespace az::fs {

/// @brief What to do with symbolic links (FR-CMP-08, 01 §8).
enum class LinkPolicy : std::uint8_t {
    Skip = 0,  ///< skip and count, the default
    Follow,    ///< expand file symlinks; targets must resolve inside the base directory
};

/// @brief Include/exclude pattern sets.
struct Wildcards {
    std::vector<std::string> include;  ///< empty = everything is included
    std::vector<std::string> exclude;  ///< always applied first
    bool ignore_case = false;          ///< ASCII case folding; callers set it on Windows
};

/// @brief Walk settings.
struct EnumOptions {
    bool recursive = true;                 ///< descend into subdirectories
    LinkPolicy links = LinkPolicy::Skip;   ///< symlink policy
    bool exclude_hidden = false;           ///< FR-CMP-05 hidden files
    bool exclude_system = false;           ///< FR-CMP-05 system files (Windows attributes)
    std::string base_dir;                  ///< names are relative to this; empty = cwd
    Wildcards wildcards;                   ///< include/exclude filters
};

/// @brief One resolved input, ready to be handed to a writer.
struct EnumEntry {
    std::string name;                        ///< relative, '/'-separated archive name
    std::string path;                        ///< on-disk path
    format::EntryKind kind = format::EntryKind::File;
    std::int64_t size = 0;                   ///< bytes for regular files, 0 otherwise
    std::uint64_t mtime = 0;                 ///< Unix seconds UTC
    std::uint32_t mode = 0;                  ///< POSIX permission bits (0 on Windows)
    std::uint32_t win_attributes = 0;        ///< Windows FILE_ATTRIBUTE_* (0 elsewhere)
    std::string ntfs_acl;                    ///< self-relative SECURITY_DESCRIPTOR, empty when absent
    std::string link_target;                 ///< empty: links are never stored as links here
};

/// @brief Result of one enumeration, counters included so the CLI can report honestly.
struct EnumReport {
    std::vector<EnumEntry> entries;          ///< deterministic order: dirs before children
    std::vector<std::string> warnings;       ///< human-readable skip notices
    std::size_t symlinks_skipped = 0;        ///< FR-CMP-08 default policy
    std::size_t symlink_dirs_skipped = 0;    ///< directory links are never followed (cycles)
    std::size_t hardlinks_seen = 0;          ///< paths with link count > 1, stored as files
    std::size_t hidden_excluded = 0;         ///< excluded by attribute, not by pattern
    std::size_t system_excluded = 0;         ///< same, system attribute
    std::size_t escapes_refused = 0;         ///< followed link resolved outside the base
    std::size_t cycles_skipped = 0;          ///< directory junction/symlink loop guard
    std::size_t pattern_excluded = 0;        ///< dropped by --include/--exclude
    std::size_t special_skipped = 0;         ///< fifo/socket/device nodes
    std::uint64_t total_bytes = 0;           ///< sum of regular-file sizes
};

/// @brief Resolve roots into archive entries.
///
/// Roots may be files or directories; a directory root is walked and contributes its own
/// entry plus (recursively) its contents. Explicit entries always go through the same
/// include/exclude filters, so `-x` behaves the same for a named file and for a walked one.
///
/// @param roots Filesystem paths (files, directories or symlinks).
/// @param options Walk, filter and link settings.
/// @return Entries and counters, or JobspecInvalid when a root does not exist.
[[nodiscard]] auto enumerate(const std::vector<std::string> &roots, const EnumOptions &options) -> Result<EnumReport>;

/// @brief 7-Zip-style wildcard match against one relative name.
/// @param name Relative entry name ('/'-separated, no leading separator).
/// @param pattern Pattern; backslashes are normalised to '/'.
/// @param ignore_case ASCII case folding.
/// @return true when the pattern matches.
[[nodiscard]] auto wildcard_match(const std::string &name, const std::string &pattern, bool ignore_case) -> bool;

/// @brief Whether @p target resolves inside @p base after following links.
///
/// Shared by the link policy and by callers that need the same containment test. Both
/// paths are canonicalised, so a lexical `..` or a symlinked parent cannot fake a pass.
///
/// @param base Containment root.
/// @param target Path to test.
/// @return true when target is base itself or below it.
[[nodiscard]] auto is_within(const std::string &base, const std::string &target) -> bool;

}  // namespace az::fs
