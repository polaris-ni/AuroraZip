/// @file tests/utest_fs.cpp
/// @brief Input-side resolution tests (TASK.md T1.10, FR-CMP-05/08/11).
///
/// Three areas:
///  - wildcard matching: the 7-Zip two-tier rule (leaf patterns at any depth, path
///    patterns segment by segment), `?`, separator normalisation, case folding;
///  - @listfile decoding: BOM wins, no-BOM tries strict UTF-8 then the system code page,
///    CR/LF/CRLF, empty lines skipped, 100 000 lines parsed inside the 2 s budget;
///  - enumeration: deterministic order, filters, hidden/system exclusion, hardlink
///    counting, link policy (skip / follow / escape refusal), and an end-to-end hand-off
///    into the update layer so the names it produces are provably archive-ready.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <ranges>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "az/codec/codec.h"
#include "az/fs/enumerate.h"
#include "az/fs/listfile.h"
#include "az/format/archive.h"
#include "az/format/registry.h"
#include "az/update.h"

#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

namespace {

int g_failures = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 断言计数按本测试框架惯例集中一处

void expect(bool condition, const std::string &what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

auto work_dir() -> std::filesystem::path {
    const std::filesystem::path root = std::filesystem::path{AZ_INTEROP_DIR} / "fs";
    std::filesystem::create_directories(root);
    return root;
}

void write_bytes(const std::filesystem::path &path, const std::vector<std::uint8_t> &bytes) {
    std::FILE *file = std::fopen(path.string().c_str(), "wb");
    if (file == nullptr) {
        return;
    }
    if (!bytes.empty()) {
        std::fwrite(bytes.data(), 1, bytes.size(), file);
    }
    std::fclose(file);
}

void write_text(const std::filesystem::path &path, const std::string &text) {
    write_bytes(path, std::vector<std::uint8_t>(text.begin(), text.end()));
}

auto names_of(const az::fs::EnumReport &report) -> std::vector<std::string> {
    std::vector<std::string> names;
    names.reserve(report.entries.size());
    for (const auto &entry : report.entries) {
        names.push_back(entry.name);
    }
    return names;
}

auto contains(const std::vector<std::string> &names, const std::string &name) -> bool {
    return std::ranges::any_of(names, [&name](const std::string &candidate) { return candidate == name; });
}

void test_wildcards() {
    using az::fs::wildcard_match;

    expect(wildcard_match("a/b/c.txt", "*.txt", false), "leaf pattern matches at any depth");
    expect(!wildcard_match("a/b/c.txt.bak", "*.txt", false), "leaf pattern needs the suffix");
    expect(wildcard_match("c.txt", "*.txt", false), "leaf pattern matches a top-level name");
    expect(wildcard_match("build/a.o", "build/*", false), "path pattern matches one segment");
    expect(!wildcard_match("build/sub/a.o", "build/*", false), "path pattern does not cross a separator");
    expect(wildcard_match("build/sub/a.o", "build/*/*", false), "path pattern matches two segments");
    expect(wildcard_match("build/a.o", "build/a.?", false), "? matches exactly one character");
    expect(!wildcard_match("build/a.o", "build/a.??", false), "? is not optional");
    expect(wildcard_match("abc", "a?c", false), "? sits in the middle");
    expect(!wildcard_match("ac", "a?c", false), "? requires the character");
    expect(wildcard_match("ABC.TXT", "*.txt", true), "case folding applies when asked");
    expect(!wildcard_match("ABC.TXT", "*.txt", false), "case is significant by default");
    expect(wildcard_match("dir/x.tmp", "dir\\*.tmp", false), "backslash patterns are normalised");
    expect(wildcard_match("dir/sub/x.tmp", "x.tmp", false), "bare name still matches the leaf");
    expect(!wildcard_match("x.tmp", "", false), "empty pattern matches nothing");
    expect(!wildcard_match("", "*", false), "empty name matches nothing");
    expect(wildcard_match("a/b", "a/*", false), "trailing segment glob matches one component");
}

void test_listfile(const std::filesystem::path &dir) {
    const std::filesystem::path root = dir / "listfile";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);

    // UTF-8 with BOM, mixed CRLF and a blank line.
    {
        std::vector<std::uint8_t> bytes = {0xEFU, 0xBBU, 0xBFU};
        const std::string body = "alpha.txt\r\nbeta.txt\r\n\r\ngamma.txt";
        bytes.insert(bytes.end(), body.begin(), body.end());
        const auto path = root / "utf8_bom.txt";
        write_bytes(path, bytes);
        auto parsed = az::fs::read_list_file(path.string());
        expect(static_cast<bool>(parsed), "utf-8 BOM list file parses");
        if (parsed) {
            expect(parsed.value().encoding == "utf-8-bom", "utf-8 BOM is reported");
            expect(parsed.value().lines == 3, "blank lines are skipped");
            expect(parsed.value().paths.size() == 3 && parsed.value().paths[0] == "alpha.txt" &&
                       parsed.value().paths[2] == "gamma.txt",
                   "utf-8 BOM paths keep their order");
        }
    }

    // UTF-16LE with BOM.
    {
        const std::string body = "alpha.txt\r\nbeta.txt\n";
        std::vector<std::uint8_t> bytes = {0xFFU, 0xFEU};
        for (const char value : body) {
            bytes.push_back(static_cast<std::uint8_t>(value));
            bytes.push_back(0);
        }
        const auto path = root / "utf16le.txt";
        write_bytes(path, bytes);
        auto parsed = az::fs::read_list_file(path.string());
        expect(static_cast<bool>(parsed), "utf-16le list file parses");
        if (parsed) {
            expect(parsed.value().encoding == "utf-16le", "utf-16le is reported");
            expect(parsed.value().paths.size() == 2 && parsed.value().paths[1] == "beta.txt",
                   "utf-16le decodes to UTF-8 names");
        }
    }

    // UTF-16BE with BOM.
    {
        const std::string body = "one.txt\ntwo.txt";
        std::vector<std::uint8_t> bytes = {0xFEU, 0xFFU};
        for (const char value : body) {
            bytes.push_back(0);
            bytes.push_back(static_cast<std::uint8_t>(value));
        }
        const auto path = root / "utf16be.txt";
        write_bytes(path, bytes);
        auto parsed = az::fs::read_list_file(path.string());
        expect(static_cast<bool>(parsed), "utf-16be list file parses");
        if (parsed) {
            expect(parsed.value().encoding == "utf-16be", "utf-16be is reported");
            expect(parsed.value().paths.size() == 2 && parsed.value().paths[0] == "one.txt",
                   "utf-16be decodes in the right byte order");
        }
    }

    // No BOM, valid UTF-8 with a non-ASCII name (bytes built here, no CJK literal in source).
    {
        std::vector<std::uint8_t> bytes = {0xE4U, 0xB8U, 0xADU, 0xE6U, 0x96U, 0x87U, '.', 't', 'x', 't'};
        const auto path = root / "utf8_plain.txt";
        write_bytes(path, bytes);
        auto parsed = az::fs::read_list_file(path.string());
        expect(static_cast<bool>(parsed), "no-BOM utf-8 list file parses");
        if (parsed) {
            expect(parsed.value().encoding == "utf-8", "valid UTF-8 without BOM is detected");
            expect(parsed.value().paths.size() == 1 &&
                       parsed.value().paths[0] == std::string(bytes.begin(), bytes.end()),
                   "non-ASCII UTF-8 bytes survive decoding");
        }
    }

    // No BOM, not valid UTF-8: falls back to the system code page instead of failing.
    {
        const std::vector<std::uint8_t> bytes = {0xE9U, '.', 't', 'x', 't'};
        const auto path = root / "ansi.txt";
        write_bytes(path, bytes);
        auto parsed = az::fs::read_list_file(path.string());
        expect(static_cast<bool>(parsed), "invalid UTF-8 falls back to ANSI");
        if (parsed) {
            expect(parsed.value().encoding == "ansi", "ANSI fallback is reported");
            expect(parsed.value().paths.size() == 1, "ANSI fallback still yields a line");
        }
    }

    // Missing file is an error, not an empty list.
    expect(!az::fs::read_list_file((root / "nope.txt").string()), "missing list file is rejected");

    // 100 000 lines inside the 2 s budget (FR-CMP-11).
    {
        std::string body;
        body.reserve(static_cast<std::size_t>(100000) * 16U);
        for (int i = 0; i < 100000; ++i) {
            body += "file_";
            body += std::to_string(i);
            body += ".dat\n";
        }
        const auto path = root / "big.txt";
        write_text(path, body);
        const auto started = std::chrono::steady_clock::now();
        auto parsed = az::fs::read_list_file(path.string());
        const auto elapsed = std::chrono::steady_clock::now() - started;
        const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
        expect(static_cast<bool>(parsed), "100k-line list file parses");
        if (parsed) {
            expect(parsed.value().lines == 100000, "100k lines are all kept");
            expect(millis < 2000, "100k lines parse well inside 2 s (took " + std::to_string(millis) + " ms)");
        }
    }
}

/// @brief Build the tree used by the enumeration tests.
auto build_tree(const std::filesystem::path &dir) -> std::filesystem::path {
    const std::filesystem::path root = dir / "tree";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "sub" / "deep");
    std::filesystem::create_directories(root / "empty");
    write_text(root / "alpha.txt", "alpha payload");
    write_text(root / "beta.bin", "beta payload");
    write_text(root / "bulk.log", "log payload");
    write_text(root / "sub" / "gamma.txt", "gamma payload");
    write_text(root / "sub" / "deep" / "delta.txt", "delta payload");
    write_text(root / ".hidden.txt", "hidden payload");
#ifdef _WIN32
    ::SetFileAttributesW((root / ".hidden.txt").c_str(), FILE_ATTRIBUTE_HIDDEN);
#endif
    return root;
}

