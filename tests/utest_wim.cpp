/// @file tests/utest_wim.cpp
/// @brief Windows Imaging Format reader tests (TASK.md T1.6, FR-FMT-05).
///
/// The corpus is written by tools/make_wide_corpus.py: it assembles the 208-byte header,
/// the blob table, the metadata resource of each image (security data plus the dentry tree)
/// and, for compressed resources, the chunk table. XPRESS chunks in the fixtures are
/// literal-only streams with a uniform 9-bit code, so they stay larger than their plaintext
/// and are stored untouched -- the fixtures cover the container, not the entropy decoder.
/// The decoder itself is checked twice over: by hand-built streams below, and by
/// tools/check_wim_windows.py against the XPRESS images Windows ships.
///
/// Covered: uncompressed resources, a compressed resource whose chunks are all stored
/// inline, two images with the index prefix and cross-image single instancing, empty files,
/// a dentry tree one level deep, the SHA-1 verdict on every payload, and the honest
/// refusals (bad signature, unknown version, LZX, split sets, damaged table, plain damage).

#include <array>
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

#include "xpress_decoder.h"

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

/// @brief Payload generator, byte-identical to tools/make_wide_corpus.py's ALPHA/BETA.
auto alpha_line(std::size_t repeats) -> std::vector<std::uint8_t> {
    const std::string line = "AuroraZip wide-format cross-check line. ";
    std::vector<std::uint8_t> out;
    out.reserve(line.size() * repeats);
    for (std::size_t i = 0; i < repeats; ++i) {
        out.insert(out.end(), line.begin(), line.end());
    }
    return out;
}

auto beta_block() -> std::vector<std::uint8_t> {
    std::vector<std::uint8_t> out;
    out.reserve(256 * 12);
    for (int i = 0; i < 12; ++i) {
        for (int byte = 0; byte < 256; ++byte) {
            out.push_back(static_cast<std::uint8_t>(byte));
        }
    }
    return out;
}

auto chunk_line(std::size_t size) -> std::vector<std::uint8_t> {
    const std::string line = "AuroraZip WIM chunk line. ";
    std::vector<std::uint8_t> out;
    out.reserve(size);
    while (out.size() < size) {
        out.insert(out.end(), line.begin(), line.end());
    }
    out.resize(size);
    return out;
}

void expect_bytes(const std::vector<std::uint8_t> &got, const std::vector<std::uint8_t> &want,
                  const std::string &what) {
    if (got.size() != want.size()) {
        expect(false, what + ": size " + std::to_string(got.size()) + " != " + std::to_string(want.size()));
        return;
    }
    for (std::size_t i = 0; i < got.size(); ++i) {
        if (got[i] != want[i]) {
            expect(false, what + ": first difference at byte " + std::to_string(i));
            return;
        }
    }
}

auto read_whole(const std::string &path) -> std::string {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

void spit(const std::string &path, const std::string &bytes) {
    std::ofstream stream(path, std::ios::binary);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

auto open_corpus(const std::string &path) -> az::Result<std::unique_ptr<az::format::IArchiveReader>> {
    az::format::OpenOptions options;
    options.path = path;
    return az::format::FormatRegistry::instance().open_reader(Format::Wim, options);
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
    }
    return bytes;
}

constexpr std::uint64_t K_MTIME = 1609286400;  ///< FILETIME 132537600000000000 in Unix seconds

/// @brief Uncompressed WIM: a file, a directory, its children, and an empty file.
void test_stored(const std::string &path) {
    auto opened = open_corpus(path);
    expect(static_cast<bool>(opened), "a stored wim opens");
    if (!opened) {
        std::fprintf(stderr, "  open said: %s\n", opened.error().message.c_str());
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed), "a stored wim lists");
    if (!listed) {
        return;
    }
    const auto &entries = listed.value();
    expect(entries.size() == 4, "a stored wim lists four members");
    if (entries.size() != 4) {
        return;
    }
    expect(entries[0].path == "alpha.txt" && entries[0].kind == EntryKind::File && entries[0].size == 4800,
           "alpha.txt is a 4800-byte file");
    expect(entries[1].path == "docs" && entries[1].kind == EntryKind::Directory, "docs is a directory");
    expect(entries[2].path == "docs/beta.bin" && entries[2].size == 3072, "docs/beta.bin is listed under docs");
    expect(entries[3].path == "docs/empty.txt" && entries[3].kind == EntryKind::File && entries[3].size == 0,
           "docs/empty.txt is an empty file");
    for (const auto &entry : entries) {
        expect(entry.name_utf8, "dentry names are declared UTF-8");
        expect(entry.packed_size == -1, "blobs are shared, so no per-entry packed size is claimed");
        expect(entry.mtime == K_MTIME, "FILETIME converts to Unix seconds");
    }
    auto &reader = *opened.value();
    expect_bytes(drain(reader, 0), alpha_line(120), "alpha.txt bytes");
    expect_bytes(drain(reader, 2), beta_block(), "docs/beta.bin bytes");
    expect(drain(reader, 3).empty(), "the empty file reads back empty");

    auto opened_dir = reader.open_entry(1, nullptr);
    expect(!opened_dir, "a directory has no payload to stream");

    auto meta = reader.meta();
    expect(static_cast<bool>(meta), "meta succeeds");
    if (meta) {
        expect(meta.value().format == Format::Wim, "the format is reported");
        expect(meta.value().entry_count == 4, "the member count is reported");
        expect(meta.value().total_size == 4800 + 3072, "the uncompressed total counts files only");
        expect(meta.value().packed_size == static_cast<std::int64_t>(std::filesystem::file_size(path)),
               "the on-disk size is the file size");
    }
}

