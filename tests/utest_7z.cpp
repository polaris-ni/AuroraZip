/// @file tests/utest_7z.cpp
/// @brief 7z container reader/writer tests: cross-decode a libarchive-produced archive,
///        writer self-roundtrip, and the honest-refusal paths (TASK.md T1.3, 01 §2/§9,
///        FR-FMT-01).
///
/// The fixture tests/corpus/sevenz_la_4files.7z is written by bsdtar/libarchive --
/// a different implementation from the 7z SDK we link. Reading it byte-exactly proves
/// one golden direction; writer outputs are placed in AZ_INTEROP_DIR for
/// tools/check_7z_libarchive.py to decode with libarchive, proving the reverse one.
///
/// Skips cleanly when the SDK container sources are not linked (AZ_HAVE_7Z_CONTAINER
/// off), mirroring utest_lzma.cpp.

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

namespace {

int g_failures = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 断言计数按本测试框架惯例集中一处
bool g_reader_linked = false;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 注册探测结果供后续用例共用

void expect(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

/// @brief Payload generators, byte-identical to tools/make_7z_corpus.py.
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

std::string corpus_path() { return std::string{AZ_REPO_ROOT} + "/tests/corpus/sevenz_la_4files.7z"; }

/// @brief Open the fixture through the registry, the only supported entry point (I-2).
auto open_fixture() -> std::unique_ptr<az::format::IArchiveReader> {
    az::format::OpenOptions options;
    options.path = corpus_path();
    auto opened = az::format::FormatRegistry::instance().open_reader(az::format::Format::SevenZip, options);
    if (!opened.ok()) {
        std::fprintf(stderr, "  [diag] open failed: %s\n", opened.error().message.c_str());
        return nullptr;
    }
    return std::move(opened.value());
}

void test_reader_registered() {
    az::format::FormatRegistry::instance().reset();
    az::format::register_builtin_containers();
    g_reader_linked = az::format::FormatRegistry::instance().has_reader(az::format::Format::SevenZip);
    if (!g_reader_linked) {
        std::printf("  7z container not linked in this build; skipping reader checks\n");
        return;
    }
    // The structural RAR ban must survive real registration: 7z now has a writer,
    // RAR never will (caps gate in the registry, AGENTS.md rule 7).
    expect(az::format::FormatRegistry::instance().has_writer(az::format::Format::SevenZip),
           "7z writer registered with the SDK linked");
    expect(!az::format::FormatRegistry::instance().has_writer(az::format::Format::Rar5), "RAR writer stays absent");
    // Leave the reader registered: the remaining checks go through the registry,
    // which is the only public entry point (I-2). Resetting here would make them
    // fail for a reason unrelated to the decoder.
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
        std::fprintf(stderr, "FAIL: fixture missing: %s (run tools/make_7z_corpus.py)\n", corpus_path().c_str());
        ++g_failures;
        return;
    }
    std::fclose(probe);

    auto reader = open_fixture();
    expect(reader != nullptr, "libarchive-written 7z opens through our reader");
    if (reader == nullptr) {
        return;
    }

    auto listed = reader->list();
    expect(static_cast<bool>(listed), "list() succeeds");
    if (!listed.ok()) {
        return;
    }
    const std::vector<az::format::EntryInfo> &entries = listed.value();
    expect(entries.size() == 4, "four members (3 files + 1 directory)");

    // Locate each member by name: ordering is the producer's choice, not ours to assume.
    int files = 0;
    int dirs = 0;
    for (const auto &info : entries) {
        if (info.kind == az::format::EntryKind::Directory) {
            ++dirs;
            // 7z stores directory names without a trailing '/' and carries the type
            // in the attribute bit; bsdtar -tf adds the slash when it prints. The
            // reader reports the container name verbatim (EntryInfo.kind tells the
            // consumer it is a directory), so assert the stored form here.
            expect(info.path == "sub", "directory entry name");
            continue;
        }
        ++files;
        expect(info.kind == az::format::EntryKind::File, "file entries typed as files");
        // Path separator contract: '/' always, never backslash (01 §7).
        expect(info.path.find('\\') == std::string::npos, "entry names use forward slashes");
    }
    expect(files == 3 && dirs == 1, "file/directory counts");

    // Extract every member and compare against the bytes the fixture script wrote.
    struct Expect {
        const char *path;
        std::vector<uint8_t> bytes;
    };
    const std::vector<Expect> want = {{.path="alpha.txt", .bytes=alpha_bytes()},
                                      {.path="beta.txt", .bytes=beta_bytes()},
                                      {.path="sub/gamma.dat", .bytes=gamma_bytes()}};
    for (const auto &exp : want) {
        size_t idx = entries.size();
        for (size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].path == exp.path) {
                idx = i;
                break;
            }
        }
        if (idx == entries.size()) {
            std::fprintf(stderr, "FAIL: %s absent from listing\n", exp.path);
            ++g_failures;
            continue;
        }
        expect(std::cmp_equal(entries[idx].size ,exp.bytes.size()), "declared size matches payload");

