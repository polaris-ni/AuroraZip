/// @file tests/utest_cpio.cpp
/// @brief cpio reader tests (TASK.md T1.6, FR-FMT-05).
///
/// The corpus covers the two header grammars that matter in the wild: `newc` (GNU cpio's
/// default, also the RPM payload grammar) with a directory and a symlink, and `odc` from
/// older SVR4 tooling. The same parser serves the RPM payload, so the newc assertions here
/// double as the record-grammar regression for `utest_rpm`.
///
/// Refusals are part of the contract: binary cpio is a real format this reader does not
/// decode, so it must say `format-unsupported` instead of pretending the file is corrupt.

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

auto open_cpio(const std::string &path) -> az::Result<std::unique_ptr<az::format::IArchiveReader>> {
    az::format::OpenOptions options;
    options.path = path;
    return az::format::FormatRegistry::instance().open_reader(Format::Cpio, options);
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

void test_newc(const std::string &path) {
    auto opened = open_cpio(path);
    expect(static_cast<bool>(opened), "a newc archive opens");
    if (!opened) {
        std::fprintf(stderr, "  reason: %s\n", opened.error().message.c_str());
        return;
    }
    auto &reader = *opened.value();
    auto listed = reader.list();
    expect(static_cast<bool>(listed), "the listing succeeds");
    if (!listed) {
        return;
    }
    const auto &entries = listed.value();
    expect(entries.size() == 4, "the root record is dropped and four members remain");
    if (entries.size() != 4) {
        return;
    }
    expect(entries[0].path == "alpha.txt" && entries[0].kind == EntryKind::File, "the ./ prefix is normalized away");
    expect(entries[0].size == static_cast<std::int64_t>(40 * 120), "the file size comes from the header");
    expect(entries[1].path == "sub" && entries[1].kind == EntryKind::Directory && entries[1].size == 0,
           "a directory carries no payload size");
    expect(entries[2].path == "sub/beta.bin" && entries[2].size == static_cast<std::int64_t>(256 * 12),
           "nested paths keep their separator");
    expect(entries[3].path == "link.txt" && entries[3].kind == EntryKind::Symlink, "the symlink is a link, not a file");
    expect(entries[3].link_target == "alpha.txt", "the symlink target is decoded from the payload");
    expect(entries[0].mtime == 1700000000ULL, "the hex mtime becomes Unix seconds");
    expect((entries[0].mode & 0777U) == 0644U, "the hex mode is reported");

    const auto alpha = drain(reader, 0);
    expect(alpha.size() == 4800, "the payload is read to the declared length");
    const std::string expected_prefix = "AuroraZip wide-format cross-check line. ";
    expect(alpha.size() >= expected_prefix.size() &&
               std::equal(expected_prefix.begin(), expected_prefix.end(), alpha.begin()),
           "the payload bytes are verbatim");
    const auto beta = drain(reader, 2);
    expect(beta.size() == 3072 && beta[0] == 0 && beta[255] == 255 && beta[256] == 0,
           "binary payloads survive without newline translation");

    auto dir_payload = reader.open_entry(1, nullptr);
    expect(!dir_payload && dir_payload.error().code == AzErrorCode::FormatUnsupported,
           "a directory has no decodable payload");

    auto meta = reader.meta();
    expect(static_cast<bool>(meta), "meta succeeds");
    if (meta) {
        expect(meta.value().format == Format::Cpio, "the format is reported");
        expect(meta.value().entry_count == 4, "the entry count is reported");
        expect(meta.value().total_size == static_cast<std::int64_t>(4800 + 3072), "file payloads add up");

        auto missing = reader.open_entry(9, nullptr);
        expect(!missing && missing.error().code == AzErrorCode::JobspecInvalid, "an out-of-range index is refused");
    }
}

void test_odc(const std::string &path) {
    auto opened = open_cpio(path);
    expect(static_cast<bool>(opened), "an odc archive opens");
    if (!opened) {
        std::fprintf(stderr, "  reason: %s\n", opened.error().message.c_str());
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed) && listed.value().size() == 1, "one member is listed");
    if (!listed || listed.value().size() != 1) {
        return;
    }
    const auto &entry = listed.value()[0];
    expect(entry.path == "odc.txt" && entry.size == 15, "the octal size field is decoded");
    const auto payload = drain(*opened.value(), 0);
    expect(std::string(payload.begin(), payload.end()) == "old ascii cpio\n", "the odc payload is verbatim");
}

void test_refusals(const std::string &interop) {
    auto missing_file = open_cpio(interop + "/does-not-exist.cpio");
    expect(!missing_file, "a missing path is refused");
    if (!missing_file) {
        expect(missing_file.error().code == AzErrorCode::IoDiskFull, "the open failure keeps its I/O code");
    }

    {
        // Binary cpio is a real but unsupported grammar: the magic says so before any parse.
        const std::string path = interop + "/binary.cpio";
        std::vector<std::uint8_t> bytes(200, 0);
        bytes[0] = 0x71;
        bytes[1] = 0xC7;
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.close();
        auto opened = open_cpio(path);
        expect(!opened && opened.error().code == AzErrorCode::FormatUnsupported,
               "binary cpio is refused as unsupported, not as corruption");
    }

    {
        const std::string path = interop + "/wrong-magic.cpio";
        std::ofstream out(path, std::ios::binary);
        out << "not-a-cpio-at-all";
        out.close();
        auto opened = open_cpio(path);
        expect(!opened && opened.error().code == AzErrorCode::FormatCorrupt, "a missing magic is corruption");
    }

    {
        // A header cut off mid-name must not be listed from partial data.
        const std::string path = interop + "/truncated.cpio";
        std::ofstream out(path, std::ios::binary);
        out << "070701";
        out.close();
        auto opened = open_cpio(path);
        expect(!opened && opened.error().code == AzErrorCode::FormatCorrupt, "a truncated header is refused");
    }
}

}  // namespace

int main() {
    az::engine_init();
    try {
        std::error_code ec;
        std::filesystem::create_directories(AZ_INTEROP_DIR, ec);
        test_newc(corpus("cpio_newc_4files.cpio"));
        test_odc(corpus("cpio_odc_1file.cpio"));
        test_refusals(AZ_INTEROP_DIR);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d cpio assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_cpio: all assertions passed\n");
    return 0;
}
