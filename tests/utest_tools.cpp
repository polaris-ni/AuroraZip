/// @file tests/utest_tools.cpp
/// @brief Tool-layer tests: integrity test, archive info and comments (TASK.md T1.15).
///
/// Three things are being pinned here:
///  - `-t` decodes every payload and localises damage to an entry index, with a broken
///    payload failing alone (best-effort) and a truncated container failing as a whole;
///  - `-i` reports the same facts the property panel needs, without decoding payloads;
///  - the zip comment round-trips through the product writer, through an in-place patch,
///    and is refused for containers that have no such field.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/engine.h"
#include "az/format/archive.h"
#include "az/format/format.h"
#include "az/format/registry.h"
#include "az/tools/info.h"
#include "az/tools/integrity.h"
#include "az/tools/sfx.h"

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
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::FILE *file = std::fopen(path.string().c_str(), "wb");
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

auto file_spec(std::string name, std::string payload) -> Spec {
    Spec spec;
    spec.name = std::move(name);
    spec.payload = std::move(payload);
    return spec;
}

auto dir_spec(std::string name) -> Spec {
    Spec spec;
    spec.name = std::move(name);
    spec.kind = EntryKind::Directory;
    return spec;
}

void build_archive(const fs::path &path, Format format, const std::vector<Spec> &specs, const std::string &codec,
                   const std::string &comment = {}) {
    az::format::CreateOptions options;
    options.codec = codec;
    options.comment = comment;
    auto created = az::format::FormatRegistry::instance().create_writer(format, path.string(), options);
    if (!created) {
        expect(false, "cannot create writer for " + path.string() + ": " + created.error().message);
        return;
    }
    az::format::IArchiveWriter &writer = *created.value();
    for (const auto &spec : specs) {
        az::format::EntryInfo info;
        info.path = spec.name;
        info.kind = spec.kind;
        info.size = spec.kind == EntryKind::File ? static_cast<std::int64_t>(spec.payload.size()) : 0;
        auto source = az::format::make_memory_reader(std::vector<std::uint8_t>(spec.payload.begin(), spec.payload.end()));
        auto added = writer.add(info, *source);
        expect(static_cast<bool>(added), "cannot add " + spec.name);
    }
    expect(static_cast<bool>(writer.finish()), "archive finish: " + path.string());
}

auto test_of(const fs::path &archive, az::extract::Control *control = nullptr) -> az::Result<az::tools::TestReport> {
    az::tools::TestRequest request;
    request.archive = archive.string();
    request.control = control;
    request.task_id = 31;
    return az::tools::test(request);
}

void test_integrity_clean(const fs::path &dir) {
    const fs::path zip = dir / "clean.zip";
    build_archive(zip, Format::Zip,
                  {file_spec("a.txt", "alpha"), dir_spec("sub"), file_spec("sub/b.bin", std::string(5000, 'x')),
                   file_spec("empty.txt", "")},
                  "deflate");
    auto report = test_of(zip);
    expect(static_cast<bool>(report), "clean zip verifies");
    if (report) {
        expect(report.value().ok(), "clean zip has no failures");
        expect(report.value().entries == 4, "the listing count is reported");
        expect(report.value().checked == 3, "every file payload is decoded; directories carry none");
        expect(report.value().unchecksummed == 0, "zip entries all carry a checksum");
        expect(report.value().bytes == 5 + 5000, "decoded bytes are counted (empty file contributes none)");
        expect(report.value().format == Format::Zip, "the container is reported");
    }

    const fs::path seven = dir / "clean.7z";
    build_archive(seven, Format::SevenZip, {file_spec("one.txt", "1"), file_spec("two.txt", "22")}, "lzma2");
    auto seven_report = test_of(seven);
    expect(static_cast<bool>(seven_report) && seven_report.value().ok(), "clean 7z verifies");
    if (seven_report) {
        expect(seven_report.value().checked == 2, "both 7z entries are decoded");
    }

    const fs::path tar = dir / "clean.tar";
    build_archive(tar, Format::Tar, {file_spec("t.txt", "tar-payload")}, "");
    auto tar_report = test_of(tar);
    expect(static_cast<bool>(tar_report) && tar_report.value().ok(), "clean tar verifies");
    if (tar_report) {
        expect(tar_report.value().checked == 1, "the tar payload is decoded");
    }
}