        auto sink = reader->open_entry(idx, nullptr);
        if (!sink.ok()) {
            std::fprintf(stderr, "FAIL: open_entry(%s)\n", exp.path);
            ++g_failures;
            continue;
        }
        std::vector<uint8_t> out;
        auto drained = az::format::drain_to_vector(*sink.value(), out);
        expect(static_cast<bool>(drained), "entry extracts without error");
        expect(out == exp.bytes, "libarchive-encoded payload decodes byte-exact through the 7z SDK");

        // Where the archive stores a CRC, ours must agree with the extracted bytes.
        if (entries[idx].has_crc) {
            const uint32_t ours = az::codec::crc32(exp.bytes.data(), exp.bytes.size());
            expect(ours == entries[idx].crc32, "stored CRC agrees with the payload we decoded");
        }
    }

    auto meta = reader->meta();
    expect(static_cast<bool>(meta), "meta() available");
    if (meta.ok()) {
        expect(meta.value().format == az::format::Format::SevenZip, "meta names the container");
        expect(meta.value().entry_count == 4, "meta entry count");
        const int64_t total = static_cast<int64_t>(alpha_bytes().size() + beta_bytes().size() + gamma_bytes().size());
        expect(meta.value().total_size == total, "meta total size is the payload sum");
        expect(!meta.value().encrypted_names, "plaintext header read back unencrypted");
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

    // Out-of-range index is a usage error, not a crash.
    expect(!reader->open_entry(listed.value().size() + 5, nullptr).ok(), "index out of range rejected");

    // Handing a password to a container whose linked decoder has no AES path must be
    // refused with the dedicated code rather than silently ignored (05 §1/§4). The
    // reference is only tested for nullness on this path -- the reader returns before
    // touching it -- so a sentinel pointer is safe here.
    az::Result<std::unique_ptr<az::format::DecompressSink>> with_password =
        reader->open_entry(0, reinterpret_cast<const az::SecureBuffer *>(1));  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): 哨兵指针仅测非空
    expect(!with_password.ok() && with_password.error().code == az::AzErrorCode::CryptoHeadEncrypted,
           "password request reports the pending T2.1 capability");
    expect(!with_password.error().suggestion.empty(), "refusal carries a repair hint");
}