/// @brief Two XPRESS-flagged images: index prefixes, chunk tables, single instancing.
void test_two_images(const std::string &path) {
    auto opened = open_corpus(path);
    expect(static_cast<bool>(opened), "a two-image wim opens");
    if (!opened) {
        std::fprintf(stderr, "  open said: %s\n", opened.error().message.c_str());
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed), "a two-image wim lists");
    if (!listed) {
        return;
    }
    const auto &entries = listed.value();
    expect(entries.size() == 8, "two images list eight members");
    if (entries.size() != 8) {
        for (const auto &entry : entries) {
            std::fprintf(stderr, "  listed: %s (%d)\n", entry.path.c_str(), static_cast<int>(entry.size));
        }
        return;
    }
    expect(entries[0].path == "1" && entries[0].kind == EntryKind::Directory, "image 1 gets its index directory");
    expect(entries[1].path == "1/big.bin" && entries[1].size == 100000, "image 1 big.bin");
    expect(entries[2].path == "1/sub" && entries[2].kind == EntryKind::Directory, "image 1 sub directory");
    expect(entries[3].path == "1/sub/small.txt" && entries[3].size == 4800, "image 1 nested entry");
    expect(entries[4].path == "2" && entries[4].kind == EntryKind::Directory, "image 2 gets its index directory");
    expect(entries[5].path == "2/big.bin" && entries[5].size == 100000, "image 2 repeats big.bin");
    expect(entries[6].path == "2/empty.txt" && entries[6].size == 0, "image 2 empty file");
    expect(entries[7].path == "2/other.txt" && entries[7].size == 4800, "image 2 shares image 1's blob");
    auto &reader = *opened.value();
    const auto big = chunk_line(100000);
    expect_bytes(drain(reader, 1), big, "image 1 big.bin decodes across chunks");
    expect_bytes(drain(reader, 3), alpha_line(120), "image 1 nested payload");
    expect_bytes(drain(reader, 5), big, "image 2 reuses the single-instanced blob");
    expect(drain(reader, 6).empty(), "the empty file has no blob");
    expect_bytes(drain(reader, 7), alpha_line(120), "image 2 shares the payload of image 1");
}

/// @brief A compressed resource whose chunk equals its plaintext: copied, not decoded.
void test_stored_chunk(const std::string &path) {
    auto opened = open_corpus(path);
    expect(static_cast<bool>(opened), "the raw-chunk wim opens");
    if (!opened) {
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed) && listed.value().size() == 1, "the raw-chunk wim lists one file");
    if (!listed || listed.value().size() != 1) {
        return;
    }
    auto &reader = *opened.value();
    std::vector<std::uint8_t> want;
    for (int repeat = 0; repeat < 40; ++repeat) {
        for (int byte = 0; byte < 256; ++byte) {
            want.push_back(static_cast<std::uint8_t>(byte));
        }
    }
    expect_bytes(drain(reader, 0), want, "a stored chunk inside a compressed resource is copied verbatim");
}

