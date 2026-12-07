/// @file tests/utest_cab.cpp
/// @brief Microsoft Cabinet reader tests (TASK.md T1.6, FR-FMT-05).
///
/// The corpus is written by tools/make_wide_corpus.py, which assembles the CFHEADER /
/// CFFOLDER / CFFILE / CFDATA records itself -- the same shape makecab emits. Two folders
/// are covered here: MSZIP (two CFDATA blocks, so the block boundary and the 32 KiB
/// dictionary hand-off are exercised) and stored. The refusal paths are pinned with
/// hand-built cabinets: LZX folders must list but not decode, and a cabinet-set member
/// must be refused as a volume set.

#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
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

/// @brief Payload generators, byte-identical to tools/make_wide_corpus.py.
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

auto open_corpus(const std::string &path) -> az::Result<std::unique_ptr<az::format::IArchiveReader>> {
    az::format::OpenOptions options;
    options.path = path;
    return az::format::FormatRegistry::instance().open_reader(Format::Cab, options);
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

void write_u16(std::string &out, std::uint16_t value) {
    out.push_back(static_cast<char>(value & 0xFFU));
    out.push_back(static_cast<char>((value >> 8) & 0xFFU));
}

void write_u32(std::string &out, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) {
        out.push_back(static_cast<char>((value >> (8 * i)) & 0xFFU));
    }
}

/// @brief Minimal one-file cabinet: header + folder + file record + one CFDATA block.
auto build_cab(std::uint16_t compression, std::uint16_t flags) -> std::string {
    const std::string name = "a.txt";
    std::string file_record;
    write_u32(file_record, 0);  // cbFile
    write_u32(file_record, 0);  // uoffFolderStart
    write_u16(file_record, 0);  // iFolder
    write_u16(file_record, 0);  // date
    write_u16(file_record, 0);  // time
    write_u16(file_record, 0x20);
    file_record.append(name);
    file_record.push_back('\0');

    const std::uint32_t files_offset = 36 + 8;
    const std::uint32_t data_offset = files_offset + static_cast<std::uint32_t>(file_record.size());

    std::string folder;
    write_u32(folder, data_offset);
    write_u16(folder, 1);  // cCFData
    write_u16(folder, compression);

    std::string block;  // an empty CFDATA block: header only
    write_u32(block, 0);
    write_u16(block, 8);
    write_u16(block, 0);

    const auto total = data_offset + static_cast<std::uint32_t>(block.size());
    std::string cab;
    cab.append("MSCF");
    write_u32(cab, 0);
    write_u32(cab, total);
    write_u32(cab, 0);
    write_u32(cab, files_offset);
    write_u32(cab, 0);
    cab.push_back(3);  // versionMinor
    cab.push_back(1);  // versionMajor
    write_u16(cab, 1);  // cFolders
    write_u16(cab, 1);  // cFiles
    write_u16(cab, flags);
    write_u16(cab, 0x1234);  // setID
    write_u16(cab, 0);       // iCabinet
    cab.append(folder);
    cab.append(file_record);
    cab.append(block);
    return cab;
}

void spit(const std::string &path, const std::string &bytes) {
    std::ofstream stream(path, std::ios::binary);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void test_mszip(const std::string &path) {
    auto opened = open_corpus(path);
    expect(static_cast<bool>(opened), "an MSZIP cabinet opens");
    if (!opened) {
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed), "the MSZIP listing succeeds");
    if (!listed) {
        return;
    }
    const auto &entries = listed.value();
    expect(entries.size() == 3, "three members are listed");
    if (entries.size() == 3) {
        expect(entries[0].path == "alpha.txt" && entries[0].size == 4800, "the first member and its size");
        expect(entries[1].path == "sub/beta.bin" && entries[1].size == 3072, "the nested member keeps its path");
        expect(entries[2].path == "gamma.txt" && entries[2].size == 0, "the empty member is listed");
        expect(entries[0].kind == EntryKind::File, "files are files");
        // DOS 2024-01-02 03:04:02 UTC, as written by the generator.
        expect(entries[0].mtime == 1704164642ULL, "the DOS timestamp converts to Unix seconds");
        expect(entries[0].packed_size == -1, "CAB does not record per-member packed sizes");
    }
    auto &reader = *opened.value();
    const auto alpha = drain(reader, 0);
    expect(alpha == alpha_bytes(), "the MSZIP payload decodes byte-exactly");
    const auto beta = drain(reader, 1);
    expect(beta == beta_bytes(), "the second CFDATA block decodes byte-exactly");
    const auto gamma = drain(reader, 2);
    expect(gamma.empty(), "the empty member decodes to nothing");

    auto meta = reader.meta();
    expect(static_cast<bool>(meta), "meta succeeds");
    if (meta) {
        expect(meta.value().format == Format::Cab, "the format is reported");
        expect(meta.value().entry_count == 3, "the entry count is reported");
        expect(meta.value().total_size == 4800 + 3072, "uncompressed total is reported");
        expect(meta.value().packed_size > 0, "the on-disk size is reported as packed");
    }
}

