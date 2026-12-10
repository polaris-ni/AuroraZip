/// @file tests/utest_msi.cpp
/// @brief MSI (CFB) reader tests (TASK.md T1.6 third batch, FR-FMT-05).
///
/// The corpus covers both container revisions this reader promises: v3 (512-byte
/// sectors, the shape every MSI installer uses) with a nested storage, a large stream
/// over the normal FAT chain, small streams on the mini-FAT chain and an empty stream;
/// and v4 (4096-byte sectors). The fixtures were independently verified with the
/// `olefile` Python module (see tools/check_wide_interop.py), so these assertions pin
/// the reader against an implementation that is not our own.
///
/// Refusals are part of the contract: a CFB signature is shared with office documents,
/// so `probe()` only routes by the `.msi` extension, and the reader re-verifies the
/// header and refuses damaged FAT/directory structures as corruption.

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

auto open_msi(const std::string &path) -> az::Result<std::unique_ptr<az::format::IArchiveReader>> {
    az::format::OpenOptions options;
    options.path = path;
    return az::format::FormatRegistry::instance().open_reader(Format::Msi, options);
}

auto drain(az::format::IArchiveReader &reader, std::size_t index) -> std::vector<std::uint8_t> {
    auto sink = reader.open_entry(index, nullptr);
    if (!sink) {
        expect(false, "cannot open entry " + std::to_string(index) + ": " + sink.error().message);
        return {};
    }
    std::vector<std::uint8_t> bytes;
    auto drained = az::format::drain_to_vector(*sink.value(), bytes);
    if (!drained) {
        expect(false, "cannot drain entry " + std::to_string(index) + ": " + drained.error().message);
        return {};
    }
    return bytes;
}

auto find_entry(const std::vector<az::format::EntryInfo> &entries, const std::string &path)
    -> const az::format::EntryInfo * {
    const auto it = std::find_if(entries.begin(), entries.end(),
                                 [&](const az::format::EntryInfo &e) { return e.path == path; });
    return it == entries.end() ? nullptr : &*it;
}

void test_probe() {
    const std::vector<std::uint8_t> cfb{0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
    expect(az::format::probe(cfb, "setup.msi") == Format::Msi, "CFB signature + .msi routes to the msi row");
    expect(az::format::probe(cfb, "report.doc") == Format::Unknown,
           "the same signature without .msi stays Unknown (office documents are not archives)");
    expect(az::format::probe({}, "setup.msi") == Format::Msi, "the .msi extension alone routes to msi");
    Format resolved = Format::Unknown;
    expect(az::format::from_slug("msi", resolved) && resolved == Format::Msi, "slug msi resolves");
    expect(az::format::can_create(Format::Msi) == false, "no writer exists for msi");
    const auto extractable = az::format::ensure_extractable("msi");
    expect(static_cast<bool>(extractable), "msi is extract-capable");
    const auto create_guard = az::format::ensure_creatable("msi");
    expect(!create_guard && create_guard.error().code == AzErrorCode::FormatUnsupported,
           "msi creation is refused at the capability table");
}

void test_v3(const std::string &path) {
    auto opened = open_msi(path);
    expect(static_cast<bool>(opened), "the v3 compound file opens");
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
    expect(entries.size() == 5, "two streams at root, one nested stream, one small stream, one empty stream");
    if (entries.size() != 5) {
        for (const auto &e : entries) {
            std::fprintf(stderr, "  got: %s (%d)\n", e.path.c_str(), static_cast<int>(e.kind));
        }
        return;
    }
    const auto *nested = find_entry(entries, "Property/storage table");
    expect(nested != nullptr && nested->kind == EntryKind::File, "a stream under a storage keeps the storage path");
    const auto *big = find_entry(entries, "big.bin");
    expect(big != nullptr && big->size == 6144, "the large stream reports its declared size");
    const auto *small = find_entry(entries, "small.txt");
    expect(small != nullptr && small->size == 20, "the small stream reports its declared size");
    const auto *empty = find_entry(entries, "empty.bin");
    expect(empty != nullptr && empty->kind == EntryKind::File && empty->size == 0,
           "the empty stream is listed as a zero-size file");
    expect(small != nullptr && small->mtime == 1704153600ULL,
           "the FILETIME timestamp lands in Unix seconds");

    // The big stream lives on the ordinary FAT chain: read it back byte-exactly.
    if (big != nullptr) {
        const auto index = static_cast<std::size_t>(big - entries.data());
        const auto payload = drain(reader, index);
        expect(payload.size() == 6144, "the large stream drains to its declared length");
        bool binary_ok = payload.size() == 6144;
        for (std::size_t i = 0; binary_ok && i < payload.size(); ++i) {
            binary_ok = payload[i] == static_cast<std::uint8_t>(i % 256);
        }
        expect(binary_ok, "the large stream bytes match the fixture pattern");
    }
    if (small != nullptr) {
        const auto index = static_cast<std::size_t>(small - entries.data());
        const auto payload = drain(reader, index);
        expect(std::string(payload.begin(), payload.end()) == "mini-stream payload\n",
               "the mini-FAT stream bytes are verbatim");
    }
    if (nested != nullptr) {
        const auto index = static_cast<std::size_t>(nested - entries.data());
        const auto payload = drain(reader, index);
        expect(std::string(payload.begin(), payload.end()) == "storage payload",
               "the nested stream bytes are verbatim");
    }
    if (empty != nullptr) {
        const auto index = static_cast<std::size_t>(empty - entries.data());
        const auto payload = drain(reader, index);
        expect(payload.empty(), "the empty stream drains to nothing");
    }

    auto meta = reader.meta();
    expect(static_cast<bool>(meta), "meta succeeds");
    if (meta) {
        expect(meta.value().format == Format::Msi, "the format is reported");
        expect(meta.value().entry_count == 5, "the entry count is reported");
        expect(meta.value().total_size == 6144 + 20 + 4 + 15, "stream payloads add up");
    }

    auto out_of_range = reader.open_entry(entries.size(), nullptr);
    expect(!out_of_range && out_of_range.error().code == AzErrorCode::JobspecInvalid,
           "an out-of-range index is refused");
}

void test_v4(const std::string &path) {
    auto opened = open_msi(path);
    expect(static_cast<bool>(opened), "the v4 compound file opens");
    if (!opened) {
        std::fprintf(stderr, "  reason: %s\n", opened.error().message.c_str());
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed) && listed.value().size() == 1, "one stream is listed");
    if (!listed || listed.value().size() != 1) {
        return;
    }
    const auto payload = drain(*opened.value(), 0);
    expect(std::string(payload.begin(), payload.end()) == "v4 mini payload\n",
           "the v4 (4096-byte sector) mini stream is verbatim");
}

