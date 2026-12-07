/// @file tests/utest_rpm.cpp
/// @brief RPM package reader tests (TASK.md T1.6, FR-FMT-05).
///
/// Two payload compressors are covered by the corpus (gzip and xz): the listing must show
/// the cpio members, the payloads must decode byte-exactly, and a directory/symlink must
/// keep its kind and target. A truncated package must fail at open instead of listing a
/// partial set. Sniffing is pinned too, because `ar` and gzip magics overlap with other
/// formats.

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

auto alpha_bytes() -> std::vector<std::uint8_t> {
    const std::string unit = "AuroraZip wide-format cross-check line. ";
    std::vector<std::uint8_t> out;
    out.reserve(unit.size() * static_cast<std::size_t>(120));
    for (int i = 0; i < 120; ++i) {
        out.insert(out.end(), unit.begin(), unit.end());
    }
    return out;
}

auto beta_bytes() -> std::vector<std::uint8_t> {
    std::vector<std::uint8_t> out;
    out.reserve(std::size_t{256} * 12);
    for (int round = 0; round < 12; ++round) {
        for (int byte = 0; byte < 256; ++byte) {
            out.push_back(static_cast<std::uint8_t>(byte));
        }
    }
    return out;
}

auto open_rpm(const std::string &path) -> az::Result<std::unique_ptr<az::format::IArchiveReader>> {
    az::format::OpenOptions options;
    options.path = path;
    return az::format::FormatRegistry::instance().open_reader(Format::Rpm, options);
}

auto drain(az::format::IArchiveReader &reader, std::size_t index) -> std::vector<std::uint8_t> {
    auto sink = reader.open_entry(index, nullptr);
    if (!sink) {
        expect(false, "cannot open entry " + std::to_string(index) + ": " + sink.error().message);
        return {};
    }
    std::vector<std::uint8_t> bytes;
    auto drained = az::format::drain_to_vector(*sink.value(), bytes);
    expect(static_cast<bool>(drained), "cannot drain entry " + std::to_string(index));
    return bytes;
}

void test_gzip_package(const std::string &path) {
    auto opened = open_rpm(path);
    expect(static_cast<bool>(opened), "a gzip-payload rpm opens");
    if (!opened) {
        return;
    }
    auto &reader = *opened.value();
    auto listed = reader.list();
    expect(static_cast<bool>(listed), "the payload listing succeeds");
    if (!listed) {
        return;
    }
    const auto &entries = listed.value();
    expect(entries.size() == 4, "the root entry is skipped, four members remain");
    if (entries.size() == 4) {
        expect(entries[0].path == "alpha.txt" && entries[0].size == 4800, "alpha.txt with its size");
        expect(entries[1].path == "sub" && entries[1].kind == EntryKind::Directory, "the directory keeps its kind");
        expect(entries[2].path == "sub/beta.bin" && entries[2].size == 3072, "the nested member");
        expect(entries[3].path == "link.txt" && entries[3].kind == EntryKind::Symlink, "the symlink keeps its kind");
        expect(entries[3].link_target == "alpha.txt", "the symlink target comes from the payload");
        expect(entries[0].mtime == 1700000000ULL, "cpio mtime becomes Unix seconds");
        expect((entries[0].mode & 0777U) == 0644U, "file mode bits are reported");
        expect(entries[1].size == 0, "directories declare no payload size");
    }
    expect(drain(reader, 0) == alpha_bytes(), "the gzip payload decodes byte-exactly");
    expect(drain(reader, 2) == beta_bytes(), "the nested member decodes byte-exactly");

    auto meta = reader.meta();
    expect(static_cast<bool>(meta), "meta succeeds");
    if (meta) {
        expect(meta.value().format == Format::Rpm, "the format is reported");
        expect(meta.value().entry_count == 4, "the entry count is reported");
        expect(meta.value().total_size == 4800 + 3072, "the uncompressed total ignores links and directories");
        expect(meta.value().packed_size > 0, "the compressed payload size is reported");
    }
}

void test_xz_package(const std::string &path) {
    auto opened = open_rpm(path);
    expect(static_cast<bool>(opened), "an xz-payload rpm opens");
    if (!opened) {
        return;
    }
    auto &reader = *opened.value();
    auto listed = reader.list();
    expect(static_cast<bool>(listed) && listed.value().size() == 1, "one member is listed");
    if (!listed || listed.value().size() != 1) {
        return;
    }
    expect(listed.value()[0].path == "only.txt", "the xz package member name");
    expect(drain(reader, 0) == alpha_bytes(), "the xz payload decodes byte-exactly");
}

void test_truncated(const std::string &interop) {
    std::ifstream in(corpus("rpm_gzip_3files.rpm"), std::ios::binary);
    std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    expect(!bytes.empty(), "the fixture is readable");
    bytes.resize(bytes.size() * 3 / 5);
    const std::string truncated = interop + "/truncated.rpm";
    std::ofstream out(truncated, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    auto opened = open_rpm(truncated);
    expect(!opened, "a truncated package fails instead of listing a partial set");
}

void test_probe() {
    const std::vector<std::uint8_t> rpm_magic = {0xED, 0xAB, 0xEE, 0xDB, 0x03, 0x00, 0x00, 0x00};
    expect(az::format::probe(rpm_magic, "package.bin") == Format::Rpm, "the lead magic identifies an rpm");
    const std::vector<std::uint8_t> ar_magic = {'!', '<', 'a', 'r', 'c', 'h', '>', '\n', 'x', 'x'};
    expect(az::format::probe(ar_magic, "pkg.deb") == Format::Deb, "ar magic with a .deb name is a deb");
    expect(az::format::probe(ar_magic, "libfoo.a") == Format::Unknown,
           "ar magic with another extension stays unknown instead of pretending to be a deb");
    expect(!az::format::can_create(Format::Rpm) && !az::format::can_create(Format::Deb),
           "package formats are read-only in the capability table");
}

}  // namespace

int main() {
    az::engine_init();
    try {
        std::error_code ec;
        std::filesystem::create_directories(AZ_INTEROP_DIR, ec);
        test_gzip_package(corpus("rpm_gzip_3files.rpm"));
        test_xz_package(corpus("rpm_xz_1file.rpm"));
        test_truncated(AZ_INTEROP_DIR);
        test_probe();
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d rpm assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_rpm: all assertions passed\n");
    return 0;
}
