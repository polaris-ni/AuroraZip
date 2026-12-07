/// @file tests/utest_ar.cpp
/// @brief `ar` reader tests (TASK.md T1.6, FR-FMT-05).
///
/// The fixture is a static-library style archive: a GNU `//` name table, a `/` symbol
/// table and two members whose names do not fit the 16-byte field. Two things are asserted
/// beyond "it opens": the framing members are not listed as payload, and `probe()` keeps
/// `.deb` and `.a` on their own rows even though both start with `!<arch>\n`.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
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

auto open_ar(const std::string &path, Format format) -> az::Result<std::unique_ptr<az::format::IArchiveReader>> {
    az::format::OpenOptions options;
    options.path = path;
    return az::format::FormatRegistry::instance().open_reader(format, options);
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

void test_library_archive(const std::string &path) {
    auto opened = open_ar(path, Format::Ar);
    expect(static_cast<bool>(opened), "a static-library archive opens as ar");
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
    expect(entries.size() == 2, "the symbol table and the name table are framing, not members");
    if (entries.size() != 2) {
        return;
    }
    expect(entries[0].path == "first-object-file-name.o" && entries[0].size == 20,
           "the first // table reference resolves");
    expect(entries[1].path == "second-object-file-name.o" && entries[1].size == 21,
           "the second // table reference resolves");
    expect(entries[0].kind == EntryKind::File, "ar members are files");
    expect(entries[0].mtime == 1700000000ULL, "the decimal mtime becomes Unix seconds");
    expect((entries[0].mode & 0777U) == 0644U, "the octal mode is reported");

    const auto first = drain(reader, 0);
    expect(std::string(first.begin(), first.end()) == "first object payload", "the member payload is verbatim");
    const auto second = drain(reader, 1);
    expect(std::string(second.begin(), second.end()) == "second object payload", "the second payload is intact");

    auto meta = reader.meta();
    expect(static_cast<bool>(meta), "meta succeeds");
    if (meta) {
        expect(meta.value().format == Format::Ar, "the ar row reports ar");
        expect(meta.value().entry_count == 2, "the entry count is reported");
        expect(meta.value().total_size == 41, "member sizes add up");
        auto missing = reader.open_entry(5, nullptr);
        expect(!missing && missing.error().code == AzErrorCode::JobspecInvalid, "an out-of-range index is refused");
    }
}

void test_deb_identity(const std::string &path) {
    auto opened = open_ar(path, Format::Deb);
    expect(static_cast<bool>(opened), "the same bytes still open as a deb");
    if (!opened) {
        return;
    }
    auto meta = opened.value()->meta();
    expect(static_cast<bool>(meta) && meta.value().format == Format::Deb,
           "the deb row reports deb while sharing the ar parser");
}

void test_probe_mapping() {
    const std::vector<std::uint8_t> header = {'!', '<', 'a', 'r', 'c', 'h', '>', '\n'};
    expect(az::format::probe(header, "pkg.deb") == Format::Deb, "ar magic with a .deb name stays a deb");
    expect(az::format::probe(header, "libfoo.a") == Format::Ar, "ar magic with a .a name is ar");
    expect(az::format::probe(header, "libfoo.ar") == Format::Ar, "ar magic with a .ar name is ar");
    expect(az::format::probe({}, "libfoo.a") == Format::Ar, "the extension alone maps .a to ar");
    expect(az::format::probe({}, "image.iso") == Format::Iso, "the extension alone maps .iso to iso");
    expect(az::format::probe({}, "backup.cpio") == Format::Cpio, "the extension alone maps .cpio to cpio");
    expect(az::format::can_create(Format::Ar) == false && az::format::caps_of(Format::Ar).can_extract,
           "ar is decode-only in the capability table");
    expect(az::format::can_create(Format::Cpio) == false && az::format::caps_of(Format::Cpio).can_extract,
           "cpio is decode-only in the capability table");
}

void test_refusals(const std::string &interop) {
    const std::string path = interop + "/wrong-magic.ar";
    std::string bytes = "!<archx\n";
    bytes.append(60, ' ');
    std::ofstream out(path, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    auto opened = open_ar(path, Format::Ar);
    expect(!opened && opened.error().code == AzErrorCode::FormatCorrupt, "a broken ar signature is corruption");
}

}  // namespace

int main() {
    az::engine_init();
    try {
        std::error_code ec;
        std::filesystem::create_directories(AZ_INTEROP_DIR, ec);
        test_library_archive(corpus("ar_gnu_longnames.a"));
        test_deb_identity(corpus("deb_3members.deb"));
        test_probe_mapping();
        test_refusals(AZ_INTEROP_DIR);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d ar assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_ar: all assertions passed\n");
    return 0;
}