void test_damaged_archive() {
    if (!g_reader_linked) {
        return;
    }
    // Truncate the real fixture mid-header: the parser must return an error code, never
    // crash or hang -- the fuzz baseline requires exactly this (01 §9, ARCH §5).
    std::FILE *in = nullptr;
#ifdef _WIN32
    fopen_s(&in, corpus_path().c_str(), "rb");
#else
    in = std::fopen(corpus_path().c_str(), "rb");
#endif
    if (in == nullptr) {
        return;  // fixture absence already recorded elsewhere
    }
    std::vector<uint8_t> blob(4096);
    const size_t got = std::fread(blob.data(), 1, blob.size(), in);
    std::fclose(in);
    blob.resize(got);

    const std::string cut = std::string{AZ_REPO_ROOT} + "/build_utest_7z_truncated.7z";
    std::FILE *out = nullptr;
#ifdef _WIN32
    fopen_s(&out, cut.c_str(), "wb");
#else
    out = std::fopen(cut.c_str(), "wb");
#endif
    if (out == nullptr) {
        return;
    }
    const size_t keep = got > 12 ? 12 : got / 2;  // header signature only
    std::fwrite(blob.data(), 1, keep, out);
    std::fclose(out);

    az::format::OpenOptions options;
    options.path = cut;
    auto opened = az::format::FormatRegistry::instance().open_reader(az::format::Format::SevenZip, options);
    expect(!opened.ok(), "truncated header rejected with an error");
    if (!opened.ok()) {
        expect(opened.error().code == az::AzErrorCode::FormatCorrupt ||
                   opened.error().code == az::AzErrorCode::FormatCorruptPartial ||
                   opened.error().code == az::AzErrorCode::FormatUnsupported,
               "damage maps onto a format-corrupt/unsupported code");
    }
    std::remove(cut.c_str());
}

void test_probe_recognises_7z() {
    // The reader is reachable only because probe() classifies the signature; assert the
    // chain end to end rather than trusting the enum in isolation.
    std::vector<uint8_t> header{0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C, 0x00, 0x04};
    expect(az::format::probe(header, "whatever") == az::format::Format::SevenZip, "7z magic classifies");
}

#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

/// @brief Deterministic names let the external libarchive gate pick up these exact
///        archives after this test finishes (01 §9 cross-decode in both directions).
std::string roundtrip_path(const std::string &name) {
    const std::filesystem::path dir{AZ_INTEROP_DIR};
    std::filesystem::create_directories(dir);
    return (dir / (name + ".7z")).string();
}

struct Record {
    const char *path;
    az::format::EntryKind kind;
    std::vector<uint8_t> bytes;
};

/// @brief Write a small archive through the registry, then read it back through the
///        registry and compare every entry byte-exactly (01 §9).
void roundtrip(const char *codec, bool solid, const std::vector<Record> &records, const char *what) {
    const std::string path = roundtrip_path(std::string{what} + (solid ? "_solid" : "_plain"));
    az::format::CreateOptions options;
    options.codec = codec;
    options.solid = solid;
    auto created = az::format::FormatRegistry::instance().create_writer(az::format::Format::SevenZip, path, options);
    if (!created.ok()) {
        std::fprintf(stderr, "FAIL: create_writer(%s): %s\n", what, created.error().message.c_str());
        ++g_failures;
        return;
    }
    for (const Record &record : records) {
        az::format::EntryInfo info;
        info.path = record.path;
        info.kind = record.kind;
        info.size = static_cast<int64_t>(record.bytes.size());
        info.mtime = 1700000000;
        auto source = az::format::make_memory_reader(record.bytes);
        auto added = created.value()->add(info, *source);
        expect(static_cast<bool>(added), "writer add succeeds");
    }
    auto finished = created.value()->finish();
    expect(static_cast<bool>(finished), "writer finish succeeds");
    created.value().reset();

    az::format::OpenOptions open;
    open.path = path;
    auto opened = az::format::FormatRegistry::instance().open_reader(az::format::Format::SevenZip, open);
    if (!opened.ok()) {
        std::fprintf(stderr, "FAIL: reopen %s: %s\n", what, opened.error().message.c_str());
        ++g_failures;
        return;
    }
    auto listed = opened.value()->list();
    if (!listed.ok()) {
        std::fprintf(stderr, "FAIL: list %s: %s\n", what, listed.error().message.c_str());
        ++g_failures;
        return;
    }
    expect(listed.value().size() == records.size(), "entry count survives write/read");
    for (size_t i = 0; i < records.size() && i < listed.value().size(); ++i) {
        const auto &entry = listed.value()[i];
        expect(entry.path == records[i].path, "entry name survives write/read");
        expect(entry.kind == records[i].kind, "entry kind survives write/read");
        expect(std::cmp_equal(entry.size ,records[i].bytes.size()), "entry size survives write/read");
        // Empty files travel through the empty-stream bitmaps and carry no substream CRC.
        if (records[i].kind == az::format::EntryKind::File && !records[i].bytes.empty()) {
            expect(entry.has_crc && entry.crc32 == az::codec::crc32(records[i].bytes.data(), records[i].bytes.size()),
                   "entry CRC survives write/read");
        }
        expect(entry.mtime == 1700000000, "entry mtime survives write/read");
        if (records[i].kind == az::format::EntryKind::Directory) {
            continue;
        }
        auto sink = opened.value()->open_entry(i, nullptr);
        if (!sink.ok()) {
            std::fprintf(stderr, "FAIL: open_entry %s (%s): %s\n", records[i].path, what,
                         sink.error().message.c_str());
            ++g_failures;
            continue;
        }
        std::vector<uint8_t> out;
        auto drained = az::format::drain_to_vector(*sink.value(), out);
        expect(static_cast<bool>(drained), "drain succeeds");
        expect(out == records[i].bytes, "payload round-trips byte-exactly");
    }
    // The archive stays in AZ_INTEROP_DIR: check_7z_libarchive.py decodes it with
    // libarchive as the reverse half of the golden contract.
}

