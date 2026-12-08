/// @file tests/utest_codepage.cpp
/// @brief Code page resolution tests (TASK.md T1.12, FR-EXT-04, 01 §7).
///
/// Three layers:
///  - the decision chain itself: explicit `--codepage` -> container UTF-8 flag -> strict
///    UTF-8 -> four-candidate heuristic -> ANSI fallback, including the 0.85 confidence
///    boundary that asks the user;
///  - conversion: round-trip UTF-8 <-> GBK/Big5/Shift_JIS/EUC-KR through the host tables,
///    with illegal bytes degrading to U+FFFD rather than failing a listing;
///  - archive level: legacy zips built with raw name bytes (the sort of 1980s archives that
///    never heard of UTF-8) reach the right paths on disk, and 200 samples per language
///    decode with zero mojibake.
///
/// The generated corpus doubles as the fixture for tools/check_codepage_interop.py, which
/// re-reads it with python's `metadata_encoding` and compares names.

#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "az/codec/codec.h"
#include "az/codepage.h"
#include "az/extract.h"
#include "az/format/format.h"
#include "az/format/registry.h"

#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

namespace {

namespace fs = std::filesystem;

int g_failures = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 断言计数按本测试框架惯例集中一处

void expect(bool condition, const std::string &what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

auto work_dir() -> fs::path {
    const fs::path root{AZ_INTEROP_DIR};
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    return root;
}

/// @brief UTF-8 bytes to a filesystem path (the engine does the same thing internally).
auto to_path(std::string_view utf8) -> fs::path {
    std::u8string text;
    text.reserve(utf8.size());
    for (const char byte : utf8) {
        text.push_back(static_cast<char8_t>(static_cast<unsigned char>(byte)));
    }
    return fs::path{text};
}

void write_bytes(const fs::path &path, std::string_view bytes) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    // Open through the native path, not path.string(): the latter narrows via the system
    // ANSI code page and throws for names that page cannot represent.
    std::ofstream stream(path, std::ios::binary);
    if (!stream) {
        return;
    }
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

/// @brief "dir" + "/" + "leaf" without temporary-heavy concatenation chains.
auto path_of(std::string_view dir, std::string_view leaf) -> std::string {
    std::string out(dir);
    out.push_back('/');
    out.append(leaf);
    return out;
}

/// @brief One archive member with the name bytes exactly as they will be stored.
struct LegacyEntry {
    std::string name;
    std::string payload;
};

void put16(std::string &out, std::uint32_t value) {
    out.push_back(static_cast<char>(value & 0xFFU));
    out.push_back(static_cast<char>((value >> 8) & 0xFFU));
}

void put32(std::string &out, std::uint32_t value) {
    put16(out, value & 0xFFFFU);
    put16(out, (value >> 16) & 0xFFFFU);
}

/// @brief Hand-build a Store zip with raw (non-UTF-8-flagged) name bytes.
///
/// Real legacy archives predate the flag; neither our writer nor python's zipfile can emit
/// them, so the test writes the four structures itself. No ZIP64, no data descriptor:
/// exactly what a 1995 packer produced.
void write_legacy_zip(const fs::path &path, const std::vector<LegacyEntry> &entries) {
    struct Central {
        std::uint32_t crc = 0;
        std::uint32_t size = 0;
        std::uint32_t offset = 0;
        std::string name;
    };
    std::string out;
    std::vector<Central> central;
    // 2026-12-07 in DOS date, midnight.
    constexpr std::uint32_t dos_date = ((2026U - 1980U) << 9U) | (12U << 5U) | 7U;
    for (const auto &entry : entries) {
        Central record;
        const std::vector<std::uint8_t> payload_bytes(entry.payload.begin(), entry.payload.end());
        record.crc = az::codec::crc32(payload_bytes.data(), payload_bytes.size());
        record.size = static_cast<std::uint32_t>(entry.payload.size());
        record.offset = static_cast<std::uint32_t>(out.size());
        record.name = entry.name;
        put32(out, 0x04034b50U);
        put16(out, 20U);         // version needed
        put16(out, 0U);          // flags: no UTF-8 bit, no encryption
        put16(out, 0U);          // method: store
        put16(out, 0U);          // dos time
        put16(out, dos_date);
        put32(out, record.crc);
        put32(out, record.size);  // compressed
        put32(out, record.size);  // uncompressed
        put16(out, static_cast<std::uint32_t>(entry.name.size()));
        put16(out, 0U);  // extra length
        out += entry.name;
        out += entry.payload;
        central.push_back(std::move(record));
    }
    const auto central_offset = static_cast<std::uint32_t>(out.size());
    for (const auto &record : central) {
        put32(out, 0x02014b50U);
        put16(out, 20U);  // version made by (MS-DOS host: no unix mode)
        put16(out, 20U);  // version needed
        put16(out, 0U);
        put16(out, 0U);
        put16(out, 0U);
        put16(out, dos_date);
        put32(out, record.crc);
        put32(out, record.size);
        put32(out, record.size);
        put16(out, static_cast<std::uint32_t>(record.name.size()));
        put16(out, 0U);  // extra
        put16(out, 0U);  // comment
        put16(out, 0U);  // disk
        put16(out, 0U);  // internal attributes
        put32(out, 0U);  // external attributes
        put32(out, record.offset);
        out += record.name;
    }
    const auto central_size = static_cast<std::uint32_t>(out.size()) - central_offset;
    put32(out, 0x06054b50U);
    put16(out, 0U);
    put16(out, 0U);
    put16(out, static_cast<std::uint32_t>(central.size()));
    put16(out, static_cast<std::uint32_t>(central.size()));
    put32(out, central_size);
    put32(out, central_offset);
    put16(out, 0U);
    write_bytes(path, out);
}

// Vocabulary for the corpus: ordinary work-file names, not the detector's own profile
// (a scorer that only recognizes its word list would prove nothing).
constexpr const char *const AURORA_K_ZH_SAMPLES[] = {"\xE9\xA1\xB9\xE7\x9B\xAE\xE8\xB5\x84\xE6\x96\x99", "\xE4\xBC\x9A\xE8\xAE\xAE\xE8\xAE\xB0\xE5\xBD\x95", "\xE7\x85\xA7\xE7\x89\x87\xE5\xA4\x87\xE4\xBB\xBD", "\xE5\xAD\xA3\xE5\xBA\xA6\xE6\x8A\xA5\xE8\xA1\xA8", "\xE8\xAE\xBE\xE8\xAE\xA1\xE6\x96\x87\xE6\xA1\xA3", "\xE6\x95\xB0\xE6\x8D\xAE\xE5\xA4\x87\xE4\xBB\xBD", "\xE6\xB5\x8B\xE8\xAF\x95\xE7\xBB\x93\xE6\x9E\x9C", "\xE5\x8F\x91\xE5\xB8\x83\xE8\xAF\xB4\xE6\x98\x8E"};

constexpr const char *const AURORA_K_ZH_FILES[] = {"\xE6\x80\xBB\xE7\xBB\x93\x2E\x74\x78\x74", "\xE8\xAF\xB4\xE6\x98\x8E\x2E\x6D\x64", "\xE6\x95\xB0\xE6\x8D\xAE\x2E\x63\x73\x76", "\xE6\x8A\xA5\xE5\x91\x8A\x2E\x64\x6F\x63\x78", "\xE6\xB8\x85\xE5\x8D\x95\x2E\x78\x6C\x73\x78"};

constexpr const char *const AURORA_K_ZH_TW_SAMPLES[] = {"\xE5\xB0\x88\xE6\xA1\x88\xE8\xB3\x87\xE6\x96\x99", "\xE6\x9C\x83\xE8\xAD\xB0\xE8\xA8\x98\xE9\x8C\x84", "\xE7\x85\xA7\xE7\x89\x87\xE5\x82\x99\xE4\xBB\xBD", "\xE5\xAD\xA3\xE5\xBA\xA6\xE5\xA0\xB1\xE8\xA1\xA8", "\xE8\xA8\xAD\xE8\xA8\x88\xE6\x96\x87\xE4\xBB\xB6", "\xE6\x95\xB8\xE6\x93\x9A\xE5\x82\x99\xE4\xBB\xBD", "\xE6\xB8\xAC\xE8\xA9\xA6\xE7\xB5\x90\xE6\x9E\x9C", "\xE7\x99\xBC\xE4\xBD\x88\xE8\xAA\xAA\xE6\x98\x8E"};

constexpr const char *const AURORA_K_ZH_TW_FILES[] = {"\xE7\xB8\xBD\xE7\xB5\x90\x2E\x74\x78\x74", "\xE8\xAA\xAA\xE6\x98\x8E\x2E\x6D\x64", "\xE6\x95\xB8\xE6\x93\x9A\x2E\x63\x73\x76", "\xE5\xA0\xB1\xE5\x91\x8A\x2E\x64\x6F\x63\x78", "\xE6\xB8\x85\xE5\x96\xAE\x2E\x78\x6C\x73\x78"};

constexpr const char *const AURORA_K_JA_SAMPLES[] = {"\xE8\xB3\x87\xE6\x96\x99", "\xE4\xBC\x9A\xE8\xAD\xB0\xE8\xA8\x98\xE9\x8C\xB2", "\xE5\x86\x99\xE7\x9C\x9F", "\xE8\xA8\x88\xE7\x94\xBB\xE6\x9B\xB8", "\xE8\xA8\xAD\xE8\xA8\x88\xE6\x9B\xB8", "\xE5\xA0\xB1\xE5\x91\x8A"};

constexpr const char *const AURORA_K_JA_FILES[] = {"\xE5\xA0\xB1\xE5\x91\x8A\xE6\x9B\xB8\x2E\x74\x78\x74", "\xE8\xAA\xAC\xE6\x98\x8E\x2E\x6D\x64", "\xE3\x83\x87\xE3\x83\xBC\xE3\x82\xBF\x2E\x63\x73\x76", "\xE8\xAD\xB0\xE4\xBA\x8B\xE9\x8C\xB2\x2E\x64\x6F\x63\x78"};

constexpr const char *const AURORA_K_KO_SAMPLES[] = {"\xEC\x9E\x90\xEB\xA3\x8C", "\xED\x9A\x8C\xEC\x9D\x98\xEA\xB8\xB0\xEB\xA1\x9D", "\xEC\x82\xAC\xEC\xA7\x84", "\xEB\xB3\xB4\xEA\xB3\xA0\xEC\x84\x9C", "\xEC\x84\xA4\xEA\xB3\x84\xEB\xAC\xB8\xEC\x84\x9C", "\xEB\x8D\xB0\xEC\x9D\xB4\xED\x84\xB0"};

constexpr const char *const AURORA_K_KO_FILES[] = {"\xEC\x9A\x94\xEC\x95\xBD\x2E\x74\x78\x74", "\xEC\x84\xA4\xEB\xAA\x85\x2E\x6D\x64", "\xEB\x8D\xB0\xEC\x9D\xB4\xED\x84\xB0\x2E\x63\x73\x76", "\xEB\xB3\xB4\xEA\xB3\xA0\xEC\x84\x9C\x2E\x64\x6F\x63\x78"};

/// @brief First sample names for one code page (candidates order: 936, 950, 932, 949).
auto sample_span(unsigned cp) -> std::span<const char *const> {
    switch (cp) {
        case 936:
            return AURORA_K_ZH_SAMPLES;
        case 950:
            return AURORA_K_ZH_TW_SAMPLES;
        case 932:
            return AURORA_K_JA_SAMPLES;
        case 949:
            return AURORA_K_KO_SAMPLES;
        default:
            return {};
    }
}

auto file_span(unsigned cp) -> std::span<const char *const> {
    switch (cp) {
        case 936:
            return AURORA_K_ZH_FILES;
        case 950:
            return AURORA_K_ZH_TW_FILES;
        case 932:
            return AURORA_K_JA_FILES;
        case 949:
            return AURORA_K_KO_FILES;
        default:
            return {};
    }
}

auto extract_archive(const fs::path &archive, const fs::path &out, unsigned codepage) -> az::Result<az::extract::Report> {
    az::extract::Request request;
    request.archive = archive.string();
    request.options.mode = az::extract::Mode::Here;
    request.options.policy = az::extract::Policy::Overwrite;
    request.options.out_dir = out.string();
    request.options.codepage = codepage;
    return az::extract::run(request);
}

void test_chain() {
    using az::codepage::Source;

    // Slugs and parsing sit on the same table as the CLI option.
    expect(az::codepage::slug(936) == "gbk", "slug names GBK");
    expect(az::codepage::slug(65001) == "utf-8", "slug names UTF-8");
    unsigned parsed = 0;
    expect(az::codepage::parse("950", parsed) && parsed == 950, "numeric code page parses");
    expect(az::codepage::parse("big5", parsed) && parsed == 950, "named code page parses");
    expect(!az::codepage::parse("klingon", parsed), "unknown slug is rejected");

    // Conversion round-trips through the host tables, each code page with text that
    // actually belongs to it (best-fit mapping would otherwise legitimately lose glyphs).
    const auto cps = az::codepage::candidates();
    for (const unsigned cp : cps) {
        const std::string_view text = sample_span(cp)[0];
        const std::string encoded = az::codepage::encode(text, cp);
        expect(!encoded.empty(), "encode produces bytes for " + az::codepage::slug(cp));
        expect(az::codepage::decode(encoded, cp) == text, "decode round-trips " + az::codepage::slug(cp));
    }

    // Broken bytes degrade to U+FFFD instead of failing the name.
    const std::string broken = std::string("\xFF\xFF\xFF", 3);
    const std::string repaired = az::codepage::decode(broken, 936);
    expect(repaired == "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD", "illegal bytes become U+FFFD");

    const std::string_view sample = sample_span(936)[0];

    // Chain step 1: explicit wins over everything, even a UTF-8 flag.
    {
        const std::vector<az::codepage::Sample> samples = {{.bytes = sample, .flagged_utf8 = true}};
        const auto detected = az::codepage::detect(samples, 950, 936);
        expect(detected.cp == 950 && detected.source == Source::Explicit && detected.confidence == 1.0,
               "explicit code page short-circuits detection");
    }
    // Chain step 2: the container flag wins over the bytes themselves.
    {
        const std::string legacy = az::codepage::encode(sample, 936);
        const std::vector<az::codepage::Sample> samples = {{.bytes = legacy, .flagged_utf8 = true}};
        const auto detected = az::codepage::detect(samples, 0, 936);
        expect(detected.cp == az::codepage::kUtf8 && detected.source == Source::NameFlag,
               "a UTF-8 flag is trusted without scoring");
    }
    // Chain step 3: unflagged bytes that happen to be valid UTF-8.
    {
        const std::vector<az::codepage::Sample> samples = {{.bytes = sample, .flagged_utf8 = false}};
        const auto detected = az::codepage::detect(samples, 0, 936);
        expect(detected.cp == az::codepage::kUtf8 && detected.source == Source::Utf8Valid,
               "valid UTF-8 without a flag is accepted");
    }
    // ASCII is the degenerate UTF-8 case, not a legacy guess.
    {
        const std::vector<az::codepage::Sample> samples = {{.bytes = "readme.txt", .flagged_utf8 = false}};
        const auto detected = az::codepage::detect(samples, 0, 936);
        expect(detected.cp == az::codepage::kUtf8 && !detected.ambiguous(), "ASCII names are UTF-8");
    }
    // Chain step 4: the heuristic picks the language the characters belong to.
    for (const unsigned cp : cps) {
        const std::span<const char *const> vocabulary = sample_span(cp);
        std::vector<std::string> encoded;
        encoded.reserve(4);
        for (std::size_t n = 0; n < 4 && n < vocabulary.size(); ++n) {
            encoded.push_back(az::codepage::encode(vocabulary[n], cp));
        }
        std::vector<az::codepage::Sample> samples;
        samples.reserve(encoded.size());
        for (const auto &text : encoded) {
            samples.push_back({.bytes = text, .flagged_utf8 = false});
        }
        const auto detected = az::codepage::detect(samples, 0, 936);
        expect(detected.cp == cp, "heuristic picks " + az::codepage::slug(cp) + " (got " + az::codepage::slug(detected.cp) + ")");
        expect(detected.source == Source::Heuristic, "heuristic reports its provenance");
        expect(!detected.ambiguous(), "realistic names clear the 0.85 threshold for " + az::codepage::slug(cp));
    }
    // Chain step 5: bytes that no candidate can read fall back to the ANSI code page, and
    // bytes that decode into nonsense stay below the threshold instead of pretending.
    {
        const std::string noise("\x80\x80\x80", 3);
        const std::vector<az::codepage::Sample> samples = {{.bytes = noise, .flagged_utf8 = false}};
        const auto detected = az::codepage::detect(samples, 0, 936);
        expect(detected.source == Source::AnsiFallback && detected.confidence == 0.0 && detected.cp == 936,
               "undecodable bytes fall back to the ANSI code page");
    }
    {
        const std::string junk("\xC0\xC1\xF5\xFF", 4);
        const std::vector<az::codepage::Sample> samples = {{.bytes = junk, .flagged_utf8 = false}};
        const auto detected = az::codepage::detect(samples, 0, 936);
        expect(detected.confidence < az::codepage::kConfidence && detected.ambiguous(),
               "nonsense decodings stay below the prompt threshold");
    }
}

void test_end_to_end(const fs::path &dir) {
    struct Case {
        unsigned cp = 0;
        std::string folder_bytes;
        std::string relative_bytes;
        std::string expected;
    };

    std::vector<Case> cases;
    for (const unsigned cp : az::codepage::candidates()) {
        const std::string_view folder = sample_span(cp)[0];
        const std::string expected = path_of(folder, file_span(cp)[0]);
        cases.push_back({.cp = cp,
                         .folder_bytes = az::codepage::encode(folder, cp),
                         .relative_bytes = az::codepage::encode(expected, cp),
                         .expected = expected});
    }

    for (const auto &one : cases) {
        const std::string cp_name = az::codepage::slug(one.cp);
        const fs::path archive = dir / ("legacy_" + std::to_string(one.cp) + ".zip");
        write_legacy_zip(archive, {{.name = one.folder_bytes + "/"}, {.name = one.relative_bytes, .payload = "payload"}});
        const fs::path out = dir / ("legacy_out_" + std::to_string(one.cp));
        auto ran = extract_archive(archive, out, 0);
        expect(static_cast<bool>(ran), "legacy archive extracts (" + cp_name + ")");
        if (!ran) {
            continue;
        }
        expect(ran.value().name_codepage == one.cp,
               "extraction chose " + cp_name + " (got " + az::codepage::slug(ran.value().name_codepage) + ", confidence " +
                   std::to_string(ran.value().name_confidence) + ")");
        expect(!ran.value().name_ambiguous,
               "realistic archive is above the confidence threshold for " + cp_name + " (confidence " +
                   std::to_string(ran.value().name_confidence) + ")");
        const fs::path landed = out / to_path(one.expected);
        expect(fs::is_regular_file(landed), "decoded name reaches the disk: " + one.expected);
        if (fs::is_regular_file(landed)) {
            std::ifstream stream(landed, std::ios::binary);
            expect(std::string{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()} == "payload",
                   "payload survives the codepage path");
        }
        // The explicit option must short-circuit: a wrong code page yields mojibake names,
        // which is the observable difference between "detected" and "told".
        const unsigned wrong_cp = one.cp == 950 ? 936 : 950;
        const fs::path wrong_out = dir / ("legacy_wrong_" + std::to_string(one.cp));
        auto wrong = extract_archive(archive, wrong_out, wrong_cp);
        expect(static_cast<bool>(wrong), "explicit wrong code page still extracts");
        if (wrong) {
            expect(wrong.value().name_codepage == wrong_cp, "explicit code page is reported back");
            expect(!fs::is_regular_file(wrong_out / to_path(one.expected)), "explicit code page bypasses detection");
        }
    }
}

/// @brief 200 legacy archives per language; every name must decode with zero mojibake.
void test_corpus(const fs::path &dir) {
    const fs::path corpus = dir / "corpus";
    std::string manifest;
    std::size_t checked = 0;
    std::size_t confident = 0;
    for (const unsigned cp : az::codepage::candidates()) {
        const std::span<const char *const> folders = sample_span(cp);
        const std::span<const char *const> files = file_span(cp);
        for (std::size_t sample = 0; sample < 200; ++sample) {
            const std::string folder = folders[sample % folders.size()];
            const std::string file = files[(sample * 7) % files.size()];
            const std::string relative = path_of(folder, file);
            const std::string name = "cp" + std::to_string(cp) + "_" + std::to_string(sample) + ".zip";
            const std::string folder_bytes = az::codepage::encode(folder, cp);
            const std::string relative_bytes = az::codepage::encode(relative, cp);
            write_legacy_zip(corpus / name, {{.name = folder_bytes + "/"}, {.name = relative_bytes, .payload = "x"}});

            // Archive-level detection, exactly as extraction would run it.
            const std::vector<az::codepage::Sample> samples = {{.bytes = folder_bytes, .flagged_utf8 = false},
                                                              {.bytes = relative_bytes, .flagged_utf8 = false}};
            const auto detected = az::codepage::detect(samples, 0, 936);
            expect(detected.cp == cp, name + ": detected " + az::codepage::slug(detected.cp));
            // Below-threshold cases are the NeedsCodepage path, not a decoding error: the
            // name must still decode correctly, the user is just asked first.
            if (!detected.ambiguous()) {
                ++confident;
            }
            std::string mojibake_message(name);
            mojibake_message.append(": zero mojibake for ").append(relative);
            expect(az::codepage::decode(relative_bytes, detected.cp) == relative, mojibake_message);
            ++checked;

            manifest.append(name);
            manifest.push_back('\t');
            manifest.append(std::to_string(cp));
            manifest.push_back('\t');
            manifest.append(folder);
            manifest.push_back('|');
            manifest.append(relative);
            manifest.push_back('\n');
        }
    }
    write_bytes(dir / "cases.txt", manifest);
    expect(checked == 800, "corpus covers 200 samples for each of the four code pages");
    // Realistic names should mostly clear the threshold; a minority below it is the prompt
    // path working as designed, not a detection failure.
    expect(confident * 10 >= checked * 9, "at least 90% of the corpus is above the 0.85 threshold");
}

}  // namespace

auto main() -> int {
    try {
        az::codec::register_builtins();
        az::codec::register_thirdparty();
        az::codec::register_lzma();
        az::format::register_builtin_containers();

        const fs::path dir = work_dir();
        test_chain();
        test_end_to_end(dir);
        test_corpus(dir);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", e.what());
        ++g_failures;
    } catch (...) {
        std::fprintf(stderr, "FAIL: unexpected non-standard exception\n");
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d codepage test(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_codepage: all code page checks passed\n");
    return 0;
}
