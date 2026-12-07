/// @file tests/utest_zip.cpp
/// @brief zip container reader/writer tests: cross-decode a python-zipfile-produced
///        archive, writer self-roundtrip, and the honest-refusal paths (TASK.md T1.4,
///        01 §2/§9, FR-FMT-01/07).
///
/// The fixture tests/corpus/zip_py_5files.zip is written by python's stdlib zipfile --
/// a different implementation from the zlib/bzip2 backends we link. Reading it
/// byte-exactly proves one golden direction; writer outputs are placed in
/// AZ_INTEROP_DIR for tools/check_zip_interop.py to decode with libarchive and
/// python zipfile again, proving the reverse one.
///
/// Skips cleanly when zlib is not linked (AZ_HAVE_ZLIB off), mirroring utest_7z.cpp.

#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/format/archive.h"
#include "az/format/registry.h"

#ifndef AZ_REPO_ROOT
#define AZ_REPO_ROOT "."
#endif

#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

namespace {

int g_failures = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 断言计数按本测试框架惯例集中一处
bool g_reader_linked = false;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 注册探测结果供后续用例共用

void expect(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

/// @brief Payload generators, byte-identical to tools/make_zip_corpus.py.
std::vector<uint8_t> repeat_text(const std::string &unit, int times) {
    std::vector<uint8_t> out;
    out.reserve(unit.size() * static_cast<std::size_t>(times));
    for (int i = 0; i < times; ++i) {
        out.insert(out.end(), unit.begin(), unit.end());
    }
    return out;
}

std::vector<uint8_t> alpha_bytes() { return repeat_text("AuroraZip 7z cross-check line. ", 400); }
std::vector<uint8_t> beta_bytes() { return repeat_text("beta payload 0123456789 ", 300); }
std::vector<uint8_t> gamma_bytes() {
    std::vector<uint8_t> out;
    out.reserve(1000);
    for (int i = 0; i < 1000; ++i) {
        out.push_back(static_cast<uint8_t>(65 + (i % 26)));
    }
    return out;
}

std::vector<uint8_t> utf8_name_bytes() {
    std::vector<uint8_t> out;
    out.reserve(200);
    for (int i = 0; i < 200; ++i) {
        out.push_back(static_cast<uint8_t>(48 + (i % 10)));
    }
    return out;
}

/// The fixture's non-ASCII member name, spelled in UTF-8 without CJK literals in source.
std::string utf8_name() {
    std::string name;
    name.push_back(static_cast<char>(0xE4));
    name.push_back(static_cast<char>(0xB8));
    name.push_back(static_cast<char>(0xAD));
    name.push_back(static_cast<char>(0xE6));
    name.push_back(static_cast<char>(0x96));
    name.push_back(static_cast<char>(0x87));
    name.push_back('.');
    name.push_back('t');
    name.push_back('x');
    name.push_back('t');
    return name;
}

std::string corpus_path() { return std::string{AZ_REPO_ROOT} + "/tests/corpus/zip_py_5files.zip"; }

auto open_fixture() -> std::unique_ptr<az::format::IArchiveReader> {
    az::format::OpenOptions options;
    options.path = corpus_path();
    auto opened = az::format::FormatRegistry::instance().open_reader(az::format::Format::Zip, options);
    if (!opened.ok()) {
        std::fprintf(stderr, "  [diag] open failed: %s\n", opened.error().message.c_str());
        return nullptr;
    }
    return std::move(opened.value());
}

void test_reader_registered() {
    az::codec::register_builtins();
    az::codec::register_thirdparty();
    az::format::FormatRegistry::instance().reset();
    az::format::register_builtin_containers();
    g_reader_linked = az::format::FormatRegistry::instance().has_reader(az::format::Format::Zip);
    if (!g_reader_linked) {
        std::printf("  zip container not linked in this build; skipping reader checks\n");
        return;
    }
    expect(az::format::FormatRegistry::instance().has_writer(az::format::Format::Zip),
           "zip writer registered with zlib linked");
    expect(!az::format::FormatRegistry::instance().has_writer(az::format::Format::Rar5), "RAR writer stays absent");
}

void test_cross_decode() {
    if (!g_reader_linked) {
        return;
    }
    std::FILE *probe = nullptr;
#ifdef _WIN32
    fopen_s(&probe, corpus_path().c_str(), "rb");
#else
    probe = std::fopen(corpus_path().c_str(), "rb");
#endif
    if (probe == nullptr) {
        std::fprintf(stderr, "FAIL: fixture missing: %s (run tools/make_zip_corpus.py)\n", corpus_path().c_str());
        ++g_failures;
        return;
    }
    std::fclose(probe);

    auto reader = open_fixture();
    expect(reader != nullptr, "python-zipfile-written archive opens through our reader");
    if (reader == nullptr) {
        return;
    }

    auto listed = reader->list();
    expect(static_cast<bool>(listed), "list() succeeds");
    if (!listed.ok()) {
        return;
    }
    const std::vector<az::format::EntryInfo> &entries = listed.value();
    expect(entries.size() == 5, "five members (4 files + 1 directory)");

    struct Expect {
        std::string path;
        std::vector<uint8_t> bytes;
    };
    const std::vector<Expect> want = {{.path="alpha.txt", .bytes=alpha_bytes()},
                                      {.path="beta.txt", .bytes=beta_bytes()},
                                      {.path="sub/gamma.dat", .bytes=gamma_bytes()},
                                      {.path=utf8_name(), .bytes=utf8_name_bytes()}};
    for (const auto &exp : want) {
        size_t idx = entries.size();
        for (size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].path == exp.path) {
                idx = i;
                break;
            }
        }
        if (idx == entries.size()) {
            std::fprintf(stderr, "FAIL: %s absent from listing\n", exp.path.c_str());
            ++g_failures;
            continue;
        }
        expect(entries[idx].kind == az::format::EntryKind::File, "file entries typed as files");
        expect(std::cmp_equal(entries[idx].size ,exp.bytes.size()), "declared size matches payload");

        auto sink = reader->open_entry(idx, nullptr);
        if (!sink.ok()) {
            std::fprintf(stderr, "FAIL: open_entry(%s): %s\n", exp.path.c_str(), sink.error().message.c_str());
            ++g_failures;
            continue;
        }
        std::vector<uint8_t> out;
        auto drained = az::format::drain_to_vector(*sink.value(), out);
        expect(static_cast<bool>(drained), "entry extracts without error");
        expect(out == exp.bytes, "python-zipfile-encoded payload decodes byte-exact");
        expect(entries[idx].has_crc && entries[idx].crc32 == az::codec::crc32(exp.bytes.data(), exp.bytes.size()),
               "stored CRC agrees with the payload we decoded");
        // DOS date carries the pinned even-second fixture time; no UT extra is present.
        expect(entries[idx].mtime == 1700000000, "DOS mtime converts back to the pinned Unix second");
    }

