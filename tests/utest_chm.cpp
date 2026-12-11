/// @file tests/utest_chm.cpp
/// @brief Microsoft compiled HTML Help reader tests (TASK.md T1.6, FR-FMT-05).
///
/// The corpus is written by tools/make_wide_corpus.py, which assembles the ITSF / ITSP /
/// PMGL records and an MSCompressed content stream out of LZX uncompressed blocks -- no
/// encoder needed, because a type-3 block carries its bytes verbatim. Plaintext is
/// deterministic, so the assertions recompute it instead of storing it beside the fixture.
///
/// Covered: stored entries read straight out of the data section, compressed entries
/// across several 32 KiB frames, an entry that starts mid-frame, the LZXC reset interval
/// (one reset every two frames and one per frame), an uncompressed-only help file, and the
/// honest refusals (bad signature, unknown ITSF version, data section out of range).
///
/// What this corpus cannot prove on its own: real multi-hundred-megabyte CHMs and the
/// Huffman/aligned block types. Those come from the machine's own help files, checked
/// against `hh.exe -decompile` by tools/check_chm_windows.py.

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

/// @brief Payload generator, byte-identical to tools/make_wide_corpus.py's `chm_payload`.
auto chm_payload(std::size_t size, const std::string &tag) -> std::vector<std::uint8_t> {
    std::vector<std::uint8_t> out;
    out.reserve(size + tag.size());
    std::uint32_t state = 0x13579BDF;
    while (out.size() < size) {
        out.insert(out.end(), tag.begin(), tag.end());
        state = (state * 1103515245U + 12345U) & 0xFFFFFFFFU;
        out.push_back(static_cast<std::uint8_t>((state >> 16) & 0xFFU));
    }
    out.resize(size);
    return out;
}

/// @brief Compare two payloads, naming the first byte that differs.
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
    return az::format::FormatRegistry::instance().open_reader(Format::Chm, options);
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

constexpr const char *K_INDEX = "<html><body>chm index</body></html>\n";
constexpr const char *K_DATA = "AuroraZip CHM content stream line.\n";
constexpr const char *K_TAIL = "tail\n";
constexpr const char *K_STORED = "stored section line\n";

/// @brief A transform-bearing help file: three compressed entries plus one stored entry.
/// @param reset_every_frames LZXC reset interval the fixture was built with; only the
///        message differs, the assertions are the same because a reset is transparent.
void test_transform(const std::string &path, int reset_every_frames) {
    const std::string label = "chm (reset every " + std::to_string(reset_every_frames) + " frames)";
    auto opened = open_corpus(path);
    expect(static_cast<bool>(opened), label + " opens");
    if (!opened) {
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed), label + " lists");
    if (!listed) {
        return;
    }
    const auto &entries = listed.value();
    expect(entries.size() == 5, label + " five entries are listed");
    if (entries.size() != 5) {
        return;
    }
    expect(entries[0].path == "index.htm" && entries[0].size == 3000, label + " first entry");
    expect(entries[1].path == "data.bin" && entries[1].size == 70000, label + " multi-frame entry");
    expect(entries[2].path == "tail.txt" && entries[2].size == 200, label + " late entry");
    expect(entries[3].path == "empty.bin" && entries[3].size == 0, label + " empty entry");
    expect(entries[4].path == "stored.txt" && entries[4].size == 500, label + " stored entry");
    for (const auto &entry : entries) {
        expect(entry.kind == EntryKind::File, label + ": chm members are files");
        expect(entry.name_utf8, label + ": ITSS names are declared UTF-8");
        expect(entry.packed_size == -1, label + ": CHM packs one stream, not per entry");
    }
    auto &reader = *opened.value();
    expect_bytes(drain(reader, 0), chm_payload(3000, K_INDEX), label + ": index.htm");
    // 70000 bytes from offset 3000 cross three frames *and* a reset boundary, so this
    // single entry proves both the frame walk and the per-segment decoder restart.
    expect_bytes(drain(reader, 1), chm_payload(70000, K_DATA), label + ": data.bin across frames");
    expect_bytes(drain(reader, 2), chm_payload(200, K_TAIL), label + ": mid-frame tail.txt");
    expect(drain(reader, 3).empty(), label + ": empty.bin decodes to nothing");
    expect_bytes(drain(reader, 4), chm_payload(500, K_STORED), label + ": stored.txt from the data section");

    auto meta = reader.meta();
    expect(static_cast<bool>(meta), label + ": meta succeeds");
    if (meta) {
        expect(meta.value().format == Format::Chm, label + ": the format is reported");
        expect(meta.value().entry_count == 5, label + ": the entry count is reported");
        expect(meta.value().total_size == 3000 + 70000 + 200 + 0 + 500, label + ": the uncompressed total");
        expect(meta.value().packed_size > 0, label + ": the on-disk size is reported");
    }
}

