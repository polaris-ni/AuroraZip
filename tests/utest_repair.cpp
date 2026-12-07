/// @file tests/utest_repair.cpp
/// @brief zip repair tests (TASK.md T1.15, FR-TOOL-04).
///
/// The cases pin the contract rather than the implementation:
///  - a lost EOCD/central directory is rebuilt by scanning local headers, and the repaired
///    archive verifies end to end;
///  - a damaged payload is left out and named in the report, while healthy neighbours make
///    it into the output (no silent hole, no overstatement);
///  - an intact archive is still rebuilt, and the report says the index was not rebuilt;
///  - refusing to overwrite, refusing a container without a repair path, and honouring a
///    cancel before anything is written;
///  - a streamed entry (data descriptor, sizes exactly where the index used to be) is
///    reported as unrecoverable instead of being guessed at.
///
/// The repaired archive and the truncated original are left in the interop directory so
/// `check_tools_interop` can read them with Python's zipfile.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/engine.h"
#include "az/format/archive.h"
#include "az/format/format.h"
#include "az/format/registry.h"
#include "az/io/archive.h"
#include "az/tools/integrity.h"
#include "az/tools/repair.h"

#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

namespace {

namespace fs = std::filesystem;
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

auto work_dir() -> fs::path {
    const fs::path root{AZ_INTEROP_DIR};
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    return root;
}

auto slurp(const fs::path &path) -> std::string {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

void spit(const fs::path &path, std::string_view bytes) {
#ifdef _WIN32
    std::FILE *file = nullptr;
    if (fopen_s(&file, path.string().c_str(), "wb") != 0) {
        return;
    }
#else
    std::FILE *file = std::fopen(path.string().c_str(), "wb");
#endif
    if (file == nullptr) {
        return;
    }
    std::fwrite(bytes.data(), 1, bytes.size(), file);
    std::fclose(file);
}

struct Spec {
    std::string name;
    EntryKind kind = EntryKind::File;
    std::string payload;
};

void build_archive(const fs::path &path, Format format, const std::vector<Spec> &specs, const std::string &codec) {
    az::format::CreateOptions options;
    options.codec = codec;
    auto created = az::format::FormatRegistry::instance().create_writer(format, path.string(), options);
    if (!created) {
        expect(false, "cannot create writer: " + created.error().message);
        return;
    }
    az::format::IArchiveWriter &writer = *created.value();
    for (const auto &spec : specs) {
        az::format::EntryInfo info;
        info.path = spec.name;
        info.kind = spec.kind;
        info.size = spec.kind == EntryKind::File ? static_cast<std::int64_t>(spec.payload.size()) : 0;
        auto source = az::format::make_memory_reader(std::vector<std::uint8_t>(spec.payload.begin(), spec.payload.end()));
        expect(static_cast<bool>(writer.add(info, *source)), "cannot add " + spec.name);
    }
    expect(static_cast<bool>(writer.finish()), "archive finish: " + path.string());
}

/// @brief Read every file entry of an archive back into a name -> payload map.
auto read_entries(const fs::path &path) -> std::map<std::string, std::string> {
    std::map<std::string, std::string> out;
    auto opened = az::io::open_archive(path.string());
    if (!opened) {
        expect(false, "cannot open " + path.string() + ": " + opened.error().message);
        return out;
    }
    auto listed = opened.value().reader->list();
    if (!listed) {
        expect(false, "cannot list " + path.string());
        return out;
    }
    for (std::size_t index = 0; index < listed.value().size(); ++index) {
        const auto &entry = listed.value()[index];
        if (entry.kind != EntryKind::File) {
            continue;
        }
        auto sink = opened.value().reader->open_entry(index, nullptr);
        if (!sink) {
            expect(false, "cannot open entry " + entry.path);
            continue;
        }
        std::vector<std::uint8_t> bytes;
        auto drained = az::format::drain_to_vector(*sink.value(), bytes);
        expect(static_cast<bool>(drained), "cannot drain entry " + entry.path);
        out[entry.path] = std::string(bytes.begin(), bytes.end());
    }
    return out;
}

/// @brief Truncate a zip exactly at the start of its central directory.
auto cut_index(const fs::path &path) -> bool {
    const std::string bytes = slurp(path);
    const std::string signature = "PK\x01\x02";
    const std::size_t at = bytes.rfind(signature);
    if (at == std::string::npos) {
        return false;
    }
    spit(path, std::string_view(bytes.data(), at));
    return true;
}

auto repair_of(const fs::path &archive, const fs::path &output, az::extract::Control *control = nullptr,
               az::EventStream *events = nullptr) -> az::Result<az::tools::RepairReport> {
    az::tools::RepairRequest request;
    request.archive = archive.string();
    request.output = output.string();
    request.codec = "deflate";
    request.control = control;
    request.events = events;
    request.task_id = 51;
    return az::tools::repair(request);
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

/// @brief A zip written the streaming way: sizes live in the descriptor, not the header.
void spit_streamed_zip(const fs::path &path, const std::string &name, const std::string &payload) {
    std::string bytes;
    write_u32(bytes, 0x04034B50U);  // local header
    write_u16(bytes, 20);
    write_u16(bytes, 0x0008U);      // bit 3: sizes in a trailing descriptor
    write_u16(bytes, 0);            // stored
    write_u16(bytes, 0);            // time
    write_u16(bytes, 0x0021U);      // 1980-01-01
    write_u32(bytes, 0);            // crc placeholder
    write_u32(bytes, 0);            // packed placeholder
    write_u32(bytes, 0);            // unpacked placeholder
    write_u16(bytes, static_cast<std::uint16_t>(name.size()));
    write_u16(bytes, 0);            // no extra
    bytes.append(name);
    bytes.append(payload);
    write_u32(bytes, 0x08074B50U);  // data descriptor
    write_u32(bytes, az::codec::crc32(reinterpret_cast<const std::uint8_t *>(payload.data()), payload.size()));
    write_u32(bytes, static_cast<std::uint32_t>(payload.size()));
    write_u32(bytes, static_cast<std::uint32_t>(payload.size()));
    spit(path, bytes);
}

void test_lost_index(const fs::path &dir) {
    const fs::path archive = dir / "truncated.zip";
    build_archive(archive, Format::Zip,
                  {Spec{.name = "keep-a.txt", .payload = "alpha payload"},
                   Spec{.name = "keep-b.txt", .payload = std::string(3000, 'b')}},
                  "deflate");
    expect(cut_index(archive), "the fixture has a central directory to cut");
    // Without the repair path the archive must still fail loudly.
    expect(!az::io::open_archive(archive.string()), "a cut zip cannot be opened by an ordinary reader");
    az::tools::TestRequest test_request;
    test_request.archive = archive.string();
    expect(!az::tools::test(test_request), "the integrity test cannot list a cut zip");

    const fs::path output = dir / "repaired.zip";
    auto report = repair_of(archive, output);
    expect(static_cast<bool>(report), "repair succeeds on a cut zip");
    if (report) {
        expect(report.value().index_rebuilt, "the report says the index came from a scan");
        expect(report.value().entries == 2, "both local headers are listed");
        expect(report.value().recovered == 2, "both entries are recovered");
        expect(report.value().failed == 0, "nothing is lost");
        expect(report.value().ok(), "the report is complete");
        expect(!report.value().output.empty(), "the output path is reported");
        expect(report.value().bytes == std::string{"alpha payload"}.size() + 3000, "verified bytes are counted");
    }
    expect(fs::exists(output), "the repaired archive exists");

    az::tools::TestRequest verify;
    verify.archive = output.string();
    auto verified = az::tools::test(verify);
    expect(static_cast<bool>(verified) && verified.value().ok(), "the repaired archive passes the integrity test");
    const auto entries = read_entries(output);
    expect(entries.size() == 2, "the repaired archive lists both entries");
    expect(entries.count("keep-a.txt") != 0 && entries.at("keep-a.txt") == "alpha payload", "content survives repair");
    expect(entries.count("keep-b.txt") != 0 && entries.at("keep-b.txt") == std::string(3000, 'b'),
           "the larger entry survives byte-exactly");
    // `truncated.zip` and `repaired.zip` stay in the interop directory for the Python gate.
}

void test_damaged_entry(const fs::path &dir) {
    const fs::path archive = dir / "damaged.zip";
    build_archive(archive, Format::Zip,
                  {Spec{.name = "first.txt", .payload = "healthy-one"},
                   Spec{.name = "broken.txt", .payload = "payload-to-break"},
                   Spec{.name = "last.txt", .payload = "healthy-two"}},
                  "store");
    std::string bytes = slurp(archive);
    const std::size_t at = bytes.find("payload-to-break");
    expect(at != std::string::npos, "the stored payload is visible");
    if (at != std::string::npos) {
        bytes[at] = 'X';
        spit(archive, bytes);
    }
    const fs::path output = dir / "damaged-repaired.zip";
    auto report = repair_of(archive, output);
    expect(static_cast<bool>(report), "repair runs on a damaged payload");
    if (report) {
        expect(!report.value().index_rebuilt, "the index was readable, so it was not rebuilt");
        expect(report.value().entries == 3, "all three entries are listed");
        expect(report.value().recovered == 2, "the healthy neighbours are recovered");
        expect(report.value().failed == 1, "the damaged entry is dropped");
        expect(!report.value().ok(), "a lossy repair is not reported as complete");
        if (report.value().failures.size() == 1) {
            expect(report.value().failures.front().entry == "broken.txt", "the failure names the entry");
            expect(report.value().failures.front().index == 1, "the failure carries the listing index");
            expect(report.value().failures.front().code == AzErrorCode::FormatCorrupt, "a bad CRC is format-corrupt");
        }
    }
    const auto entries = read_entries(output);
    expect(entries.size() == 2 && entries.count("broken.txt") == 0, "the damaged entry is not in the output");
    expect(entries.count("first.txt") != 0 && entries.count("last.txt") != 0, "the healthy entries are");
}

void test_intact_index(const fs::path &dir) {
    const fs::path archive = dir / "intact.zip";
    build_archive(archive, Format::Zip, {Spec{.name = "a.txt", .payload = std::string(2000, 'a')}}, "deflate");
    const fs::path output = dir / "intact-rebuilt.zip";
    auto report = repair_of(archive, output);
    expect(static_cast<bool>(report), "an intact archive still rebuilds");
    if (report) {
        expect(!report.value().index_rebuilt, "the report separates rebuild from recompress");
        expect(report.value().recovered == 1 && report.value().ok(), "the entry is recovered");
    }
    expect(read_entries(output).count("a.txt") != 0, "the rebuilt archive lists the entry");
}

void test_refusals(const fs::path &dir) {
    const fs::path archive = dir / "guard.zip";
    build_archive(archive, Format::Zip, {Spec{.name = "a.txt", .payload = "payload"}}, "store");
    const fs::path occupied = dir / "occupied.zip";
    spit(occupied, "do not touch");
    auto refusal = repair_of(archive, occupied);
    expect(!refusal && refusal.error().code == AzErrorCode::JobspecInvalid, "an existing output is refused");
    expect(slurp(occupied) == "do not touch", "the existing file is untouched");

    const fs::path seven = dir / "guard.7z";
    build_archive(seven, Format::SevenZip, {Spec{.name = "a.txt", .payload = "x"}}, "lzma2");
    auto unsupported = repair_of(seven, dir / "guard-7z.zip");
    expect(!unsupported && unsupported.error().code == AzErrorCode::FormatUnsupported,
           "a container without a repair path is refused");

    const fs::path missing = dir / "missing.zip";
    auto missing_report = repair_of(missing, dir / "missing-out.zip");
    expect(!missing_report, "a missing archive is an error");
}

void test_cancel(const fs::path &dir) {
    const fs::path archive = dir / "cancel.zip";
    build_archive(archive, Format::Zip, {Spec{.name = "a.txt", .payload = std::string(4000, 'c')}}, "store");
    az::extract::Control control;
    control.cancel();
    const fs::path output = dir / "cancel-repaired.zip";
    auto report = repair_of(archive, output, &control);
    expect(static_cast<bool>(report), "a cancelled repair returns a report");
    if (report) {
        expect(report.value().cancelled, "the report says it was cancelled");
        expect(!report.value().ok(), "a cancelled run is not complete");
        expect(report.value().output.empty(), "no output is claimed");
    }
    expect(!fs::exists(output), "nothing was written");
}

void test_truncated_payload(const fs::path &dir) {
    const fs::path archive = dir / "partial.zip";
    build_archive(archive, Format::Zip,
                  {Spec{.name = "whole.txt", .payload = std::string(1000, 'w')},
                   Spec{.name = "partial.txt", .payload = std::string(1000, 'p')}},
                  "store");
    std::string bytes = slurp(archive);
    const std::size_t at = bytes.rfind(std::string(1000, 'p'));
    expect(at != std::string::npos, "the second payload is visible");
    if (at != std::string::npos) {
        bytes.resize(at + 100);  // damper than the declared 1000 bytes, no trailer at all
        spit(archive, bytes);
    }
    const fs::path output = dir / "partial-repaired.zip";
    auto report = repair_of(archive, output);
    expect(static_cast<bool>(report), "a payload cut short still produces a report");
    if (report) {
        expect(report.value().index_rebuilt, "the listing came from the scan");
        expect(report.value().entries == 2, "both headers are listed");
        expect(report.value().recovered == 1, "only the whole entry is recovered");
        expect(report.value().failed == 1, "the short entry is reported");
        if (report.value().failures.size() == 1) {
            expect(report.value().failures.front().entry == "partial.txt", "the short entry is named");
        }
    }
    const auto entries = read_entries(output);
    expect(entries.size() == 1 && entries.count("whole.txt") != 0, "only the verified entry is in the output");
}

void test_streamed_entry(const fs::path &dir) {
    const fs::path archive = dir / "streamed.zip";
    spit_streamed_zip(archive, "streamed.txt", "descriptor-payload");
    const fs::path output = dir / "streamed-repaired.zip";
    auto report = repair_of(archive, output);
    expect(static_cast<bool>(report), "a streamed entry still produces a report");
    if (report) {
        expect(report.value().index_rebuilt, "the scan rebuilt what it could");
        expect(report.value().entries == 1, "the header is listed");
        expect(report.value().recovered == 0, "the payload cannot be bounded, so it is not recovered");
        expect(report.value().failed == 1, "the entry is reported as unrecoverable");
        if (report.value().failures.size() == 1) {
            expect(report.value().failures.front().entry == "streamed.txt", "the entry is named");
            expect(report.value().failures.front().code == AzErrorCode::FormatCorrupt, "unknown sizes are corrupt");
        }
    }
    expect(fs::exists(output), "an empty but valid archive is still written");
}

}  // namespace

int main() {
    az::engine_init();
    try {
        const fs::path dir = work_dir();
        test_lost_index(dir);
        test_damaged_entry(dir);
        test_intact_index(dir);
        test_refusals(dir);
        test_cancel(dir);
        test_truncated_payload(dir);
        test_streamed_entry(dir);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d repair assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_repair: all assertions passed\n");
    return 0;
}
