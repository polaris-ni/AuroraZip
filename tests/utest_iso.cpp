/// @file tests/utest_iso.cpp
/// @brief ISO 9660 / Joliet reader tests (TASK.md T1.6, FR-FMT-05).
///
/// Four hand-assembled volumes from tools/make_wide_corpus.py cover the surface that
/// matters: a PVD+Joliet pair (Joliet names must win, as in Explorer), a plain ISO 9660
/// image (uppercase names, `;1` stripped), a file split over two directory records
/// (multi-extent), and a Rock Ridge image (NM names, PX modes, SL symlink).
///
/// `check_wide_interop` re-reads the same images with libarchive, so these assertions are
/// not the only opinion in the room. The refusals assert the honest edges: a missing CD001,
/// a volume set without a primary descriptor (UDF-only images), and directory entries
/// having no decodable payload.

#include <algorithm>
#include <array>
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

auto open_iso(const std::string &path) -> az::Result<std::unique_ptr<az::format::IArchiveReader>> {
    az::format::OpenOptions options;
    options.path = path;
    return az::format::FormatRegistry::instance().open_reader(Format::Iso, options);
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

void test_joliet() {
    auto opened = open_iso(corpus("iso_joliet_3files.iso"));
    expect(static_cast<bool>(opened), "the Joliet image opens");
    if (!opened) {
        return;
    }
    auto &reader = *opened.value();
    auto listed = reader.list();
    expect(static_cast<bool>(listed), "the listing succeeds");
    if (!listed) {
        return;
    }
    const auto &entries = listed.value();
    expect(entries.size() == 4, "four entries are listed");
    if (entries.size() != 4) {
        return;
    }
    expect(entries[0].path == "alpha.txt", "Joliet names win over the uppercase ISO aliases");
    expect(entries[0].size == 4800 && entries[0].kind == EntryKind::File, "the file size comes from the record");
    expect(entries[0].mtime != 0, "the recording date becomes Unix seconds");
    expect(entries[1].path == "gamma.txt" && entries[1].size == 0, "empty files are listed with size zero");
    expect(entries[2].path == "sub" && entries[2].kind == EntryKind::Directory, "directories are listed");
    expect(entries[3].path == "sub/beta.bin" && entries[3].size == 3072, "nested paths keep their separator");

    const auto alpha = drain(reader, 0);
    const std::string expected_prefix = "AuroraZip wide-format cross-check line. ";
    expect(alpha.size() == 4800 && std::equal(expected_prefix.begin(), expected_prefix.end(), alpha.begin()),
           "the file payload is read from its extent");
    const auto beta = drain(reader, 3);
    expect(beta.size() == 3072 && beta[0] == 0 && beta[255] == 255, "binary payloads survive verbatim");

    auto dir_payload = reader.open_entry(2, nullptr);
    expect(!dir_payload && dir_payload.error().code == AzErrorCode::FormatUnsupported,
           "a directory has no decodable payload");

    auto meta = reader.meta();
    expect(static_cast<bool>(meta), "meta succeeds");
    if (meta) {
        expect(meta.value().format == Format::Iso, "the format is reported");
        expect(meta.value().entry_count == 4, "the entry count is reported");
        expect(meta.value().total_size == static_cast<std::int64_t>(4800 + 3072), "file payloads add up");
        expect(meta.value().packed_size > 0, "the image size is reported as packed bytes");
        auto missing = reader.open_entry(9, nullptr);
        expect(!missing && missing.error().code == AzErrorCode::JobspecInvalid, "an out-of-range index is refused");
    }
}

void test_primary_names() {
    auto opened = open_iso(corpus("iso_pvd_2files.iso"));
    expect(static_cast<bool>(opened), "a plain ISO 9660 image opens");
    if (!opened) {
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed) && listed.value().size() == 3, "three entries are listed");
    if (!listed || listed.value().size() != 3) {
        return;
    }
    const auto &entries = listed.value();
    expect(entries[0].path == "ALPHA.TXT", "the ;1 version suffix is stripped and the name kept as written");
    expect(entries[1].path == "SUB" && entries[1].kind == EntryKind::Directory, "directories keep their ISO name");
    expect(entries[2].path == "SUB/BETA.BIN" && entries[2].size == 3072, "nested ISO names resolve");
}

