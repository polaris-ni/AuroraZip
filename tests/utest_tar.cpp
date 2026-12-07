/// @file tests/utest_tar.cpp
/// @brief tar container reader/writer tests: cross-decode bsdtar- and python-tarfile-
///        produced fixtures, writer self-roundtrip, honest-refusal paths (TASK.md T1.5,
///        01 §9, FR-FMT-01/07).
///
/// The ustar/pax fixtures come from bsdtar (a different implementation), the GNU
/// fixture from python's tarfile module (the only local writer of 'L' carriers).
/// Writer outputs land in AZ_INTEROP_DIR for tools/check_tar_interop.py, which
/// decodes them with bsdtar and python tarfile in the reverse direction.

#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <string>
#include <vector>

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
bool g_reader_linked = false;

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

/// The corpus scripts' long path (>100 bytes: ustar cannot hold it) and the
/// non-ASCII member name, spelled in UTF-8 without CJK literals in source.
std::string long_path() {
    return "deep/segment-00/nested-branch-with-a-very-long-name-01/"
           "and-another-branch-with-more-path-segments-02/leaf-with-long-name-003.dat";
}
std::vector<uint8_t> long_bytes() { return repeat_text("payload under a path no ustar header can hold\n", 20); }
std::vector<uint8_t> utf8_bytes() {
    std::vector<uint8_t> out;
    out.reserve(200);
    for (int i = 0; i < 200; ++i) {
        out.push_back(static_cast<uint8_t>(48 + (i % 10)));
    }
    return out;
}
std::string utf8_name() {
    std::string name;
    for (uint8_t byte : {0xE4u, 0xB8u, 0xADu, 0xE6u, 0x96u, 0x87u, 0xE6u, 0xA1u, 0xA3u, 0xE6u, 0xA1u, 0x88u}) {
        name.push_back(static_cast<char>(byte));
    }
    return name + ".txt";
}

std::string corpus(const std::string &name) { return std::string{AZ_REPO_ROOT} + "/tests/corpus/" + name; }

auto open_path(const std::string &path) -> std::unique_ptr<az::format::IArchiveReader> {
    az::format::OpenOptions options;
    options.path = path;
    auto opened = az::format::FormatRegistry::instance().open_reader(az::format::Format::Tar, options);
    if (!opened.ok()) {
        std::fprintf(stderr, "  [diag] open %s failed: %s\n", path.c_str(), opened.error().message.c_str());
        return nullptr;
    }
    return std::move(opened.value());
}

struct Member {
    std::string path;
    az::format::EntryKind kind;
    std::vector<uint8_t> bytes;
    std::string link_target;
};

/// @brief Assert every expected member is listed and extracts byte-exactly.
void verify_members(az::format::IArchiveReader *reader, const std::vector<Member> &want, const char *what) {
    auto listed = reader->list();
    expect(static_cast<bool>(listed), "list() succeeds");
    if (!listed.ok()) {
        return;
    }
    expect(listed.value().size() == want.size(), "entry count matches the fixture");
    for (const auto &exp : want) {
        size_t idx = listed.value().size();
        for (size_t i = 0; i < listed.value().size(); ++i) {
            if (listed.value()[i].path == exp.path) {
                idx = i;
                break;
            }
        }
        if (idx == listed.value().size()) {
            std::fprintf(stderr, "FAIL: %s: %s absent from listing; listed:", what, exp.path.c_str());
            for (const auto &e : listed.value()) {
                std::fprintf(stderr, " [%s]", e.path.c_str());
            }
            std::fprintf(stderr, "\n");
            ++g_failures;
            continue;
        }
        const auto &entry = listed.value()[idx];
        expect(entry.kind == exp.kind, "entry kind matches");
        if (exp.kind == az::format::EntryKind::File) {
            expect(entry.size == static_cast<int64_t>(exp.bytes.size()), "declared size matches payload");
        }
        expect(entry.mtime == 1700000000, "mtime converts back to the pinned Unix second");
        auto sink = reader->open_entry(idx, nullptr);
        if (!sink.ok()) {
            std::fprintf(stderr, "FAIL: %s: open_entry(%s): %s\n", what, exp.path.c_str(), sink.error().message.c_str());
            ++g_failures;
            continue;
        }
        std::vector<uint8_t> out;
        auto drained = az::format::drain_to_vector(*sink.value(), out);
        expect(static_cast<bool>(drained), "entry extracts without error");
        expect(out == exp.bytes, "payload decodes byte-exact");
        if (exp.kind == az::format::EntryKind::Symlink) {
            expect(entry.link_target == exp.link_target, "symlink target survives");
        }
    }
}

