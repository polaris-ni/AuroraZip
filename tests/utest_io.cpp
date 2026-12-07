/// @file tests/utest_io.cpp
/// @brief I/O layer tests (TASK.md T1.13, FR-FMT-02/06, 01 §6/§8).
///
/// Covers the four pieces this layer owns:
///  - path handling: UTF-8 <-> native, the Win32 long-path prefix, UNC detection, cloud
///    placeholder state and the worker clamp for network targets;
///  - the 4 MB buffered streams: a reader that satisfies `format::ByteReader` for the
///    writers, and a writer used by the splitter, both byte-exact over large payloads;
///  - volume sets: rolling split into `.001/...`, entry-point probing (first part or base
///    name), interior-gap detection as `io-volume-missing`, joining, streaming read, and the
///    honest refusals (zip byte split, `.z01` entry points);
///  - temp space: per-task directory with an exclusive lock, orphan sweep that spares live
///    tasks, space pre-flight and the zero-overwrite wipe.
///
/// The split archive left under AZ_INTEROP_DIR is also the fixture for
/// tools/check_volume_interop.py, which verifies the parts are a faithful byte split.

#include <algorithm>
#include <cstddef>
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
#include "az/extract.h"
#include "az/format/archive.h"
#include "az/format/format.h"
#include "az/format/registry.h"
#include "az/io/path.h"
#include "az/io/stream.h"
#include "az/io/tempdir.h"
#include "az/io/volume.h"

#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

namespace {

namespace fs = std::filesystem;

int g_failures = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 断言计数按本测试框架惯例集中一处

constexpr std::size_t AURORA_K_KIB = 1024;
constexpr std::size_t AURORA_K_MIB = AURORA_K_KIB * 1024;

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

void write_file(const fs::path &path, std::string_view bytes) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::FILE *file = std::fopen(path.string().c_str(), "wb");
    if (file == nullptr) {
        return;
    }
    std::fwrite(bytes.data(), 1, bytes.size(), file);
    std::fclose(file);
}

auto read_file(const fs::path &path) -> std::string {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

/// @brief Deterministic payload: an LCG keeps the test reproducible and compressible enough
///        for the archive round-trip without being all zeros.
auto make_payload(std::size_t size, std::uint32_t seed) -> std::string {
    std::string out(size, '\0');
    std::uint32_t state = seed;
    for (std::size_t i = 0; i < size; ++i) {
        state = (state * 1664525U) + 1013904223U;
        out[i] = static_cast<char>((state >> 24) & 0xFFU);
    }
    return out;
}

void test_paths(const fs::path &dir) {
    using az::io::effective_threads;
    using az::io::extended;
    using az::io::is_unc;
    using az::io::Placeholder;
    using az::io::placeholder_state;

    expect(!is_unc("/tmp/x"), "a POSIX path is not UNC");
#ifdef _WIN32
    expect(is_unc(R"(\\server\share\a.txt)"), "a backslash UNC path is recognised");
    expect(is_unc("//server/share/a.txt"), "a slash UNC path is recognised");
    expect(extended(R"(C:\short\a.txt)") == R"(C:\short\a.txt)", "short paths stay untouched");
    const std::string long_path = R"(C:\)" + std::string(300, 'a');
    expect(extended(long_path) == R"(\\?\)" + long_path, "long paths get the extended prefix");
    expect(extended(R"(\\?\C:\already)") == R"(\\?\C:\already)", "an extended path is not prefixed twice");
    expect(effective_threads(8, R"(\\server\share\a.7z)") == 1, "UNC targets clamp workers to one");
#else
    expect(effective_threads(8, "/mnt/net/a.7z") == 8, "local targets keep the worker count");
#endif
    expect(effective_threads(8, dir.string()) == 8, "a local path keeps the requested workers");

    const fs::path sample = dir / "placeholder.txt";
    write_file(sample, "x");
    expect(placeholder_state(sample.string()) == Placeholder::No, "an ordinary file is not a placeholder");
    expect(placeholder_state((dir / "missing.txt").string()) == Placeholder::No, "a missing file is not a placeholder");
}

void test_streams(const fs::path &dir) {
    const std::string payload = make_payload(10 * AURORA_K_MIB, 0x12345678U);
    const fs::path file = dir / "stream.bin";
    write_file(file, payload);

    auto reader = az::io::FileReader::open(file.string());
    expect(static_cast<bool>(reader), "the buffered reader opens a file");
    if (reader) {
        expect(reader.value()->size() == static_cast<std::int64_t>(payload.size()), "the reader reports the file size");
        std::vector<std::uint8_t> got;
        got.reserve(payload.size());
        // Odd chunk sizes cross the 4 MB refill boundary at unpredictable offsets.
        const std::size_t chunks[] = {1, 7, 65536, 3, (4 * AURORA_K_MIB) - 1, 4096};
        const std::span<const std::size_t> chunk_view(chunks);
        std::size_t at = 0;
        std::size_t index = 0;
        while (at < payload.size()) {
            const std::size_t want = std::min(chunk_view[index % 6], payload.size() - at);
            std::vector<std::uint8_t> buffer(want);
            std::size_t read = 0;
            auto result = reader.value()->read(buffer.data(), want, read);
            expect(static_cast<bool>(result), "buffered read succeeds");
            expect(read == want, "buffered read fills the request until EOF");
            got.insert(got.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(read));
            at += read;
            ++index;
        }
        expect(got.size() == payload.size(), "the reader delivers every byte");
        expect(std::string(got.begin(), got.end()) == payload, "the reader is byte-exact across refills");
        expect(reader.value()->bytes_read() == payload.size(), "the reader counts its bytes");
    }

    auto missing = az::io::FileReader::open((dir / "nope.bin").string());
    expect(!missing, "opening a missing file fails");

    const fs::path written = dir / "writer.bin";
    {
        auto writer = az::io::FileWriter::create(written.string());
        expect(static_cast<bool>(writer), "the buffered writer creates a file");
        if (writer) {
            std::span<const std::uint8_t> view(reinterpret_cast<const std::uint8_t *>(payload.data()), payload.size());  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): 字节视图，char 与 uint8_t 同宽
            // Write in slices so the internal buffer boundary is exercised.
            std::size_t offset = 0;
            while (offset < view.size()) {
                const std::size_t take = std::min<std::size_t>(view.size() - offset, AURORA_K_MIB + 3);
                auto result = writer.value()->write(view.subspan(offset, take));
                expect(static_cast<bool>(result), "buffered write succeeds");
                offset += take;
            }
            expect(writer.value()->position() == payload.size(), "the writer counts buffered bytes");
            auto flushed = writer.value()->flush();
            expect(static_cast<bool>(flushed), "the writer flushes");
        }
    }
    expect(read_file(written) == payload, "the writer is byte-exact");
}