void test_writer_roundtrip() {
    if (!az::format::FormatRegistry::instance().has_writer(az::format::Format::SevenZip)) {
        return;
    }
    const std::vector<Record> records = {
        {.path="alpha.txt", .kind=az::format::EntryKind::File, .bytes=alpha_bytes()},
        {.path="beta.txt", .kind=az::format::EntryKind::File, .bytes=beta_bytes()},
        {.path="sub", .kind=az::format::EntryKind::Directory, .bytes={}},
        {.path="sub/gamma.dat", .kind=az::format::EntryKind::File, .bytes=gamma_bytes()},
    };
    // Every codec, both solid modes. BCJ2 on ASCII data still exercises the four
    // substream layout and the coder-bond parsing path.
    for (const char *codec : {"copy", "lzma", "lzma2", "ppmd", "bcj2"}) {
        for (const bool solid : {false, true}) {
            roundtrip(codec, solid, records, codec);
        }
    }
    // Empty files occupy the empty-stream/empty-file bitmaps, not a coder folder.
    const std::vector<Record> with_empty = {
        {.path="empty.txt", .kind=az::format::EntryKind::File, .bytes={}},
        {.path="data.txt", .kind=az::format::EntryKind::File, .bytes=beta_bytes()},
    };
    roundtrip("lzma2", true, with_empty, "empty-file");
}