void test_integrity_damaged(const fs::path &dir) {
    const fs::path archive = dir / "damaged.zip";
    // Store, so the payload bytes are searchable in the file and can be flipped in place.
    build_archive(archive, Format::Zip,
                  {file_spec("first.txt", "healthy-one"), file_spec("broken.txt", "payload-to-break"),
                   file_spec("last.txt", "healthy-two")},
                  "store");
    std::string bytes = slurp(archive);
    const std::size_t at = bytes.find("payload-to-break");
    expect(at != std::string::npos, "the payload is visible in a stored zip");
    if (at != std::string::npos) {
        bytes[at] = 'X';
        spit(archive, bytes);
    }
    auto report = test_of(archive);
    expect(static_cast<bool>(report), "a damaged zip still produces a report");
    if (report) {
        expect(!report.value().ok(), "the damaged entry is reported");
        expect(report.value().failures.size() == 1, "only the broken entry fails");
        if (!report.value().failures.empty()) {
            expect(report.value().failures.front().entry == "broken.txt", "the failure names the entry");
            expect(report.value().failures.front().index == 1, "the failure carries the listing index");
            expect(report.value().failures.front().code == AzErrorCode::FormatCorrupt,
                   "a bad CRC is format-corrupt");
        }
        expect(report.value().checked == 2, "the healthy entries still verify");
    }
    // A truncated container cannot even be listed: that is an archive-level error, not a
    // per-entry failure, and the distinction is what the CLI exit code rides on.
    const fs::path truncated = dir / "truncated.zip";
    build_archive(truncated, Format::Zip, {file_spec("only.txt", "data")}, "store");
    std::string cut = slurp(truncated);
    cut.resize(cut.size() / 2);
    spit(truncated, cut);
    auto broken = test_of(truncated);
    expect(!broken, "a truncated zip fails as a whole");
}

void test_integrity_cancel(const fs::path &dir) {
    const fs::path archive = dir / "cancel.zip";
    build_archive(archive, Format::Zip, {file_spec("a.bin", std::string(20000, 'q'))}, "store");
    az::extract::Control control;
    control.cancel();
    auto report = test_of(archive, &control);
    expect(static_cast<bool>(report), "a cancelled run still returns a report");
    if (report) {
        expect(report.value().cancelled, "the report says the run was cancelled");
        expect(!report.value().ok(), "a cancelled run is not 'ok'");
        expect(report.value().failures.empty(), "cancellation is not a verification failure");
    }
}

void test_info(const fs::path &dir) {
    const fs::path zip = dir / "info.zip";
    build_archive(zip, Format::Zip,
                  {dir_spec("docs"), file_spec("docs/a.txt", "aaa"), file_spec("docs/b.txt", "bbbbb")}, "deflate");
    auto info = az::tools::inspect(zip.string());
    expect(static_cast<bool>(info), "inspect succeeds");
    if (info) {
        expect(info.value().format == Format::Zip, "the format is reported");
        expect(info.value().meta.entry_count == 3, "the container's own count is passed through");
        expect(info.value().entries.directories == 1 && info.value().entries.files == 2, "entry mix is counted");
        expect(info.value().entries.total() == 3, "the mix adds up");
        expect(info.value().meta.total_size == 8, "uncompressed total is reported");
        expect(!info.value().meta.solid, "zip is never solid");
        expect(info.value().meta.comment.empty(), "an archive without a comment reports none");
        expect(info.value().file_size > 0, "the on-disk size is reported");
    }
    const auto missing = az::tools::inspect((dir / "nope.zip").string());
    expect(!missing, "a missing archive reports an error instead of empty facts");
}