    size_t dirs = 0;
    for (const auto &info : entries) {
        if (info.kind == az::format::EntryKind::Directory) {
            ++dirs;
            // The engine reports directory names without the trailing slash (01 §7);
            // EntryKind carries the type, same as the 7z reader.
            expect(info.path == "sub", "directory entry name normalised");
        }
    }
    expect(dirs == 1, "one directory member");

    auto meta = reader->meta();
    expect(static_cast<bool>(meta), "meta() available");
    if (meta.ok()) {
        expect(meta.value().format == az::format::Format::Zip, "meta names the container");
        expect(meta.value().entry_count == 5, "meta entry count");
        const int64_t total = static_cast<int64_t>(alpha_bytes().size() + beta_bytes().size() + gamma_bytes().size() +
                                                   utf8_name_bytes().size());
        expect(meta.value().total_size == total, "meta total size is the payload sum");
        expect(!meta.value().encrypted_names, "plaintext names read back unencrypted");
    }
}

void test_honest_refusals() {
    if (!g_reader_linked) {
        return;
    }
    auto reader = open_fixture();
    if (reader == nullptr) {
        expect(false, "refusal test needs the fixture open");
        return;
    }
    auto listed = reader->list();
    if (!listed.ok()) {
        return;
    }

    expect(!reader->open_entry(listed.value().size() + 5, nullptr).ok(), "index out of range rejected");

    // Unencrypted entries ignore the password reference (archive.h, 05 §4); the
    // sentinel pointer is never dereferenced because no crypto path exists.
    auto with_password = reader->open_entry(0, reinterpret_cast<const az::SecureBuffer *>(1));  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): 哨兵指针从不解引用
    expect(with_password.ok(), "password on a plain entry is ignored, not fatal");
}