void test_enumerate(const std::filesystem::path &dir) {
    const std::filesystem::path base = dir / "enum";
    std::filesystem::create_directories(base);
    const std::filesystem::path root = build_tree(base);

    az::fs::EnumOptions options;
    options.base_dir = base.string();
    options.wildcards.ignore_case =
#ifdef _WIN32
        true;
#else
        false;
#endif

    auto full = az::fs::enumerate({root.string()}, options);
    expect(static_cast<bool>(full), "enumerate walks a tree");
    if (!full) {
        std::fprintf(stderr, "  detail: %s\n", full.error().message.c_str());
        return;
    }
    // Children are sorted by name regardless of type, so "sub/deep" precedes "sub/gamma.txt".
    const std::vector<std::string> expected = {
        "tree",          "tree/.hidden.txt",  "tree/alpha.txt",      "tree/beta.bin", "tree/bulk.log",
        "tree/empty",    "tree/sub",          "tree/sub/deep",       "tree/sub/deep/delta.txt",
        "tree/sub/gamma.txt",
    };
    const auto got = names_of(full.value());
    expect(got == expected, "recursive walk yields the deterministic dirs-first order");
    if (got != expected) {
        for (const auto &name : got) {
            std::fprintf(stderr, "  got: %s\n", name.c_str());
        }
    }
    expect(full.value().total_bytes == 13 + 12 + 11 + 13 + 13 + 14, "total bytes add up");

    // Same tree, same order: no dependence on filesystem iteration order.
    auto again = az::fs::enumerate({root.string()}, options);
    expect(static_cast<bool>(again) && names_of(again.value()) == got, "enumeration is repeatable");

    // exclude *.log: leaf rule drops bulk.log at this depth.
    options.wildcards.exclude = {"*.log"};
    auto no_log = az::fs::enumerate({root.string()}, options);
    expect(static_cast<bool>(no_log) && !contains(names_of(no_log.value()), "tree/bulk.log"),
           "exclude drops the matching leaf");
    expect(static_cast<bool>(no_log) && no_log.value().pattern_excluded >= 1, "exclusion is counted");

    // exclude tree/sub/*: the pattern matches sub's direct children, and a matched
    // directory is pruned with its subtree (7-Zip's -x on a directory).
    options.wildcards.exclude = {"tree/sub/*"};
    auto shallow = az::fs::enumerate({root.string()}, options);
    expect(static_cast<bool>(shallow) && !contains(names_of(shallow.value()), "tree/sub/gamma.txt"),
           "path exclude drops the direct child");
    expect(static_cast<bool>(shallow) && !contains(names_of(shallow.value()), "tree/sub/deep/delta.txt"),
           "an excluded directory is pruned with its subtree");
    expect(static_cast<bool>(shallow) && contains(names_of(shallow.value()), "tree/sub"),
           "the excluded directory's parent stays");

    // include *.txt: only .txt files, but the directory skeleton stays.
    options.wildcards.exclude.clear();
    options.wildcards.include = {"*.txt"};
    auto only_txt = az::fs::enumerate({root.string()}, options);
    expect(static_cast<bool>(only_txt), "include filter runs");
    if (only_txt) {
        const auto names = names_of(only_txt.value());
        expect(contains(names, "tree/alpha.txt") && contains(names, "tree/sub/deep/delta.txt"),
               "include keeps matching files at any depth");
        expect(!contains(names, "tree/beta.bin") && !contains(names, "tree/bulk.log"),
               "include drops non-matching files");
        expect(contains(names, "tree/sub") && contains(names, "tree/sub/deep"),
               "include keeps the directory skeleton");
    }
    options.wildcards.include.clear();

    // Hidden attribute: excluded only when asked.
    az::fs::EnumOptions hidden_options = options;
    hidden_options.exclude_hidden = true;
    auto no_hidden = az::fs::enumerate({root.string()}, hidden_options);
    expect(static_cast<bool>(no_hidden) && !contains(names_of(no_hidden.value()), "tree/.hidden.txt"),
           "hidden files are excluded on request");
    expect(static_cast<bool>(no_hidden) && no_hidden.value().hidden_excluded == 1, "hidden exclusion is counted");

    // Non-recursive: immediate children only, subdirectories appear but are not walked.
    az::fs::EnumOptions flat_options = options;
    flat_options.recursive = false;
    auto flat = az::fs::enumerate({root.string()}, flat_options);
    expect(static_cast<bool>(flat), "non-recursive walk runs");
    if (flat) {
        const std::vector<std::string> flat_expected = {"tree",           "tree/.hidden.txt", "tree/alpha.txt",
                                                        "tree/beta.bin",   "tree/bulk.log",    "tree/empty",
                                                        "tree/sub"};
        expect(names_of(flat.value()) == flat_expected, "non-recursive walk stops at the first level");
    }

    // A single file root contributes exactly one entry.
    auto single = az::fs::enumerate({(root / "alpha.txt").string()}, options);
    expect(static_cast<bool>(single) && names_of(single.value()) == std::vector<std::string>{"tree/alpha.txt"},
           "file roots keep their relative name");

    // Missing input is an error.
    expect(!az::fs::enumerate({(root / "no-such-file").string()}, options), "missing root is rejected");
}

