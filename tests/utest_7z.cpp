/// @file tests/utest_7z.cpp
/// @brief 7z container reader tests: cross-decode a libarchive-produced archive plus
///        the honest-refusal paths (TASK.md T1.3, 01 §2/§9, FR-FMT-01).
///
/// The fixture tests/corpus/sevenz_la_4files.7z is written by bsdtar/libarchive --
/// a different implementation from the 7z SDK we link. Reading it byte-exactly is the
/// external half of the golden contract, so this file is the FR-FMT-01 evidence for the
/// reader as it stands. Our own writer lands later; when it does, the reverse direction
/// (our archive -> foreign tool) joins as a CI step (TASK.md T8.2).
///
/// Skips cleanly when the SDK container sources are not linked (AZ_HAVE_7Z_CONTAINER
/// off), mirroring utest_lzma.cpp.

#include <cstdint>
#include <cstdio>
#include <exception>
#include <string>
#include <vector>

#include "az/codec/codec.h"
#include "az/format/archive.h"
#include "az/format/registry.h"

#ifndef AZ_REPO_ROOT
#define AZ_REPO_ROOT "."
#endif

namespace {

int g_failures = 0;
bool g_reader_linked = false;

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
    // The structural RAR ban must survive real registration: no writer for 7z either
    // until the write path lands, and never for RAR.
    expect(!az::format::FormatRegistry::instance().has_writer(az::format::Format::SevenZip),
           "7z writer absent until T1.3 write path lands");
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
#if defined(_WIN32)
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
    const std::vector<Expect> want = {{"alpha.txt", alpha_bytes()},
                                      {"beta.txt", beta_bytes()},
                                      {"sub/gamma.dat", gamma_bytes()}};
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
        expect(entries[idx].size == static_cast<int64_t>(exp.bytes.size()), "declared size matches payload");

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
        reader->open_entry(0, reinterpret_cast<const az::SecureBuffer *>(1));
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
#if defined(_WIN32)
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
#if defined(_WIN32)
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