void test_damaged_archive() {
    if (!g_reader_linked) {
        return;
    }
    // Keep only the first local header: no EOCD, so the parser must refuse with an
    // error code, never crash or hang (01 §9, ARCH §5).
    std::FILE *in = nullptr;
#ifdef _WIN32
    fopen_s(&in, corpus_path().c_str(), "rb");
#else
    in = std::fopen(corpus_path().c_str(), "rb");
#endif
    if (in == nullptr) {
        return;  // fixture absence already recorded elsewhere
    }
    std::vector<uint8_t> blob(64);
    const size_t got = std::fread(blob.data(), 1, blob.size(), in);
    std::fclose(in);
    blob.resize(got);

    const std::string cut = std::string{AZ_INTEROP_DIR} + "/zip_truncated.zip";
    std::FILE *out = nullptr;
#ifdef _WIN32
    fopen_s(&out, cut.c_str(), "wb");
#else
    out = std::fopen(cut.c_str(), "wb");
#endif
    if (out == nullptr) {
        return;
    }
    const size_t keep = got > 30 ? 30 : got;  // local header only
    std::fwrite(blob.data(), 1, keep, out);
    std::fclose(out);

    az::format::OpenOptions options;
    options.path = cut;
    auto opened = az::format::FormatRegistry::instance().open_reader(az::format::Format::Zip, options);
    expect(!opened.ok(), "truncated archive rejected with an error");
    std::remove(cut.c_str());
}

void test_probe_recognises_zip() {
    std::vector<uint8_t> header{0x50, 0x4B, 0x03, 0x04, 0x14, 0x00, 0x00, 0x00};
    expect(az::format::probe(header, "whatever") == az::format::Format::Zip, "zip magic classifies");
}

/// @brief Deterministic names let the external interop gate pick up these exact
///        archives after this test finishes (01 §9 cross-decode in both directions).
std::string roundtrip_path(const std::string &name) {
    const std::filesystem::path dir{AZ_INTEROP_DIR};
    std::filesystem::create_directories(dir);
    return (dir / (name + ".zip")).string();
}

struct Record {
    std::string path;
    az::format::EntryKind kind;
    std::vector<uint8_t> bytes;
    std::string link_target;
};

/// @brief Write a small archive through the registry, then read it back through the
///        registry and compare every entry byte-exactly (01 §9).
void roundtrip(const std::string &name, const std::string &codec, bool solid, const std::vector<Record> &records) {
    const std::string path = roundtrip_path(name);
    az::format::CreateOptions options;
    options.codec = codec;
    options.solid = solid;
    auto created = az::format::FormatRegistry::instance().create_writer(az::format::Format::Zip, path, options);
    if (!created.ok()) {
        std::fprintf(stderr, "FAIL: create_writer(%s): %s\n", codec.c_str(), created.error().message.c_str());
        ++g_failures;
        return;
    }
    for (const Record &record : records) {
        az::format::EntryInfo info;
        info.path = record.path;
        info.kind = record.kind;
        info.size = static_cast<int64_t>(record.bytes.size());
        info.mtime = 1700000000;
        info.link_target = record.link_target;
        auto source = az::format::make_memory_reader(record.bytes);
        auto added = created.value()->add(info, *source);
        expect(static_cast<bool>(added), "writer add succeeds");
    }
    auto finished = created.value()->finish();
    if (!finished.ok()) {
        std::fprintf(stderr, "FAIL: finish detail: %s\n", finished.error().message.c_str());
    }
    expect(static_cast<bool>(finished), "writer finish succeeds");
    created.value().reset();

    az::format::OpenOptions open;
    open.path = path;
    auto opened = az::format::FormatRegistry::instance().open_reader(az::format::Format::Zip, open);
    if (!opened.ok()) {
        std::fprintf(stderr, "FAIL: reopen %s: %s\n", codec.c_str(), opened.error().message.c_str());
        ++g_failures;
        return;
    }
    auto listed = opened.value()->list();
    if (!listed.ok()) {
        std::fprintf(stderr, "FAIL: list %s: %s\n", codec.c_str(), listed.error().message.c_str());
        ++g_failures;
        return;
    }
    expect(listed.value().size() == records.size(), "entry count survives write/read");
    for (size_t i = 0; i < records.size() && i < listed.value().size(); ++i) {
        const auto &entry = listed.value()[i];
        expect(entry.path == records[i].path, "entry name survives write/read");
        expect(entry.kind == records[i].kind, "entry kind survives write/read");
        expect(std::cmp_equal(entry.size ,records[i].bytes.size()), "entry size survives write/read");
        // zip always carries a CRC in the central directory, directories included.
        expect(entry.has_crc && entry.crc32 == az::codec::crc32(records[i].bytes.data(), records[i].bytes.size()),
               "entry CRC survives write/read");
        // The Extended Timestamp extra keeps mtime exact at second precision.
        expect(entry.mtime == 1700000000, "entry mtime survives write/read exactly");
        if (records[i].kind == az::format::EntryKind::Directory) {
            continue;
        }
        auto sink = opened.value()->open_entry(i, nullptr);
        if (!sink.ok()) {
            std::fprintf(stderr, "FAIL: open_entry %s (%s): %s\n", records[i].path.c_str(), codec.c_str(),
                         sink.error().message.c_str());
            ++g_failures;
            continue;
        }
        std::vector<uint8_t> out;
        auto drained = az::format::drain_to_vector(*sink.value(), out);
        expect(static_cast<bool>(drained), "drain succeeds");
        expect(out == records[i].bytes, "payload round-trips byte-exactly");
        if (records[i].kind == az::format::EntryKind::Symlink) {
            expect(out.size() == records[i].link_target.size(), "symlink payload is the target text");
        }
    }
    // The archive stays in AZ_INTEROP_DIR: check_zip_interop.py decodes it with
    // libarchive and python zipfile as the reverse half of the golden contract.
}