void test_links(const std::filesystem::path &dir) {
    const std::filesystem::path base = dir / "links";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    write_text(base / "alpha.txt", "alpha payload");
    const std::filesystem::path outside = dir / "outside.txt";
    write_text(outside, "outside payload");

    az::fs::EnumOptions options;
    options.base_dir = base.string();

    // Hard links: counted, stored as regular files (decided scope for FR-CMP-08).
    {
        std::error_code ec;
        std::filesystem::create_hard_link(base / "alpha.txt", base / "alpha_link.txt", ec);
        if (!ec) {
            auto report = az::fs::enumerate({base.string()}, options);
            expect(static_cast<bool>(report), "hardlink tree enumerates");
            if (report) {
                expect(contains(names_of(report.value()), "alpha_link.txt"),
                       "hardlink path is stored as a regular file");
                expect(report.value().hardlinks_seen >= 2, "hardlinks are counted");
            }
            std::filesystem::remove(base / "alpha_link.txt", ec);
        } else {
            std::printf("utest_fs: SKIP hardlink case (%s)\n", ec.message().c_str());
        }
    }

    // Symbolic links: creating one needs privileges on Windows; skip cleanly when denied.
    std::error_code ec;
    std::filesystem::create_symlink(base / "alpha.txt", base / "link.txt", ec);
    if (ec) {
        std::printf("utest_fs: SKIP symlink cases (%s)\n", ec.message().c_str());
        return;
    }
    std::filesystem::create_symlink(outside, base / "escape.txt", ec);
    const bool escape_created = !ec;

    auto skipped = az::fs::enumerate({base.string()}, options);
    expect(static_cast<bool>(skipped), "skip-policy enumeration runs");
    if (skipped) {
        expect(!contains(names_of(skipped.value()), "links/link.txt"), "symlinks are skipped by default");
        expect(skipped.value().symlinks_skipped >= 1, "skipped symlinks are counted");
    }

    options.links = az::fs::LinkPolicy::Follow;
    auto followed = az::fs::enumerate({(base / "link.txt").string()}, options);
    expect(static_cast<bool>(followed), "follow-policy enumeration runs");
    if (followed) {
        expect(names_of(followed.value()) == std::vector<std::string>{"link.txt"},
               "followed link keeps the link's own name");
        expect(followed.value().entries.size() == 1 && followed.value().entries[0].kind == az::format::EntryKind::File &&
                   followed.value().entries[0].size == 13,
               "followed link reports the target's payload size");
    }

    if (escape_created) {
        auto escaping = az::fs::enumerate({(base / "escape.txt").string()}, options);
        expect(static_cast<bool>(escaping) && escaping.value().escapes_refused == 1,
               "link escaping the base is refused");
        expect(static_cast<bool>(escaping) && escaping.value().entries.empty(),
               "refused link contributes no entry");
        std::filesystem::remove(base / "escape.txt");
    }
    std::filesystem::remove(base / "link.txt");
}

