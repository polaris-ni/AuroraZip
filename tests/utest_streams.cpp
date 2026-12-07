/// @file tests/utest_streams.cpp
/// @brief Single-stream container tests: gz/bz2/xz/zst cross-decode from external
///        producers, writer self-roundtrip, honest-refusal paths (TASK.md T1.5,
///        FR-FMT-01/08).
///
/// Fixtures come from python stdlib (gzip/bzip2/liblzma) and bsdtar's libzstd --
/// independent implementations. Writer outputs land in AZ_INTEROP_DIR for
/// tools/check_streams_interop.py; the zst member there carries the ustar fixture's
/// bytes so bsdtar can decode the frame despite having no raw-zstd reader.

#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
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

int g_failures = 0;

void expect(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

std::vector<uint8_t> repeat_text(const std::string &unit, int times) {
    std::vector<uint8_t> out;
    out.reserve(unit.size() * static_cast<std::size_t>(times));
    for (int i = 0; i < times; ++i) {
        out.insert(out.end(), unit.begin(), unit.end());
    }
    return out;
}

std::vector<uint8_t> alpha_bytes() { return repeat_text("AuroraZip single-stream cross-check line. ", 400); }
std::vector<uint8_t> beta_bytes() { return repeat_text("beta payload 0123456789 ", 300); }
std::vector<uint8_t> gamma_bytes() {
    std::vector<uint8_t> out;
    out.reserve(2000);
    for (int i = 0; i < 2000; ++i) {
        out.push_back(static_cast<uint8_t>(65 + (i % 26)));
    }
    return out;
}

auto file_bytes(const std::string &path) -> std::vector<uint8_t> {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string corpus(const std::string &name) { return std::string{AZ_REPO_ROOT} + "/tests/corpus/" + name; }

/// @brief Open a single-stream archive and check the one member end to end.
void cross_decode(const char *format_label, az::format::Format format, const std::string &path,
                  const std::string &want_name, const std::vector<uint8_t> &want_bytes, bool want_size,
                  bool want_crc, bool want_mtime) {
    az::format::OpenOptions options;
    options.path = path;
    auto opened = az::format::FormatRegistry::instance().open_reader(format, options);
    if (!opened.ok()) {
        std::fprintf(stderr, "FAIL: open %s: %s\n", format_label, opened.error().message.c_str());
        ++g_failures;
        return;
    }
    auto listed = opened.value()->list();
    expect(static_cast<bool>(listed), "list() succeeds");
    if (!listed.ok()) {
        return;
    }
    expect(listed.value().size() == 1, "single-stream containers hold one member");
    const auto &entry = listed.value().front();
    expect(entry.path == want_name, "member name resolves from the container");
    if (want_size) {
        expect(entry.size == static_cast<int64_t>(want_bytes.size()), "declared size matches payload");
    } else {
        expect(entry.size == -1, "undeclared size reports honestly as -1");
    }
    if (want_mtime) {
        expect(entry.mtime == 1700000000, "gzip header mtime converts to the pinned Unix second");
    }
    auto sink = opened.value()->open_entry(0, nullptr);
    if (!sink.ok()) {
        std::fprintf(stderr, "FAIL: open_entry %s: %s\n", format_label, sink.error().message.c_str());
        ++g_failures;
        return;
    }
    std::vector<uint8_t> out;
    expect(static_cast<bool>(az::format::drain_to_vector(*sink.value(), out)), "member extracts without error");
    expect(out == want_bytes, "member decodes byte-exact");
    if (want_crc) {
        expect(entry.has_crc && entry.crc32 == az::codec::crc32(want_bytes.data(), want_bytes.size()),
               "stored CRC matches the payload");
    } else {
        expect(!entry.has_crc, "no CRC declared where the container has none");
    }
    auto meta = opened.value()->meta();
    expect(static_cast<bool>(meta), "meta() available");
    if (meta.ok()) {
        expect(meta.value().entry_count == 1, "meta entry count");
        expect(meta.value().packed_size == static_cast<int64_t>(file_bytes(path).size()),
               "meta packed size is the archive size");
    }
}

void test_reader_registered() {
    az::codec::register_builtins();
    az::codec::register_thirdparty();
    az::format::FormatRegistry::instance().reset();
    az::format::register_builtin_containers();
    expect(az::format::FormatRegistry::instance().has_reader(az::format::Format::Gzip), "gz reader registered");
    expect(az::format::FormatRegistry::instance().has_reader(az::format::Format::BZip2), "bz2 reader registered");
    expect(az::format::FormatRegistry::instance().has_reader(az::format::Format::Xz), "xz reader registered");
    expect(az::format::FormatRegistry::instance().has_reader(az::format::Format::Zstd), "zst reader registered");
    expect(az::format::FormatRegistry::instance().has_writer(az::format::Format::Gzip), "gz writer registered");
    expect(az::format::FormatRegistry::instance().has_writer(az::format::Format::BZip2), "bz2 writer registered");
    expect(az::format::FormatRegistry::instance().has_writer(az::format::Format::Xz), "xz writer registered");
    expect(az::format::FormatRegistry::instance().has_writer(az::format::Format::Zstd), "zst writer registered");
}

void test_cross_decode() {
    cross_decode("gz", az::format::Format::Gzip, corpus("streams_py_alpha.txt.gz"), "alpha.txt", alpha_bytes(),
                 true, true, true);
    // No FNAME field: the member name falls back to the archive stem ("x.gz" -> "x").
    cross_decode("bz2", az::format::Format::BZip2, corpus("streams_py_beta.txt.bz2"), "streams_py_beta.txt",
                 beta_bytes(), false, false, false);
    cross_decode("xz", az::format::Format::Xz, corpus("streams_py_gamma.dat.xz"), "streams_py_gamma.dat",
                 gamma_bytes(), false, false, false);
    // The bsdtar frame wraps a tar stream; the inner tar fixture is the byte-exact
    // expectation (both produced by the same bsdtar).
    cross_decode("zst", az::format::Format::Zstd, corpus("streams_la_delta.bin.zst"), "streams_la_delta.bin",
                 file_bytes(corpus("streams_la_delta_inner.tar")), false, false, false);
}

void test_probe_classifies_streams() {
    expect(az::format::probe({0x1F, 0x8B, 8, 0}, "x.gz") == az::format::Format::Gzip, "gz magic classifies");
    expect(az::format::probe({'B', 'Z', 'h', '9'}, "x.bz2") == az::format::Format::BZip2, "bz2 magic classifies");
    expect(az::format::probe({0xFD, 0x37, 0x7A, 0x58, 0x5A, 0x00}, "x.xz") == az::format::Format::Xz,
           "xz magic classifies");
    expect(az::format::probe({0x28, 0xB5, 0x2F, 0xFD}, "x.zst") == az::format::Format::Zstd, "zst magic classifies");
}

std::string roundtrip_path(const std::string &name) {
    const std::filesystem::path dir{AZ_INTEROP_DIR};
    std::filesystem::create_directories(dir);
    return (dir / name).string();
}

void roundtrip(const std::string &filename, az::format::Format format, const std::vector<uint8_t> &payload) {
    az::format::CreateOptions options;
    auto created = az::format::FormatRegistry::instance().create_writer(format, roundtrip_path(filename), options);
    if (!created.ok()) {
        std::fprintf(stderr, "FAIL: create_writer(%s): %s\n", filename.c_str(), created.error().message.c_str());
        ++g_failures;
        return;
    }
    az::format::EntryInfo info;
    info.path = "member.bin";
    info.kind = az::format::EntryKind::File;
    info.size = static_cast<int64_t>(payload.size());
    info.mtime = 1700000000;
    auto source = az::format::make_memory_reader(payload);
    expect(static_cast<bool>(created.value()->add(info, *source)), "writer add succeeds");
    expect(static_cast<bool>(created.value()->finish()), "writer finish succeeds");
    created.value().reset();

    az::format::OpenOptions open;
    open.path = roundtrip_path(filename);
    auto opened = az::format::FormatRegistry::instance().open_reader(format, open);
    if (!opened.ok()) {
        std::fprintf(stderr, "FAIL: reopen %s: %s\n", filename.c_str(), opened.error().message.c_str());
        ++g_failures;
        return;
    }
    auto sink = opened.value()->open_entry(0, nullptr);
    if (!sink.ok()) {
        std::fprintf(stderr, "FAIL: reopen extract %s: %s\n", filename.c_str(), sink.error().message.c_str());
        ++g_failures;
        return;
    }
    std::vector<uint8_t> out;
    expect(static_cast<bool>(az::format::drain_to_vector(*sink.value(), out)), "drain succeeds");
    expect(out == payload, "payload round-trips byte-exactly");
    // The archive stays in AZ_INTEROP_DIR for the external interop gate.
}

void test_writer_roundtrip() {
    roundtrip("member.txt.gz", az::format::Format::Gzip, alpha_bytes());
    roundtrip("member.txt.bz2", az::format::Format::BZip2, beta_bytes());
    roundtrip("member.txt.xz", az::format::Format::Xz, gamma_bytes());
    // A tar payload lets bsdtar verify the zst frame in the interop gate (it has no
    // raw-zstd reader but decodes compressed tar transparently).
    roundtrip("member.tar.zst", az::format::Format::Zstd, file_bytes(corpus("tar_la_ustar_4files.tar")));
}

void test_writer_refusals() {
    az::format::CreateOptions bad;
    bad.codec = "deflate";
    expect(!az::format::FormatRegistry::instance().create_writer(az::format::Format::Gzip, roundtrip_path("refused.gz"), bad)
                .ok(),
           "codec slug refused: the container is the algorithm");
    bad = az::format::CreateOptions{};
    bad.level = 42;
    expect(!az::format::FormatRegistry::instance().create_writer(az::format::Format::Xz, roundtrip_path("refused.xz"), bad)
                .ok(),
           "out-of-range level refused");
    bad = az::format::CreateOptions{};
    bad.volume_size = "10m";
    expect(!az::format::FormatRegistry::instance().create_writer(az::format::Format::Zstd, roundtrip_path("refused.zst"), bad)
                .ok(),
           "volumes honestly refused (T1.13)");
    bad = az::format::CreateOptions{};
    bad.comment = "note";
    expect(!az::format::FormatRegistry::instance().create_writer(az::format::Format::BZip2, roundtrip_path("refused.bz2"), bad)
                .ok(),
           "comments honestly refused (P2)");
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    try {
        test_reader_registered();
        test_cross_decode();
        test_probe_classifies_streams();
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
        std::printf("utest_streams: all checks passed\n");
    }
    return g_failures;
}