void test_comments(const fs::path &dir) {
    const fs::path zip = dir / "comment.zip";
    build_archive(zip, Format::Zip, {file_spec("a.txt", "payload")}, "store", "written at creation");
    auto read_back = az::tools::read_comment(zip.string());
    expect(static_cast<bool>(read_back), "a comment written at creation can be read");
    if (read_back) {
        expect(read_back.value() == "written at creation", "the writer's comment round-trips");
    }

    // In-place patch: replace with a longer comment, then an empty one, then a UTF-8 one.
    expect(static_cast<bool>(az::tools::write_comment(zip.string(), "patched comment, longer than before")),
           "the comment can be replaced in place");
    expect(az::tools::read_comment(zip.string()).value() == "patched comment, longer than before",
           "the patched comment is what the reader sees");
    expect(static_cast<bool>(az::tools::write_comment(zip.string(), "")), "the comment can be cleared");
    expect(az::tools::read_comment(zip.string()).value().empty(), "a cleared comment reads as empty");
    const std::string unicode_comment = "\xE6\xB3\xA8\xE9\x87\x8A";  // UTF-8 bytes, stored verbatim
    expect(static_cast<bool>(az::tools::write_comment(zip.string(), unicode_comment)), "a UTF-8 comment is accepted");
    expect(az::tools::read_comment(zip.string()).value() == unicode_comment, "comment bytes are stored verbatim");

    // The patched archive must still be a valid zip: verifying it decodes the entry and the
    // listing is unchanged.
    auto report = test_of(zip);
    expect(static_cast<bool>(report) && report.value().ok(), "a patched archive still verifies");

    const std::string oversized(70000, 'c');
    const auto too_long = az::tools::write_comment(zip.string(), oversized);
    expect(!too_long && too_long.error().code == AzErrorCode::JobspecInvalid,
           "an oversized comment is rejected rather than truncated");

    // 7z has no archive comment field: honest refusal, not a silent no-op.
    const fs::path seven = dir / "comment.7z";
    build_archive(seven, Format::SevenZip, {file_spec("a.txt", "p")}, "lzma2");
    const auto refused = az::tools::write_comment(seven.string(), "nope");
    expect(!refused && refused.error().code == AzErrorCode::FormatUnsupported,
           "7z comment writes are refused");
    expect(az::tools::read_comment(seven.string()).value().empty(), "7z reports no comment");
}

void test_sfx(const fs::path &dir) {
    const fs::path archive = dir / "payload.zip";
    build_archive(archive, Format::Zip, {file_spec("inside.txt", "sfx payload")}, "store");
    const std::string original = slurp(archive);

    const std::string self = az::tools::current_executable();
    expect(!self.empty(), "the test process reports its own executable");
    az::tools::SfxOptions options;
    options.template_exe = self;
    options.prompt = "Open the archive?";
    const fs::path sfx = dir / "payload.exe";
    const auto made = az::tools::make_sfx(archive.string(), sfx.string(), options);
    expect(static_cast<bool>(made), "an SFX is created from the current executable");
    if (made) {
        const auto info = az::tools::read_sfx_info(sfx.string());
        expect(info.has_value(), "the SFX footer is readable");
        if (info) {
            expect(info->suffix == ".zip", "the footer keeps the archive suffix");
            expect(info->prompt == "Open the archive?", "the prompt round-trips as UTF-8");
            expect(info->archive_size == original.size(), "the footer records the archive size");
            const fs::path unpacked = dir / "unpacked.zip";
            const auto extracted = az::tools::extract_sfx_payload(sfx.string(), *info, unpacked.string());
            expect(static_cast<bool>(extracted), "the payload is copied out of the SFX");
            expect(slurp(unpacked) == original, "the extracted payload is byte-identical");
        }
    }

    const auto same = az::tools::make_sfx(archive.string(), archive.string(), options);
    expect(!same && same.error().code == AzErrorCode::JobspecInvalid,
           "an SFX output equal to its input is refused");
    expect(!az::tools::read_sfx_info(archive.string()).has_value(),
           "a plain archive carries no SFX footer");
}

}  // namespace

int main() {
    az::engine_init();
    try {
        const fs::path dir = work_dir();
        test_integrity_clean(dir);
        test_integrity_damaged(dir);
        test_integrity_cancel(dir);
        test_info(dir);
        test_comments(dir);
        test_sfx(dir);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d tool assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_tools: all assertions passed\n");
    return 0;
}