void test_multi_extent() {
    auto opened = open_iso(corpus("iso_multiextent.iso"));
    expect(static_cast<bool>(opened), "a multi-extent image opens");
    if (!opened) {
        std::fprintf(stderr, "  reason: %s\n", opened.error().message.c_str());
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed) && listed.value().size() == 1, "one file is listed, not one per extent");
    if (!listed || listed.value().size() != 1) {
        return;
    }
    expect(listed.value()[0].path == "BIG.BIN" && listed.value()[0].size == 2065,
           "the extents are stitched into one size");
    const auto payload = drain(*opened.value(), 0);
    expect(payload.size() == 2065, "the payload spans both extents");
    const std::string first_prefix = "multi-extent first chunk. ";
    expect(payload.size() > first_prefix.size() && std::equal(first_prefix.begin(), first_prefix.end(), payload.begin()),
           "the first extent is read first");
    const std::string tail = "second chunk tail";
    expect(payload.size() >= tail.size() && std::equal(tail.rbegin(), tail.rend(), payload.rbegin()),
           "the continuation extent follows the first one");
}

void test_rock_ridge() {
    auto opened = open_iso(corpus("iso_rockridge.iso"));
    expect(static_cast<bool>(opened), "the Rock Ridge image opens");
    if (!opened) {
        std::fprintf(stderr, "  reason: %s\n", opened.error().message.c_str());
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed) && listed.value().size() == 4, "four entries are listed");
    if (!listed || listed.value().size() != 4) {
        return;
    }
    const auto &entries = listed.value();
    const auto find = [&entries](const std::string &path) -> const az::format::EntryInfo * {
        for (const auto &entry : entries) {
            if (entry.path == path) {
                return &entry;
            }
        }
        return nullptr;
    };
    const auto *readme = find("readme.txt");
    expect(readme != nullptr && readme->size == 19, "the NM name replaces the ISO alias");
    if (readme != nullptr) {
        expect((readme->mode & 0777U) == 0644U, "the PX mode is reported");
    }
    const auto *link = find("link.txt");
    expect(link != nullptr && link->kind == EntryKind::Symlink, "PX marks the symlink");
    if (link != nullptr) {
        expect(link->link_target == "readme.txt", "the SL target is decoded");
        expect(link->size == 0, "a symlink carries no payload size");
    }
    const auto *sub = find("sub");
    expect(sub != nullptr && sub->kind == EntryKind::Directory, "RR directories keep their names");
    const auto *deep = find("sub/deep.txt");
    expect(deep != nullptr && deep->size == 5, "nested RR names resolve");

    std::size_t readme_index = 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].path == "readme.txt") {
            readme_index = i;
        }
    }
    const auto readme_bytes = drain(*opened.value(), readme_index);
    expect(std::string(readme_bytes.begin(), readme_bytes.end()) == "rock ridge payload\n",
           "the payload is read normally");
}

void test_refusals(const std::string &interop) {
    auto missing_file = open_iso(interop + "/does-not-exist.iso");
    expect(!missing_file, "a missing path is refused");
    if (!missing_file) {
        expect(missing_file.error().code == AzErrorCode::IoDiskFull, "the open failure keeps its I/O code");
    }

    {
        const std::string path = interop + "/no-cd001.iso";
        std::vector<std::uint8_t> bytes(17 * 2048, 0);
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.close();
        auto opened = open_iso(path);
        expect(!opened && opened.error().code == AzErrorCode::FormatCorrupt, "a missing CD001 is corruption");
    }

    {
        // A descriptor set whose only descriptor is a terminator is not an ISO 9660 volume;
        // it is what a UDF-only disc looks like to a reader that stops at CD001.
        const std::string path = interop + "/terminator-only.iso";
        std::vector<std::uint8_t> bytes(17 * 2048, 0);
        std::uint8_t *descriptor = bytes.data() + (16 * 2048);
        descriptor[0] = 255;
        std::array<std::uint8_t, 5> signature = {'C', 'D', '0', '0', '1'};
        std::copy(signature.begin(), signature.end(), descriptor + 1);
        descriptor[6] = 1;
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.close();
        auto opened = open_iso(path);
        expect(!opened && opened.error().code == AzErrorCode::FormatUnsupported,
               "an image without a primary descriptor is unsupported, not corrupt");
    }
}

}  // namespace

int main() {
    az::engine_init();
    try {
        std::error_code ec;
        std::filesystem::create_directories(AZ_INTEROP_DIR, ec);
        test_joliet();
        test_primary_names();
        test_multi_extent();
        test_rock_ridge();
        test_refusals(AZ_INTEROP_DIR);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d iso assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_iso: all assertions passed\n");
    return 0;
}