void test_volumes(const fs::path &dir) {
    const fs::path volumes_dir = dir / "volumes";
    std::error_code ec;
    fs::create_directories(volumes_dir, ec);
    const std::string payload = make_payload(2500 * AURORA_K_KIB, 0xCAFEBABEU);
    const fs::path source = volumes_dir / "payload.bin";
    write_file(source, payload);

    const std::string base = (volumes_dir / "data.bin").string();
    az::io::VolumeOptions options;
    options.volume_bytes = AURORA_K_MIB;
    auto split = az::io::split(source.string(), base, options);
    expect(static_cast<bool>(split), "splitting a payload succeeds");
    if (!split) {
        return;
    }
    expect(split.value().parts.size() == 3, "2.5 MB split at 1 MB makes three parts");
    expect(split.value().bytes == payload.size(), "the split reports the total bytes");
    expect(fs::file_size(split.value().parts[0]) == AURORA_K_MIB, "the first part is exactly one volume");
    expect(fs::file_size(split.value().parts[2]) == payload.size() - (2U * AURORA_K_MIB),
           "the last part holds the remainder");

    // Entry points: the first part and the base name resolve to the same set.
    auto from_first = az::io::discover(split.value().parts.front());
    auto from_base = az::io::discover(base);
    expect(static_cast<bool>(from_first) && static_cast<bool>(from_base), "both entry points resolve");
    if (from_first && from_base) {
        expect(from_first.value().parts == split.value().parts, "the .001 entry lists the same parts");
        expect(from_base.value().parts == split.value().parts, "the base entry lists the same parts");
    }

    // Joining and streaming both reproduce the payload.
    const fs::path joined = volumes_dir / "joined.bin";
    expect(static_cast<bool>(az::io::join(split.value(), joined.string())), "joining the parts succeeds");
    expect(read_file(joined) == payload, "the joined file equals the source");

    auto stream = az::io::VolumeReader::open(split.value());
    expect(static_cast<bool>(stream), "the streaming volume reader opens");
    if (stream) {
        std::vector<std::uint8_t> got;
        got.reserve(payload.size());
        std::vector<std::uint8_t> buffer(700 * AURORA_K_KIB);
        for (;;) {
            std::size_t read = 0;
            auto result = stream.value()->read(buffer.data(), buffer.size(), read);
            expect(static_cast<bool>(result), "the streaming read succeeds");
            if (read == 0) {
                break;
            }
            got.insert(got.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(read));
        }
        expect(std::string(got.begin(), got.end()) == payload, "the streaming read is byte-exact across parts");
        expect(stream.value()->bytes_done() == payload.size(), "the streaming reader counts its bytes");
    }

    // An interior gap is a missing volume, not a shorter archive.
    {
        const std::string gap_base = (volumes_dir / "gap.bin").string();
        auto gap_set = az::io::split(source.string(), gap_base, options);
        expect(static_cast<bool>(gap_set), "the gap fixture splits");
        if (gap_set) {
            fs::remove(gap_set.value().parts[1], ec);
            auto probed = az::io::discover(gap_set.value().parts.front());
            expect(!probed, "an interior gap is refused");
            if (!probed) {
                expect(probed.error().code == az::AzErrorCode::IoVolumeMissing,
                       "the gap reports io-volume-missing");
            }
        }
    }

    // The refusals this layer makes on purpose.
    {
        az::io::VolumeOptions zip_options;
        zip_options.volume_bytes = 1024;
        auto zip_split = az::io::split(source.string(), (volumes_dir / "x.zip").string(), zip_options);
        expect(!zip_split && zip_split.error().code == az::AzErrorCode::FormatUnsupported,
               "splitting into zip volumes is refused");
        auto disks = az::io::discover((volumes_dir / "x.z01").string());
        expect(!disks && disks.error().code == az::AzErrorCode::FormatUnsupported,
               ".z01 entry points are refused");
        az::io::VolumeOptions bad;
        bad.volume_bytes = 0;
        auto zero = az::io::split(source.string(), (volumes_dir / "zero.bin").string(), bad);
        expect(!zero && zero.error().code == az::AzErrorCode::JobspecInvalid, "a zero volume size is refused");
    }

    // An empty source still yields one addressable part.
    {
        const fs::path empty_source = volumes_dir / "empty.bin";
        write_file(empty_source, "");
        auto empty = az::io::split(empty_source.string(), (volumes_dir / "empty.vol").string(), options);
        expect(static_cast<bool>(empty), "an empty source can be split");
        if (empty) {
            expect(empty.value().parts.size() == 1, "an empty source produces one part");
        }
    }
}