void test_reader_registered() {
    az::format::FormatRegistry::instance().reset();
    az::format::register_builtin_containers();
    g_reader_linked = az::format::FormatRegistry::instance().has_reader(az::format::Format::Tar);
    if (!g_reader_linked) {
        std::printf("  tar container not linked in this build; skipping reader checks\n");
        return;
    }
    expect(az::format::FormatRegistry::instance().has_writer(az::format::Format::Tar), "tar writer registered");
    expect(!az::format::FormatRegistry::instance().has_writer(az::format::Format::Rar5), "RAR writer stays absent");
}

void test_cross_decode() {
    if (!g_reader_linked) {
        return;
    }
    const std::vector<Member> standard = {
        {"alpha.txt", az::format::EntryKind::File, alpha_bytes(), {}},
        {"beta.txt", az::format::EntryKind::File, beta_bytes(), {}},
        {"sub/gamma.dat", az::format::EntryKind::File, gamma_bytes(), {}},
        {"sub", az::format::EntryKind::Directory, {}, {}},
    };

    // ustar: classic headers from bsdtar.
    if (auto reader = open_path(corpus("tar_la_ustar_4files.tar")); reader != nullptr) {
        verify_members(reader.get(), standard, "ustar");
        auto meta = reader->meta();
        expect(static_cast<bool>(meta), "ustar meta available");
        if (meta.ok()) {
            expect(meta.value().format == az::format::Format::Tar, "meta names tar");
            expect(meta.value().entry_count == 4, "meta entry count");
        }
    } else {
        expect(false, "ustar fixture opens");
    }

    // pax: PAX 0 'x' carriers for the long path and the UTF-8 name.
    if (auto reader = open_path(corpus("tar_la_pax_6files.tar")); reader != nullptr) {
        std::vector<Member> pax = standard;
        pax.push_back({long_path(), az::format::EntryKind::File, long_bytes(), {}});
        pax.push_back({utf8_name(), az::format::EntryKind::File, utf8_bytes(), {}});
        verify_members(reader.get(), pax, "pax");
    } else {
        expect(false, "pax fixture opens");
    }

    // gnu: python tarfile writes the 'L' long-name carrier.
    if (auto reader = open_path(corpus("tar_la_gnu_4files.tar")); reader != nullptr) {
        std::vector<Member> gnu = standard;
        gnu.push_back({long_path(), az::format::EntryKind::File, long_bytes(), {}});
        verify_members(reader.get(), gnu, "gnu");
    } else {
        expect(false, "gnu fixture opens");
    }
}

void test_damaged_archive() {
    if (!g_reader_linked) {
        return;
    }
    // Half a header: the checksum cannot verify, the parser must refuse with an error.
    std::FILE *in = nullptr;
#if defined(_WIN32)
    fopen_s(&in, corpus("tar_la_ustar_4files.tar").c_str(), "rb");
#else
    in = std::fopen(corpus("tar_la_ustar_4files.tar").c_str(), "rb");
#endif
    if (in == nullptr) {
        return;
    }
    std::vector<uint8_t> blob(200);
    const size_t got = std::fread(blob.data(), 1, blob.size(), in);
    std::fclose(in);
    blob.resize(got);

    const std::string cut = std::string{AZ_INTEROP_DIR} + "/tar_truncated.tar";
    std::FILE *out = nullptr;
#if defined(_WIN32)
    fopen_s(&out, cut.c_str(), "wb");
#else
    out = std::fopen(cut.c_str(), "wb");
#endif
    if (out == nullptr) {
        return;
    }
    std::fwrite(blob.data(), 1, got, out);
    std::fclose(out);
    az::format::OpenOptions options;
    options.path = cut;
    auto opened = az::format::FormatRegistry::instance().open_reader(az::format::Format::Tar, options);
    expect(!opened.ok(), "truncated tar rejected with an error");
    std::remove(cut.c_str());
}

