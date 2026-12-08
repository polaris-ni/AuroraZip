/// @file tests/utest_pathsafe.cpp
/// @brief Path-escape sample gate for `az::fs::sanitize_path` (TASK.md T2.2, 05 §3).
///
/// The committed corpus `tests/corpus/path_escape_cases.tsv` carries at least 50 names in
/// each refusal class from SRS 8.4: traversal, absolute, UNC, drive-letter, NTFS ADS and
/// symlink targets. Every rejection row must fail with `PathEscapeDetected`; the accept
/// rows are positive controls. A live symlink/hardlink under the destination root proves
/// the resolver, not just the string rules, refuses to leave the root.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "az/fs/sanitize.h"
#include "az/io/path.h"

namespace stdfs = std::filesystem;

namespace {

int g_failures = 0;

void expect(bool condition, const std::string &what) {
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    }
}

struct Row {
    std::string category;
    std::string name;
    std::string expect;
    std::string normalized;
};

auto split_tabs(const std::string &line) -> std::vector<std::string> {
    std::vector<std::string> fields;
    std::size_t start = 0;
    for (;;) {
        const std::size_t tab = line.find('\t', start);
        fields.push_back(line.substr(start, tab == std::string::npos ? line.size() - start : tab - start));
        if (tab == std::string::npos) {
            return fields;
        }
        start = tab + 1;
    }
}

auto load_corpus(const std::string &path) -> std::vector<Row> {
    std::vector<Row> rows;
    std::ifstream input{path, std::ios::binary};
    if (!input) {
        std::fprintf(stderr, "FAIL: cannot open corpus %s\n", path.c_str());
        ++g_failures;
        return rows;
    }
    std::string line;
    bool first = true;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (first) {
            first = false;
            continue;  // header
        }
        if (line.empty()) {
            continue;
        }
        const std::vector<std::string> fields = split_tabs(line);
        if (fields.size() < 3) {
            std::fprintf(stderr, "FAIL: malformed corpus line: %s\n", line.c_str());
            ++g_failures;
            continue;
        }
        rows.push_back(Row{.category = fields[0],
                           .name = fields[1],
                           .expect = fields[2],
                           .normalized = fields.size() > 3 ? fields[3] : std::string{}});
    }
    return rows;
}

void test_corpus(const std::vector<Row> &rows) {
    std::vector<std::string> categories;
    for (const Row &row : rows) {
        if (std::find(categories.begin(), categories.end(), row.category) == categories.end()) {
            categories.push_back(row.category);
        }
    }
    for (const std::string &category : categories) {
        const std::size_t count = static_cast<std::size_t>(
            std::count_if(rows.begin(), rows.end(), [&](const Row &row) { return row.category == category; }));
        if (category != "accept") {
            expect(count >= 50, "category " + category + " has at least 50 samples (got " + std::to_string(count) + ")");
        }
    }

    for (const Row &row : rows) {
        if (row.category == "link-target") {
            expect(az::fs::link_target_escapes(row.name), "link target refused: " + row.name);
            continue;
        }
        auto result = az::fs::sanitize_path({}, row.name);
        if (row.expect == "reject") {
            expect(!result.ok() && result.error().code == az::AzErrorCode::PathEscapeDetected,
                   "name refused: [" + row.category + "] " + row.name);
        } else {
            expect(result.ok(), "positive name accepted: " + row.name);
            if (result.ok()) {
                expect(result.value().name == row.normalized,
                       "normalised name: " + row.name + " -> " + result.value().name);
            }
        }
    }
}

void test_destination_resolution() {
    const stdfs::path base{AZ_INTEROP_DIR};
    const stdfs::path root = base / "root";
    const stdfs::path outside = base / "outside";
    std::error_code ec;
    stdfs::remove_all(root, ec);
    stdfs::remove_all(outside, ec);
    stdfs::create_directories(root / "inside", ec);
    stdfs::create_directories(outside, ec);
    expect(!ec, "create destination roots");
    const std::string root_text = az::io::to_utf8(root);

    {
        std::ofstream secret{outside / "secret.txt", std::ios::binary};
        secret << "outside";
    }
    ec.clear();
    stdfs::create_symlink(outside, root / "escape", ec);
    if (!ec) {
        auto result = az::fs::sanitize_path(root_text, "escape/secret.txt");
        expect(!result.ok() && result.error().code == az::AzErrorCode::PathEscapeDetected,
               "entry through a symlink to the outside is refused");
        auto plain = az::fs::sanitize_path(root_text, "inside/plain.txt");
        expect(plain.ok(), "ordinary nested entry stays accepted");
    } else {
        std::fprintf(stderr, "[skip] symlink privilege unavailable: %s\n", ec.message().c_str());
    }

    ec.clear();
    stdfs::create_hard_link(outside / "secret.txt", root / "hard.txt", ec);
    if (!ec) {
        auto result = az::fs::sanitize_path(root_text, "hard.txt");
        expect(!result.ok() && result.error().code == az::AzErrorCode::PathEscapeDetected,
               "existing multi-hard-link destination is refused");
    } else {
        std::fprintf(stderr, "[skip] hardlink creation unavailable: %s\n", ec.message().c_str());
    }
}

void test_edge_cases() {
    const std::string with_nul{"a\0b", 3};
    auto nul = az::fs::sanitize_path({}, with_nul);
    expect(!nul.ok() && nul.error().code == az::AzErrorCode::PathEscapeDetected, "NUL byte is refused");
    auto default_stream = az::fs::sanitize_path({}, "dir/file.txt::$DATA");
    expect(default_stream.ok() && default_stream.value().name == "dir/file.txt",
           "the unnamed ::$DATA stream is normalised away");
    auto named_stream = az::fs::sanitize_path({}, "dir/file.txt:$DATA");
    expect(!named_stream.ok(), "a named NTFS stream is refused");
    expect(az::fs::link_target_escapes("a/../b") == false, "link target staying inside is allowed");
    expect(az::fs::link_target_escapes("a/../../b") == true, "link target climbing above is refused");
}

}  // namespace

auto main() -> int {
    const std::string corpus = std::string{AZ_REPO_ROOT} + "/tests/corpus/path_escape_cases.tsv";
    const std::vector<Row> rows = load_corpus(corpus);
    expect(!rows.empty(), "corpus is not empty");
    test_corpus(rows);
    test_destination_resolution();
    test_edge_cases();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d path sanitizer check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("path sanitizer checks passed (%zu corpus rows)\n", rows.size());
    return 0;
}