void test_tempdir(const fs::path &dir) {
    const std::string root = (dir / "temp-root").string();

    {
        auto first = az::io::TempDir::create(root, 42);
        expect(static_cast<bool>(first), "a task directory is created");
        if (first) {
            write_file(fs::path(first.value()->path()) / "scratch.bin", std::string(4096, 's'));
            expect(fs::is_directory(first.value()->path()), "the task directory exists");
            auto second = az::io::TempDir::create(root, 42);
            expect(!second, "the same task id cannot be locked twice");
            // A live task must survive the sweep.
            expect(az::io::sweep_orphans(root) == 0, "the sweep spares a locked task directory");
        }
    }
    expect(!fs::exists(fs::path(root) / "42"), "the task directory is removed on release");

    // A directory whose lock is not held is an orphan.
    {
        const fs::path orphan = fs::path(root) / "77";
        std::error_code ec;
        fs::create_directories(orphan, ec);
        write_file(orphan / "lock", "");
        write_file(orphan / "junk.bin", "junk");
        expect(az::io::sweep_orphans(root) == 1, "an unlocked directory is swept");
        expect(!fs::exists(orphan), "the orphan directory is gone");
    }

    {
        auto kept = az::io::TempDir::create(root, 88);
        expect(static_cast<bool>(kept), "a kept directory is created");
        if (kept) {
            kept.value()->keep();
            write_file(fs::path(kept.value()->path()) / "keep.bin", "keep");
        }
        expect(fs::exists(fs::path(root) / "88"), "keep() leaves the directory behind");
        (void)az::io::sweep_orphans(root);  // the handle is gone, so its lock is free again
    }

    // Space pre-flight: a plausible request passes, an absurd one is refused.
    expect(static_cast<bool>(az::io::ensure_space(root, 1024)), "a small space request passes");
    auto huge = az::io::ensure_space(root, 1ULL << 62U);
    expect(!huge && huge.error().code == az::AzErrorCode::IoDiskFull, "an impossible space request is refused");

    // Wipe: the bytes are overwritten and the file is removed.
    {
        const fs::path secret = dir / "secret.bin";
        write_file(secret, std::string(2048, 'p'));
        az::io::wipe_file(secret.string());
        expect(!fs::exists(secret), "wiping removes the file");
    }
}