/// @brief Pack bits into 16-bit little-endian coding units the way the decoder reads them.
///
/// wimlib left-justifies each unit and peeks from the top, so the first bit of a unit is
/// the most significant bit of its second byte: bits 0..7 land in byte 1, bits 8..15 in 0.
auto pack_bits(const std::vector<int> &bits_in) -> std::vector<std::uint8_t> {
    std::vector<int> bits = bits_in;
    while (bits.size() % 16 != 0) {
        bits.push_back(0);
    }
    std::vector<std::uint8_t> out;
    out.reserve(bits.size() / 8);
    for (std::size_t i = 0; i < bits.size(); i += 16) {
        unsigned high = 0;
        for (std::size_t k = 0; k < 8; ++k) {
            high = (high << 1) | static_cast<unsigned>(bits[i + k]);
        }
        unsigned low = 0;
        for (std::size_t k = 8; k < 16; ++k) {
            low = (low << 1) | static_cast<unsigned>(bits[i + k]);
        }
        out.push_back(static_cast<std::uint8_t>(low));
        out.push_back(static_cast<std::uint8_t>(high));
    }
    return out;
}

/// @brief The XPRESS decoder on hand-built streams: bit order, a match, and overlap.
void test_xpress_decoder() {
    // Two symbols, one bit each: 'A' = 65 (code 0) and symbol 256 (code 1), where symbol
    // 256 means "length 0 + 3, offset (1 << 0) | 0" -- copy three bytes from distance one.
    std::vector<std::uint8_t> stream(256, 0);
    stream[65 / 2] = 0x10;    // symbol 65 is odd -> high nibble
    stream[256 / 2] = 0x01;   // symbol 256 is even -> low nibble
    const auto match_bits = pack_bits({0, 1});  // literal 'A', then the match
    stream.insert(stream.end(), match_bits.begin(), match_bits.end());
    std::array<std::uint8_t, 4> out{};
    auto decoded = az::format::xpress::decompress(stream, out);
    expect(static_cast<bool>(decoded), "a two-symbol XPRESS stream decodes");
    expect(out[0] == 'A' && out[1] == 'A' && out[2] == 'A' && out[3] == 'A',
           "the literal and the overlapping match produce four A bytes");

    // All 256 literals at 8 bits (the match half of the alphabet stays unused): the code
    // table is the identity, so only the coding-unit packing sits between input and output.
    std::vector<std::uint8_t> wide(256, 0);
    for (std::size_t i = 0; i < 128; ++i) {
        wide[i] = 0x88;  // symbols 2i and 2i+1, both literals, both eight bits
    }
    const std::vector<std::uint8_t> text = {'W', 'I', 'M', ' ', 0x00, 0xFF};
    std::vector<int> literal_bits;
    for (const std::uint8_t byte : text) {
        for (int shift = 7; shift >= 0; --shift) {
            literal_bits.push_back((byte >> shift) & 1);
        }
    }
    const auto literal_bytes = pack_bits(literal_bits);
    wide.insert(wide.end(), literal_bytes.begin(), literal_bytes.end());
    std::array<std::uint8_t, 6> literal_out{};
    auto literal = az::format::xpress::decompress(wide, literal_out);
    expect(static_cast<bool>(literal), "an eight-bit literal stream decodes");
    expect(std::equal(literal_out.begin(), literal_out.end(), text.begin()), "the literals round-trip");

    std::array<std::uint8_t, 4> short_out{};
    std::vector<std::uint8_t> truncated(256, 0);
    auto refused = az::format::xpress::decompress(truncated, short_out);
    expect(!refused, "a stream with no code lengths is refused");
}

/// @brief A run of 'A' bytes over two chunks, encoded with literal-plus-match XPRESS.
void test_compressed_run(const std::string &path) {
    auto opened = open_corpus(path);
    expect(static_cast<bool>(opened), "the compressed-run wim opens");
    if (!opened) {
        std::fprintf(stderr, "  open said: %s\n", opened.error().message.c_str());
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed) && listed.value().size() == 1, "the compressed-run wim lists one file");
    if (!listed || listed.value().size() != 1) {
        return;
    }
    expect(listed.value()[0].size == 40000, "the run is 40000 bytes");
    auto &reader = *opened.value();
    expect_bytes(drain(reader, 0), std::vector<std::uint8_t>(40000, 'A'),
                 "the matches decode across both chunks");
}