/// @brief A help file with no LZXC units: stored entries only.
void test_stored_only(const std::string &path) {
    auto opened = open_corpus(path);
    expect(static_cast<bool>(opened), "a stored-only chm opens");
    if (!opened) {
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed) && listed.value().size() == 2, "two stored entries are listed");
    if (!listed || listed.value().size() != 2) {
        return;
    }
    expect(listed.value()[0].path == "only.txt" && listed.value()[0].size == 777, "the stored entry");
    auto &reader = *opened.value();
    expect_bytes(drain(reader, 0), chm_payload(777, "stored only line\n"), "the stored-only payload");
    expect(drain(reader, 1).empty(), "the empty stored entry decodes to nothing");
}

/// @brief A Huffman-coded (verbatim block) content stream that walks the LRU offset slots.
///
/// The archive carries the plaintext twice: `text.bin` is the verbatim stream and
/// `expected.bin` is the same bytes stored raw, so the assertion needs no hard-coded data.
void test_verbatim(const std::string &path) {
    auto opened = open_corpus(path);
    expect(static_cast<bool>(opened), "the verbatim chm opens");
    if (!opened) {
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed) && listed.value().size() == 2, "the verbatim chm lists two entries");
    if (!listed || listed.value().size() != 2) {
        return;
    }
    auto &reader = *opened.value();
    const auto expected = drain(reader, 1);
    expect(!expected.empty(), "the stored copy of the plaintext reads back");
    // Slot 2 (R2), then slot 1 (R1), then slot 0 (R0), then slot 2 again: the reference
    // decoders only refill R0 for the R2 slot, so any other rotation shows up as a byte
    // difference here.
    expect_bytes(drain(reader, 0), expected, "the verbatim stream matches the stored copy");
}

/// @brief Honest refusals: damaged or unsupported headers.
void test_refusals(const std::string &interop) {
    const std::string good = read_whole(corpus("chm_lzx_3files.chm"));
    expect(good.size() > 0x60, "the corpus is readable for the refusal fixtures");
    if (good.size() <= 0x60) {
        return;
    }

    std::string bad_signature = good;
    bad_signature[0] = 'X';
    spit(interop + "/bad-signature.chm", bad_signature);
    auto refused = open_corpus(interop + "/bad-signature.chm");
    expect(!refused && refused.error().code == AzErrorCode::FormatCorrupt, "a missing ITSF signature is refused");

    std::string bad_version = good;
    bad_version[4] = 4;  // ITSF v4 is not a layout this reader knows
    spit(interop + "/bad-version.chm", bad_version);
    auto unknown = open_corpus(interop + "/bad-version.chm");
    expect(!unknown && unknown.error().code == AzErrorCode::FormatUnsupported, "an unknown ITSF version is refused");

    std::string bad_data = good;
    for (int i = 0; i < 8; ++i) {
        bad_data[0x58 + static_cast<std::size_t>(i)] = 0xFF;  // data_offset past EOF
    }
    spit(interop + "/bad-data-offset.chm", bad_data);
    auto broken = open_corpus(interop + "/bad-data-offset.chm");
    expect(!broken && broken.error().code == AzErrorCode::FormatCorrupt, "a data section past EOF is refused");

    std::string truncated = good.substr(0, 0x40);
    spit(interop + "/truncated.chm", truncated);
    auto shorty = open_corpus(interop + "/truncated.chm");
    expect(!shorty && shorty.error().code == AzErrorCode::FormatCorrupt, "a file shorter than the ITSF header is refused");

    auto missing = open_corpus(interop + "/does-not-exist.chm");
    expect(!missing, "a missing chm reports an error");
}

/// @brief Probe classifies the signature, and the extension fallback stays honest.
void test_probe() {
    const std::vector<std::uint8_t> header = {'I', 'T', 'S', 'F', 3, 0, 0, 0};
    expect(az::format::probe(header, "anything.bin") == Format::Chm, "the ITSF signature probes as chm");
    expect(az::format::probe({}, "help.chm") == Format::Chm, "the extension fallback probes as chm");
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
        test_transform(corpus("chm_lzx_3files.chm"), 2);
        test_transform(corpus("chm_lzx_reset1.chm"), 1);
        test_verbatim(corpus("chm_lzx_verbatim.chm"));
        test_stored_only(corpus("chm_stored_only.chm"));
        test_refusals(AZ_INTEROP_DIR);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d chm assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_chm: all assertions passed\n");
    return 0;
}
