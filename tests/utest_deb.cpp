/// @file tests/utest_deb.cpp
/// @brief Debian package reader tests (TASK.md T1.6, FR-FMT-05).
///
/// A `.deb` is presented as its `ar` members, which is what libarchive and 7-Zip show
/// (the tarballs inside stay tarballs; unpacking them is the caller's next step). The
/// corpus covers a standard three-member package and one that uses the GNU `//` long-name
/// table, plus a malformed header that must be refused rather than half-listed.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "az/engine.h"
#include "az/format/archive.h"
#include "az/format/format.h"
#include "az/format/registry.h"

#ifndef AZ_REPO_ROOT
#define AZ_REPO_ROOT "."
#endif

#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

namespace {

using az::AzErrorCode;
using az::format::EntryKind;
using az::format::Format;

int g_failures = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 断言计数按本测试框架惯例集中一处

void expect(bool condition, const std::string &what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

auto corpus(const std::string &name) -> std::string { return std::string{AZ_REPO_ROOT} + "/tests/corpus/" + name; }

auto open_deb(const std::string &path) -> az::Result<std::unique_ptr<az::format::IArchiveReader>> {
    az::format::OpenOptions options;
    options.path = path;
    return az::format::FormatRegistry::instance().open_reader(Format::Deb, options);
}

auto drain(az::format::IArchiveReader &reader, std::size_t index) -> std::vector<std::uint8_t> {
    auto sink = reader.open_entry(index, nullptr);
    if (!sink) {
        expect(false, "cannot open member " + std::to_string(index) + ": " + sink.error().message);
        return {};
    }
    std::vector<std::uint8_t> bytes;
    auto drained = az::format::drain_to_vector(*sink.value(), bytes);
    expect(static_cast<bool>(drained), "cannot drain member " + std::to_string(index));
    return bytes;
}

void test_package(const std::string &path) {
    auto opened = open_deb(path);
    expect(static_cast<bool>(opened), "a standard deb opens");
    if (!opened) {
        return;
    }
    auto &reader = *opened.value();
    auto listed = reader.list();
    expect(static_cast<bool>(listed), "the member listing succeeds");
    if (!listed) {
        return;
    }
    const auto &entries = listed.value();
    expect(entries.size() == 3, "three members are listed");
    if (entries.size() == 3) {
        expect(entries[0].path == "debian-binary" && entries[0].size == 4, "debian-binary first, four bytes");
        expect(entries[1].path == "control.tar.gz" && entries[1].size > 0, "the control tarball");
        expect(entries[2].path == "data.tar.xz" && entries[2].size > 0, "the data tarball");
        expect(entries[0].kind == EntryKind::File, "ar members are files");
        expect(entries[0].mtime == 1700000000ULL, "the decimal mtime becomes Unix seconds");
        expect((entries[0].mode & 0777U) == 0644U, "the octal mode is reported");
    }
    const auto binary = drain(reader, 0);
    expect(std::string(binary.begin(), binary.end()) == "2.0\n", "debian-binary payload is verbatim");
    const auto control = drain(reader, 1);
    expect(control.size() >= 2 && control[0] == 0x1F && control[1] == 0x8B, "control.tar.gz keeps its gzip framing");
    const auto data = drain(reader, 2);
    const std::vector<std::uint8_t> xz_magic = {0xFD, 0x37, 0x7A, 0x58, 0x5A, 0x00};
    expect(data.size() >= xz_magic.size() &&
               std::equal(xz_magic.begin(), xz_magic.end(), data.begin()),
           "data.tar.xz keeps its xz framing");

    auto meta = reader.meta();
    expect(static_cast<bool>(meta), "meta succeeds");
    if (meta) {
        expect(meta.value().format == Format::Deb, "the format is reported");
        expect(meta.value().entry_count == 3, "the entry count is reported");
        expect(meta.value().total_size == static_cast<std::int64_t>(4 + entries[1].size + entries[2].size),
               "the member sizes add up");
        expect(meta.value().packed_size > 0, "the on-disk size is reported");
    }
}

void test_long_names(const std::string &path) {
    auto opened = open_deb(path);
    expect(static_cast<bool>(opened), "a GNU long-name ar opens");
    if (!opened) {
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed) && listed.value().size() == 3, "the name table itself is not listed");
    if (!listed || listed.value().size() != 3) {
        return;
    }
    const auto &entries = listed.value();
    expect(entries[0].path == "control.tar.gz" && entries[0].size == 23, "the first long-name reference resolves");
    expect(entries[1].path == "data.tar.xz" && entries[1].size == 20, "the second reference resolves");
    expect(entries[2].path == "a-really-long-member-name.txt" && entries[2].size == 19,
           "a name longer than the 16-byte field resolves through the table");
    const auto payload = drain(*opened.value(), 2);
    expect(std::string(payload.begin(), payload.end()) == "long member payload", "the long-name payload is intact");
}

void test_bsd_long_name(const std::string &path) {
    auto opened = open_deb(path);
    expect(static_cast<bool>(opened), "a BSD long-name ar opens");
    if (!opened) {
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed) && listed.value().size() == 1, "one member is listed");
    if (!listed || listed.value().size() != 1) {
        return;
    }
    expect(listed.value()[0].path == "a-bsd-long-member-name.txt", "the #1/ name resolves");
    expect(listed.value()[0].size == 11, "the name bytes are not counted as payload");
    const auto payload = drain(*opened.value(), 0);
    expect(std::string(payload.begin(), payload.end()) == "bsd payload", "the BSD member payload is intact");
}

void test_refusals(const std::string &interop) {
    std::string bad = "!<arch>\n";
    bad.append(60, ' ');
    const std::string malformed = interop + "/malformed.deb";
    std::ofstream out(malformed, std::ios::binary);
    out.write(bad.data(), static_cast<std::streamsize>(bad.size()));
    out.close();
    auto opened = open_deb(malformed);
    expect(!opened && opened.error().code == AzErrorCode::FormatCorrupt,
           "a member header without the ar magic is refused");

    auto good = open_deb(corpus("deb_3members.deb"));
    expect(static_cast<bool>(good), "the fixture opens for the range check");
    if (good) {
        auto missing = good.value()->open_entry(9, nullptr);
        expect(!missing && missing.error().code == AzErrorCode::JobspecInvalid, "an out-of-range index is refused");
    }
}

}  // namespace

int main() {
    az::engine_init();
    try {
        std::error_code ec;
        std::filesystem::create_directories(AZ_INTEROP_DIR, ec);
        test_package(corpus("deb_3members.deb"));
        test_long_names(corpus("deb_gnu_longnames.deb"));
        test_bsd_long_name(corpus("deb_bsd_longname.deb"));
        test_refusals(AZ_INTEROP_DIR);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d deb assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_deb: all assertions passed\n");
    return 0;
}