void test_writer_roundtrip() {
    if (!az::format::FormatRegistry::instance().has_writer(az::format::Format::Zip)) {
        return;
    }
    const std::vector<Record> records = {
        {.path="alpha.txt", .kind=az::format::EntryKind::File, .bytes=alpha_bytes(), .link_target={}},
        {.path="beta.txt", .kind=az::format::EntryKind::File, .bytes=beta_bytes(), .link_target={}},
        {.path="sub", .kind=az::format::EntryKind::Directory, .bytes={}, .link_target={}},
        {.path="sub/gamma.dat", .kind=az::format::EntryKind::File, .bytes=gamma_bytes(), .link_target={}},
    };
    // Every codec in both solid modes; zip has no solid concept, so the flag must be
    // harmlessly ignored rather than rejected (01 §3.2 defaults differ per format).
    for (const char *codec : {"store", "deflate", "bzip2"}) {
        for (const bool solid : {false, true}) {
            roundtrip(std::string{codec} + (solid ? "_solid" : "_plain"), codec, solid, records);
        }
    }
    // Empty files and symlinks exercise the attribute/external-attr paths. Kept out of
    // the interop set: foreign tools materialise symlinks inconsistently on Windows.
    const std::vector<Record> specials = {
        {.path="empty.txt", .kind=az::format::EntryKind::File, .bytes={}, .link_target={}},
        {.path="data.txt", .kind=az::format::EntryKind::File, .bytes=beta_bytes(), .link_target={}},
        {.path="link", .kind=az::format::EntryKind::Symlink, .bytes=std::vector<uint8_t>{'t', 'a', 'r', 'g', 'e', 't'}, .link_target="target"},
    };
    roundtrip("specials", "deflate", true, specials);

    // 64 entries: pushes the pipeline window (threads x 2) through several refill
    // rounds and verifies central-directory order equals submission order.
    std::vector<Record> many;
    many.reserve(64);
for (int i = 0; i < 64; ++i) {
        many.push_back(Record{.path="bulk/file_" + std::to_string(i) + ".bin",
                              .kind=az::format::EntryKind::File,
                              .bytes=repeat_text("AuroraZip bulk entry payload. ", 2000 + i), .link_target={}});
    }
    roundtrip("many-entries", "deflate", false, many);
}

void test_writer_refusals() {
    if (!az::format::FormatRegistry::instance().has_writer(az::format::Format::Zip)) {
        return;
    }
    az::format::CreateOptions bad;
    bad.codec = "rot13";
    expect(!az::format::FormatRegistry::instance().create_writer(az::format::Format::Zip, roundtrip_path("refused"), bad).ok(),
           "unknown codec refused");
    bad = az::format::CreateOptions{};
    bad.level = 42;
    expect(!az::format::FormatRegistry::instance().create_writer(az::format::Format::Zip, roundtrip_path("refused"), bad).ok(),
           "out-of-range level refused");
    bad = az::format::CreateOptions{};
    bad.volume_size = "10m";
    expect(!az::format::FormatRegistry::instance().create_writer(az::format::Format::Zip, roundtrip_path("refused"), bad).ok(),
           "volumes honestly refused (T1.13)");
    bad = az::format::CreateOptions{};
    bad.comment = std::string(70000, 'c');
    expect(!az::format::FormatRegistry::instance().create_writer(az::format::Format::Zip, roundtrip_path("refused"), bad).ok(),
           "an oversized comment is refused instead of truncated (FR-TOOL-07)");
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    try {
        test_reader_registered();
        test_cross_decode();
        test_honest_refusals();
        test_damaged_archive();
        test_probe_recognises_zip();
        test_writer_roundtrip();
        test_writer_refusals();
    } catch (const std::exception &e) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", e.what());
        ++g_failures;
    } catch (...) {
        std::fprintf(stderr, "FAIL: unexpected non-standard exception\n");
        ++g_failures;
    }

    if (g_failures == 0) {
        std::printf("utest_zip: all checks passed%s\n", g_reader_linked ? "" : " (zip skipped)");
    }
    return g_failures;
}