void test_stored(const std::string &path) {
    auto opened = open_corpus(path);
    expect(static_cast<bool>(opened), "a stored cabinet opens");
    if (!opened) {
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed) && listed.value().size() == 2, "two members are listed");
    if (!listed || listed.value().size() != 2) {
        return;
    }
    expect(listed.value()[0].path == "plain.txt", "the stored member name");
    expect(listed.value()[1].path == "nested/beta.bin", "the stored nested name");
    auto &reader = *opened.value();
    expect(drain(reader, 0) == alpha_bytes(), "stored bytes come back untouched");
    expect(drain(reader, 1) == beta_bytes(), "the stored nested payload is intact");
}

/// @brief A cabinet whose second MSZIP block references the first block's 32 KiB.
void test_dictionary(const std::string &path) {
    const std::string unit = "AuroraZip dictionary history line. ";
    std::vector<std::uint8_t> history;
    history.reserve(32768);
    while (history.size() < 32768) {
        history.insert(history.end(), unit.begin(), unit.end());
    }
    history.resize(32768);

    auto opened = open_corpus(path);
    expect(static_cast<bool>(opened), "a dictionary-dependent cabinet opens");
    if (!opened) {
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed) && listed.value().size() == 2, "two blocks, two members");
    if (!listed || listed.value().size() != 2) {
        return;
    }
    expect(listed.value()[0].path == "dict-a.bin" && listed.value()[0].size == 32768, "the first block size");
    expect(listed.value()[1].path == "dict-b.bin" && listed.value()[1].size == 32768, "the second block size");
    auto &reader = *opened.value();
    expect(drain(reader, 0) == history, "the history block decodes");
    // Without the preset dictionary this payload cannot decode at all, so a match here
    // means the 32 KiB hand-off really happened.
    expect(drain(reader, 1) == history, "the dictionary-dependent block decodes byte-exactly");
}

void test_refusals(const std::string &interop) {
    const std::string lzx = interop + "/lzx.cab";
    spit(lzx, build_cab(3, 0));
    auto opened = open_corpus(lzx);
    expect(static_cast<bool>(opened), "an LZX cabinet still opens for listing");
    if (opened) {
        auto listed = opened.value()->list();
        expect(static_cast<bool>(listed) && listed.value().size() == 1, "the listing is truthful even when decoding is not");
        auto sink = opened.value()->open_entry(0, nullptr);
        expect(!sink && sink.error().code == AzErrorCode::FormatUnsupported,
               "an LZX folder is refused at open_entry, not misdecoded");
    }

    const std::string spanned = interop + "/spanned.cab";
    spit(spanned, build_cab(1, 0x0001));  // previous-cabinet flag
    auto refused = open_corpus(spanned);
    expect(!refused && refused.error().code == AzErrorCode::FormatUnsupported,
           "a cabinet-set member is refused as a volume set");

    auto missing = open_corpus(interop + "/does-not-exist.cab");
    expect(!missing, "a missing cabinet reports an error");
}

}  // namespace

int main() {
    az::engine_init();
    try {
        std::error_code ec;
        std::filesystem::create_directories(AZ_INTEROP_DIR, ec);
        test_mszip(corpus("cab_mszip_3files.cab"));
        test_stored(corpus("cab_stored_2files.cab"));
        test_dictionary(corpus("cab_mszip_dict.cab"));
        test_refusals(AZ_INTEROP_DIR);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d cab assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_cab: all assertions passed\n");
    return 0;
}