std::string roundtrip_path(const std::string &name) {
    const std::filesystem::path dir{AZ_INTEROP_DIR};
    std::filesystem::create_directories(dir);
    return (dir / (name + ".tar")).string();
}

void roundtrip(const std::string &name, bool solid, const std::vector<Member> &records) {
    az::format::CreateOptions options;
    options.codec = "store";
    options.solid = solid;
    auto created = az::format::FormatRegistry::instance().create_writer(az::format::Format::Tar, roundtrip_path(name), options);
    if (!created.ok()) {
        std::fprintf(stderr, "FAIL: create_writer(%s): %s\n", name.c_str(), created.error().message.c_str());
        ++g_failures;
        return;
    }
    for (const Member &record : records) {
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
    expect(static_cast<bool>(created.value()->finish()), "writer finish succeeds");
    created.value().reset();

    auto reader = open_path(roundtrip_path(name));
    if (reader == nullptr) {
        expect(false, "writer output reopens");
        return;
    }
    verify_members(reader.get(), records, name.c_str());
    // The archive stays in AZ_INTEROP_DIR for the external interop gate.
}

void test_writer_roundtrip() {
    if (!az::format::FormatRegistry::instance().has_writer(az::format::Format::Tar)) {
        return;
    }
    const std::vector<Member> standard = {
        {"alpha.txt", az::format::EntryKind::File, alpha_bytes(), {}},
        {"beta.txt", az::format::EntryKind::File, beta_bytes(), {}},
        {"sub", az::format::EntryKind::Directory, {}, {}},
        {"sub/gamma.dat", az::format::EntryKind::File, gamma_bytes(), {}},
    };
    roundtrip("tar_default", false, standard);
    roundtrip("tar_pax", true,
              {
                  {long_path(), az::format::EntryKind::File, long_bytes(), {}},
                  {utf8_name(), az::format::EntryKind::File, utf8_bytes(), {}},
              });
    // Symlink + empty file exercise the header-only kinds; bsdtar cannot extract
    // symlinks without Windows privileges, so the interop gate only reads these
    // through python tarfile.
    roundtrip("tar_specials", false,
              {
                  {"empty.txt", az::format::EntryKind::File, {}, {}},
                  {"link-to-alpha", az::format::EntryKind::Symlink, {}, "alpha.txt"},
              });
}

void test_writer_refusals() {
    if (!az::format::FormatRegistry::instance().has_writer(az::format::Format::Tar)) {
        return;
    }
    az::format::CreateOptions bad;
    bad.codec = "deflate";
    expect(!az::format::FormatRegistry::instance().create_writer(az::format::Format::Tar, roundtrip_path("refused"), bad).ok(),
           "tar compression refused: tar stores verbatim");
    bad = az::format::CreateOptions{};
    bad.level = 42;
    expect(!az::format::FormatRegistry::instance().create_writer(az::format::Format::Tar, roundtrip_path("refused"), bad).ok(),
           "out-of-range level refused");
    bad = az::format::CreateOptions{};
    bad.volume_size = "10m";
    expect(!az::format::FormatRegistry::instance().create_writer(az::format::Format::Tar, roundtrip_path("refused"), bad).ok(),
           "volumes honestly refused (T1.13)");
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    try {
        test_reader_registered();
        test_cross_decode();
        test_damaged_archive();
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
        std::printf("utest_tar: all checks passed%s\n", g_reader_linked ? "" : " (tar skipped)");
    }
    return g_failures;
}