void test_split_archive(const fs::path &dir) {
    // A real archive split into volumes, then opened through both entry points.
    az::format::CreateOptions options;
    options.codec = "store";
    const fs::path archive = dir / "vol" / "bundle.tar";
    std::error_code ec;
    fs::create_directories(archive.parent_path(), ec);
    auto created = az::format::FormatRegistry::instance().create_writer(az::format::Format::Tar, archive.string(), options);
    expect(static_cast<bool>(created), "the split fixture archive is created");
    if (!created) {
        return;
    }
    const std::string body = make_payload(600 * AURORA_K_KIB, 0x0BADF00DU);
    az::format::EntryInfo info;
    info.path = "data/blob.bin";
    info.size = static_cast<std::int64_t>(body.size());
    auto source = az::format::make_memory_reader(std::vector<std::uint8_t>(body.begin(), body.end()));
    expect(static_cast<bool>(created.value()->add(info, *source)), "the fixture entry is written");
    expect(static_cast<bool>(created.value()->finish()), "the fixture archive is finished");
    created.value().reset();

    az::io::VolumeOptions split_options;
    split_options.volume_bytes = 200 * AURORA_K_KIB;
    auto split = az::io::split(archive.string(), archive.string(), split_options);
    expect(static_cast<bool>(split), "the archive splits into volumes");
    if (!split) {
        return;
    }
    // The single-file archive stays as the reference for the external gate.
    const std::string reference = read_file(archive);
    std::string manifest = archive.string();
    for (const auto &part : split.value().parts) {
        manifest += "\t";
        manifest += part;
    }
    manifest += "\n";
    write_file(dir / "volumes.txt", manifest);

    fs::remove(archive, ec);  // force the reader through the volume path
    const auto extract_case = [&](const std::string &entry_point, const fs::path &out) {
        az::extract::Request request;
        request.archive = entry_point;
        request.options.mode = az::extract::Mode::Here;
        request.options.policy = az::extract::Policy::Overwrite;
        request.options.out_dir = out.string();
        request.task_id = 11;
        return az::extract::run(request);
    };
    auto via_first = extract_case(split.value().parts.front(), dir / "vol_first");
    expect(static_cast<bool>(via_first), "the archive extracts when opened at the first volume");
    if (via_first) {
        expect(read_file(dir / "vol_first" / "data" / "blob.bin") == body, "the first-volume entry payload matches");
    }
    auto via_base = extract_case(archive.string(), dir / "vol_base");
    expect(static_cast<bool>(via_base), "the archive extracts when opened by its base name");

    // Restore the single-file fixture for the external gate.
    expect(static_cast<bool>(az::io::join(split.value(), archive.string())), "the fixture can be rejoined");
    expect(read_file(archive) == reference, "the rejoined archive equals the original bytes");

    // Losing an interior volume must abort with the volume error, not produce a short archive.
    // A separate set keeps the gate fixture intact.
    const std::string gap_base = (dir / "vol" / "broken.tar").string();
    auto gap = az::io::split(archive.string(), gap_base, split_options);
    expect(static_cast<bool>(gap), "the gap fixture splits");
    if (gap && gap.value().parts.size() >= 3) {
        fs::remove(gap.value().parts[1], ec);
        auto broken = extract_case(gap.value().parts.front(), dir / "vol_broken");
        expect(!broken && broken.error().code == az::AzErrorCode::IoVolumeMissing,
               "a missing interior volume aborts extraction");
    }
}

}  // namespace

auto main() -> int {
    try {
        az::codec::register_builtins();
        az::codec::register_thirdparty();
        az::codec::register_lzma();
        az::format::register_builtin_containers();

        const fs::path dir = work_dir();
        test_paths(dir);
        test_streams(dir);
        test_volumes(dir);
        test_tempdir(dir);
        test_split_archive(dir);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", e.what());
        ++g_failures;
    } catch (...) {
        std::fprintf(stderr, "FAIL: unexpected non-standard exception\n");
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d io test(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_io: all io checks passed\n");
    return 0;
}