void test_refusals(const std::string &interop) {
    {
        // A .msi without the CFB signature is corruption, not "some other format".
        const std::string path = interop + "/not-cfb.msi";
        std::ofstream out(path, std::ios::binary);
        out << "this is not a compound file at all";
        out.close();
        auto opened = open_msi(path);
        expect(!opened && opened.error().code == AzErrorCode::FormatCorrupt,
               "a missing CFB signature is refused as corruption");
    }
    {
        // Truncated in the middle of the directory chain.
        const std::string path = interop + "/truncated.msi";
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char *>("\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1"), 8);
        out.close();
        auto opened = open_msi(path);
        expect(!opened && opened.error().code == AzErrorCode::FormatCorrupt,
               "a truncated header is refused");
    }
    {
        // A cyclic FAT chain must be detected instead of looping forever: point
        // the first directory sector at itself.
        std::vector<std::uint8_t> bytes(2048, 0);
        const std::vector<std::uint8_t> sig = {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
        std::copy(sig.begin(), sig.end(), bytes.begin());
        const auto put32 = [&bytes](std::size_t off, std::uint32_t value) {
            bytes[off] = static_cast<std::uint8_t>(value);
            bytes[off + 1] = static_cast<std::uint8_t>(value >> 8);
            bytes[off + 2] = static_cast<std::uint8_t>(value >> 16);
            bytes[off + 3] = static_cast<std::uint8_t>(value >> 24);
        };
        put32(0x1C, 0xFFFE);  // byte order
        put32(0x1E, 9);       // 512-byte sectors
        put32(0x20, 6);       // 64-byte mini sectors
        put32(0x2C, 1);       // one FAT sector
        put32(0x30, 0);       // directory starts at sector 0
        put32(0x3C, 0xFFFFFFFE);
        put32(0x40, 0);
        put32(0x44, 0xFFFFFFFE);  // no DIFAT chain
        put32(0x48, 0);
        put32(0x4C, 1);           // FAT lives in sector 1
        put32(512 + 0 * 4, 0);    // FAT[0] = 0: the directory chain points at itself
        put32(512 + 1 * 4, 0xFFFFFFFE);
        const std::string path = interop + "/cyclic-fat.msi";
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.close();
        auto opened = open_msi(path);
        expect(!opened && opened.error().code == AzErrorCode::FormatCorrupt,
               "a cyclic sector chain is refused, not looped on");
    }
}

}  // namespace

int main() {
    az::engine_init();
    try {
        std::error_code ec;
        std::filesystem::create_directories(AZ_INTEROP_DIR, ec);
        test_probe();
        test_v3(corpus("msi_v3_streams.msi"));
        test_v4(corpus("msi_v4_mini.msi"));
        test_refusals(AZ_INTEROP_DIR);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d msi assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_msi: all assertions passed\n");
    return 0;
}