void test_is_within(const std::filesystem::path &dir) {
    const std::filesystem::path base = dir / "within";
    std::filesystem::create_directories(base / "sub");
    write_text(base / "sub" / "file.txt", "payload");
    expect(az::fs::is_within(base.string(), (base / "sub" / "file.txt").string()), "child path is within base");
    expect(az::fs::is_within(base.string(), base.string()), "base is within itself");
    expect(!az::fs::is_within(base.string(), dir.string()), "parent is not within base");
    expect(!az::fs::is_within(base.string(), (base / "sub" / ".." / ".." / "outside.txt").string()),
           "a lexical escape is resolved before the test");
}

/// @brief Hand the enumeration straight to the update layer: names must be archive-ready.
void test_handoff(const std::filesystem::path &dir) {
    const std::filesystem::path base = dir / "handoff";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base / "pack" / "nested");
    write_text(base / "pack" / "one.txt", "one payload");
    write_text(base / "pack" / "two.bin", "two payload");
    write_text(base / "pack" / "nested" / "three.txt", "three payload");

    az::fs::EnumOptions options;
    options.base_dir = base.string();
    auto report = az::fs::enumerate({(base / "pack").string()}, options);
    expect(static_cast<bool>(report), "handoff enumeration runs");
    if (!report) {
        return;
    }

    az::update::Request request;
    request.mode = az::update::Mode::Add;
    request.archive = (base / "pack.zip").string();
    request.create.codec = "store";
    request.create.solid = false;
    request.create.threads = 1;
    std::filesystem::remove(request.archive);
    for (const auto &entry : report.value().entries) {
        az::update::Input input;
        input.name = entry.name;
        input.path = entry.path;
        input.kind = entry.kind;
        input.size = entry.size;
        input.mtime = entry.mtime;
        input.mode_bits = entry.mode;
        request.inputs.push_back(std::move(input));
    }
    auto applied = az::update::apply(request);
    expect(static_cast<bool>(applied), "enumerated entries are accepted by the update layer");
    if (!applied) {
        std::fprintf(stderr, "  detail: %s\n", applied.error().message.c_str());
        return;
    }

    az::format::OpenOptions open;
    open.path = request.archive;
    auto opened = az::format::FormatRegistry::instance().open_reader(az::format::Format::Zip, open);
    expect(static_cast<bool>(opened), "handoff archive reopens");
    if (!opened) {
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed), "handoff archive lists");
    if (!listed) {
        return;
    }
    auto archived = std::vector<std::string>{};
    for (const auto &entry : listed.value()) {
        archived.push_back(entry.path);
    }
    expect(archived == names_of(report.value()), "archive entry names equal the enumeration order");
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    try {
        az::codec::register_builtins();
        az::codec::register_thirdparty();
        az::codec::register_lzma();
        az::format::register_builtin_containers();

        const std::filesystem::path dir = work_dir();
        test_wildcards();
        test_listfile(dir);
        test_enumerate(dir);
        test_links(dir);
        test_is_within(dir);
        test_handoff(dir);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", e.what());
        ++g_failures;
    } catch (...) {
        std::fprintf(stderr, "FAIL: unexpected non-standard exception\n");
        ++g_failures;
    }

    if (g_failures == 0) {
        std::printf("utest_fs: all checks passed\n");
    }
    return g_failures;
}