/// @brief Honest refusals: damaged headers, unsupported codecs, split sets, plain damage.
void test_refusals(const std::string &interop) {
    const std::string good = read_whole(corpus("wim_stored_dirs.wim"));
    expect(good.size() > 0x100, "the corpus is readable for the refusal fixtures");
    if (good.size() <= 0x100) {
        return;
    }

    std::string bad_signature = good;
    bad_signature[0] = 'X';
    spit(interop + "/bad-signature.wim", bad_signature);
    auto refused = open_corpus(interop + "/bad-signature.wim");
    expect(!refused && refused.error().code == AzErrorCode::FormatCorrupt, "a missing MSWIM signature is refused");

    std::string bad_header_size = good;
    bad_header_size[8] = 0x00;
    bad_header_size[9] = 0x01;  // 256-byte header
    spit(interop + "/bad-header-size.wim", bad_header_size);
    auto short_header = open_corpus(interop + "/bad-header-size.wim");
    expect(!short_header && short_header.error().code == AzErrorCode::FormatUnsupported,
           "a header size other than 208 is refused");

    std::string bad_version = good;
    bad_version[0x0C] = 0x99;
    spit(interop + "/bad-version.wim", bad_version);
    auto unknown = open_corpus(interop + "/bad-version.wim");
    expect(!unknown && unknown.error().code == AzErrorCode::FormatUnsupported, "an unknown format version is refused");

    std::string lzx = good;
    lzx[0x10] = 0x02;  // compression
    lzx[0x12] = 0x04;  // LZX
    spit(interop + "/lzx.wim", lzx);
    auto lzx_wim = open_corpus(interop + "/lzx.wim");
    expect(!lzx_wim && lzx_wim.error().code == AzErrorCode::FormatUnsupported,
           "an LZX-compressed wim is refused with a hint");
    if (!lzx_wim) {
        expect(lzx_wim.error().suggestion.find("Compress:fast") != std::string::npos, "the refusal names a workaround");
    }

    std::string spanned = good;
    spanned[0x10] = 0x08;  // split set
    spit(interop + "/spanned.wim", spanned);
    auto spanned_wim = open_corpus(interop + "/spanned.wim");
    expect(!spanned_wim && spanned_wim.error().code == AzErrorCode::FormatUnsupported, "a split set is refused");

    std::string bad_table = good;
    bad_table[0x40] = 51;  // blob table length is not a multiple of 50
    spit(interop + "/bad-table.wim", bad_table);
    auto table_wim = open_corpus(interop + "/bad-table.wim");
    expect(!table_wim && table_wim.error().code == AzErrorCode::FormatCorrupt, "a misaligned blob table is refused");

    std::string damaged = good;
    damaged[640 + 16] = static_cast<char>(~damaged[640 + 16]);  // first blob payload
    spit(interop + "/damaged.wim", damaged);
    auto damaged_wim = open_corpus(interop + "/damaged.wim");
    expect(static_cast<bool>(damaged_wim), "a damaged payload still opens: the tree is intact");
    if (damaged_wim) {
        auto sink = damaged_wim.value()->open_entry(0, nullptr);
        expect(static_cast<bool>(sink), "the damaged entry still streams");
        if (sink) {
            std::vector<std::uint8_t> bytes;
            auto verdict = az::format::drain_to_vector(*sink.value(), bytes);
            expect(!verdict && verdict.error().code == AzErrorCode::FormatCorrupt,
                   "the SHA-1 mismatch is reported instead of handing out wrong bytes");
        }
    }

    spit(interop + "/truncated.wim", good.substr(0, 0x40));
    auto truncated = open_corpus(interop + "/truncated.wim");
    expect(!truncated && truncated.error().code == AzErrorCode::FormatCorrupt, "a file shorter than the header is refused");

    auto missing = open_corpus(interop + "/does-not-exist.wim");
    expect(!missing, "a missing wim reports an error");
}

/// @brief Probe classifies the signature, and the extension fallback stays honest.
void test_probe() {
    const std::vector<std::uint8_t> header = {'M', 'S', 'W', 'I', 'M', 0, 0, 0};
    expect(az::format::probe(header, "anything.bin") == Format::Wim, "the MSWIM signature probes as wim");
    expect(az::format::probe({}, "image.wim") == Format::Wim, "the extension fallback probes as wim");
}

}  // namespace

int main(int argc, char **argv) {
    static_cast<void>(argc);
    static_cast<void>(argv);
    az::engine_init();
    try {
        std::error_code ec;
        std::filesystem::create_directories(AZ_INTEROP_DIR, ec);
        test_probe();
        test_xpress_decoder();
        test_stored(corpus("wim_stored_dirs.wim"));
        test_two_images(corpus("wim_xpress_2images.wim"));
        test_stored_chunk(corpus("wim_xpress_rawchunk.wim"));
        test_compressed_run(corpus("wim_xpress_run.wim"));
        test_refusals(AZ_INTEROP_DIR);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d wim assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_wim: all assertions passed\n");
    return 0;
}