void test_chunked_lzma2() {
    if (!az::format::FormatRegistry::instance().has_writer(az::format::Format::SevenZip)) {
        return;
    }
    // ~10.9 MiB of steady text: with the 2 MiB LZMA2 chunk cap this yields six
    // self-contained chunks (01 §3.1, second parallelism level). The pipeline
    // compresses them concurrently; the reader must see one ordinary LZMA2 folder.
    const std::vector<uint8_t> big = repeat_text("AuroraZip chunked-LZMA2 cross-check line. ", 265000);
    const std::string path = roundtrip_path("lzma2_chunked");
    az::format::CreateOptions options;
    options.codec = "lzma2";
    options.solid = false;
    options.threads = 4;
    auto created =
        az::format::FormatRegistry::instance().create_writer(az::format::Format::SevenZip, path, options);
    if (!created.ok()) {
        std::fprintf(stderr, "FAIL: create_writer(lzma2_chunked): %s\n", created.error().message.c_str());
        ++g_failures;
        return;
    }
    az::format::EntryInfo info;
    info.path = "big.bin";
    info.kind = az::format::EntryKind::File;
    info.size = static_cast<int64_t>(big.size());
    info.mtime = 1700000000;
    auto source = az::format::make_memory_reader(big);
    expect(static_cast<bool>(created.value()->add(info, *source)), "chunked payload add succeeds");
    expect(static_cast<bool>(created.value()->finish()), "chunked archive finish succeeds");
    created.value().reset();

    az::format::OpenOptions open;
    open.path = path;
    auto opened = az::format::FormatRegistry::instance().open_reader(az::format::Format::SevenZip, open);
    expect(static_cast<bool>(opened), "chunked archive reopens");
    if (opened.ok()) {
        auto sink = opened.value()->open_entry(0, nullptr);
        if (!sink.ok()) {
            std::fprintf(stderr, "FAIL: chunked open_entry: %s\n", sink.error().message.c_str());
        }
        expect(static_cast<bool>(sink), "chunked entry opens");
        if (sink.ok()) {
            std::vector<uint8_t> out;
            auto drained = az::format::drain_to_vector(*sink.value(), out);
            expect(static_cast<bool>(drained), "chunked drain succeeds");
            expect(out == big, "LZMA2 chunked stream decodes byte-exactly through the SDK reader");
        }
    }

    // Sidecar CRC for the external gate: check_7z_libarchive.py counts the LZMA2
    // chunks inside the packed stream and compares the extracted payload CRC.
    std::FILE *sidecar = nullptr;
#ifdef _WIN32
    fopen_s(&sidecar, (path + ".crc32").c_str(), "wb");
#else
    sidecar = std::fopen((path + ".crc32").c_str(), "wb");
#endif
    if (sidecar != nullptr) {
        std::fprintf(sidecar, "%u %zu\n", az::codec::crc32(big.data(), big.size()), big.size());
        std::fclose(sidecar);
    }
}

void test_writer_refusals() {
    if (!az::format::FormatRegistry::instance().has_writer(az::format::Format::SevenZip)) {
        return;
    }
    az::format::CreateOptions bad;
    bad.codec = "rot13";
    expect(!az::format::FormatRegistry::instance()
                .create_writer(az::format::Format::SevenZip, roundtrip_path("refused"), bad)
                .ok(),
           "unknown codec refused");
    bad = az::format::CreateOptions{};
    bad.level = 42;
    expect(!az::format::FormatRegistry::instance()
                .create_writer(az::format::Format::SevenZip, roundtrip_path("refused"), bad)
                .ok(),
           "out-of-range level refused");
    bad = az::format::CreateOptions{};
    bad.volume_size = "10m";
    expect(!az::format::FormatRegistry::instance()
                .create_writer(az::format::Format::SevenZip, roundtrip_path("refused"), bad)
                .ok(),
           "volumes honestly refused (T1.13)");
    bad = az::format::CreateOptions{};
    bad.dict_size = 1000;  // below the FR-CMP-02 floor
    expect(!az::format::FormatRegistry::instance()
                .create_writer(az::format::Format::SevenZip, roundtrip_path("refused"), bad)
                .ok(),
           "sub-64-KiB dictionary refused");
    bad = az::format::CreateOptions{};
    bad.dict_size = 2048ULL * 1024ULL * 1024ULL;  // above the 1 GiB ceiling
    expect(!az::format::FormatRegistry::instance()
                .create_writer(az::format::Format::SevenZip, roundtrip_path("refused"), bad)
                .ok(),
           "over-1-GiB dictionary refused");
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
        test_probe_recognises_7z();
        test_writer_roundtrip();
        test_chunked_lzma2();
        test_writer_refusals();
    } catch (const std::exception &e) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", e.what());
        ++g_failures;
    } catch (...) {
        std::fprintf(stderr, "FAIL: unexpected non-standard exception\n");
        ++g_failures;
    }

    if (g_failures == 0) {
        std::printf("utest_7z: all checks passed%s\n", g_reader_linked ? "" : " (7z skipped)");
    }
    return g_failures;
}
