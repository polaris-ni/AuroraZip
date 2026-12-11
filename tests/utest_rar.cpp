/// @file tests/utest_rar.cpp
/// @brief RAR4/RAR5 reader adapter tests (TASK.md T1.7, FR-FMT-04).
///
/// Scope, stated honestly: the unRAR licence forbids the *creator*, so no RAR fixture can
/// be produced by this project and none ships in `tests/corpus/`. What is checked here is
/// everything that does not need a valid payload:
///  - the capability table stays structural (readers registered, no writer entry exists);
///  - probing routes both signatures to the right generation;
///  - the adapter's error mapping: a missing file, an empty file, a marker block with no
///    header, and a marker followed by garbage all surface as `format-corrupt` (or
///    `io-volume-missing` for the open failure) instead of a crash or a silent empty list.
///
/// A positive golden (RAR4 stored / RAR5 LZMA, CRC and UTF-8 name) needs a fixture produced
/// by the vendor tool; TASK.md T1.7 records that gap and the `check_rar` gate is deferred
/// with it. The adapter path itself is exercised end to end the first time a real archive is
/// opened through the CLI.

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <tuple>
#include <vector>

#include "az/format/archive.h"
#include "az/format/format.h"
#include "az/format/registry.h"

namespace {

using az::AzErrorCode;
using az::format::Format;
using az::format::FormatRegistry;
using az::format::OpenOptions;

int g_failures = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

void expect(bool condition, const std::string &what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

auto scratch_dir() -> std::filesystem::path {
    auto dir = std::filesystem::temp_directory_path() / "aurorazip_utest_rar";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

auto write_file(const std::string &name, const std::vector<std::uint8_t> &bytes) -> std::string {
    const auto path = scratch_dir() / name;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    out.close();
    return path.string();
}

auto open_bytes(const std::vector<std::uint8_t> &bytes, const std::string &name, Format format)
    -> az::Result<std::unique_ptr<az::format::IArchiveReader>> {
    OpenOptions options;
    options.path = write_file(name, bytes);
    return FormatRegistry::instance().open_reader(format, options);
}

/// @brief RAR markers, as specified: 7 bytes for RAR4, 8 for RAR5.
auto rar4_marker() -> std::vector<std::uint8_t> { return {'R', 'a', 'r', '!', 0x1A, 0x07, 0x00}; }
auto rar5_marker() -> std::vector<std::uint8_t> { return {'R', 'a', 'r', '!', 0x1A, 0x07, 0x01, 0x00}; }

}  // namespace

int main() {
    FormatRegistry::instance().reset();
    az::format::register_builtin_containers();

    const bool linked = FormatRegistry::instance().has_reader(Format::Rar4) &&
                        FormatRegistry::instance().has_reader(Format::Rar5);
    if (!linked) {
        std::printf("SKIP: unRAR backend not linked (AZ_WITH_UNRAR=OFF)\n");
        return 0;
    }

    // Structural gate: readers exist, writers can never exist (AGENTS.md rule 7).
    expect(FormatRegistry::instance().has_writer(Format::Rar4) == false, "RAR4 must have no writer entry");
    expect(FormatRegistry::instance().has_writer(Format::Rar5) == false, "RAR5 must have no writer entry");
    expect(az::format::can_create(Format::Rar4) == false, "can_create(Rar4) must stay false");
    expect(az::format::can_create(Format::Rar5) == false, "can_create(Rar5) must stay false");
    expect(az::format::caps_of(Format::Rar5).encrypts_names == false,
           "RAR reader must not claim header-encryption writing support");

    // Signature probe: both generations. (A 4-byte "Rar!" prefix also probes as RAR4 --
    // probe() is prefix-based by design, and the reader is what validates the rest.)
    expect(az::format::probe(rar4_marker(), "x.rar") == Format::Rar4, "RAR4 marker must probe as Rar4");
    expect(az::format::probe(rar5_marker(), "x.rar") == Format::Rar5, "RAR5 marker must probe as Rar5");

    // Missing file: refused, never a fabricated listing.
    {
        OpenOptions options;
        options.path = (scratch_dir() / "does-not-exist.rar").string();
        auto opened = FormatRegistry::instance().open_reader(Format::Rar5, options);
        expect(!opened, "opening a missing archive must fail");
        if (!opened) {
            const auto code = opened.error().code;
            expect(code == AzErrorCode::IoVolumeMissing || code == AzErrorCode::FormatCorrupt,
                   "missing archive must report io-volume-missing or format-corrupt");
        }
    }

    // Empty file.
    {
        auto opened = open_bytes({}, "empty.rar", Format::Rar5);
        expect(!opened, "opening an empty file must fail");
        if (!opened) {
            expect(opened.error().code == AzErrorCode::FormatCorrupt ||
                       opened.error().code == AzErrorCode::IoVolumeMissing,
                   "empty file must report a structural error");
        }
    }

    // Marker-only and marker+garbage: unRAR tolerates a marker with no header block and
    // reports an empty archive. Either outcome is acceptable -- what matters is that the
    // adapter never crashes and never invents entries.
    const auto expect_empty_or_error = [](const std::string &name, const std::vector<std::uint8_t> &bytes,
                                          Format format) {
        auto opened = open_bytes(bytes, name, format);
        if (!opened) {
            const auto code = opened.error().code;
            expect(code == AzErrorCode::FormatCorrupt || code == AzErrorCode::FormatUnsupported ||
                       code == AzErrorCode::IoVolumeMissing,
                   name + ": structural error expected");
            return;
        }
        auto listed = opened.value()->list();
        expect(static_cast<bool>(listed), name + ": list() must not fail after a successful open");
        if (listed) {
            expect(listed.value().empty(), name + ": degenerate input must not invent entries");
        }
    };

    expect_empty_or_error("marker4.rar", rar4_marker(), Format::Rar4);
    expect_empty_or_error("marker5.rar", rar5_marker(), Format::Rar5);
    for (std::size_t extra : {1u, 16u, 512u, 4096u}) {
        auto bytes = rar5_marker();
        bytes.resize(bytes.size() + extra, 0xA5);
        expect_empty_or_error("garbage" + std::to_string(extra) + ".rar", bytes, Format::Rar5);
    }

    // A RAR5 body opened through the RAR4 route: either unRAR rejects it or the walk finds
    // nothing; the adapter must not report entries it cannot prove.
    {
        auto bytes = rar5_marker();
        bytes.resize(bytes.size() + 64, 0x00);
        auto opened = open_bytes(bytes, "mismatch.rar", Format::Rar4);
        if (opened) {
            auto listed = opened.value()->list();
            expect(!listed || listed.value().empty(), "mismatched generation must not list entries");
        }
    }

    std::error_code ec;
    std::filesystem::remove_all(scratch_dir(), ec);

    if (g_failures != 0) {
        std::fprintf(stderr, "%d RAR assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_rar: OK (negative paths; positive golden pending a vendor fixture)\n");
    return 0;
}
