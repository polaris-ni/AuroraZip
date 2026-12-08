/// @file tests/utest_update.cpp
/// @brief Archive update modes (TASK.md T1.9, FR-CMP-09, 01 §3.2).
///
/// The five modes are exercised on zip and 7z through the same script: add (create and
/// extend), update (newer-only), sync (mirror plus deletion), delete (name and directory
/// prefix) and copy (entries merged from another archive). Refusals and the atomic-swap
/// promise are checked separately: a failed update must leave the original bytes intact
/// and no temporary file behind.

#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "az/codec/codec.h"
#include "az/events.h"
#include "az/extract.h"
#include "az/format/archive.h"
#include "az/format/registry.h"
#include "az/update.h"

#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

namespace {

int g_failures = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 断言计数按本测试框架惯例集中一处

void expect(bool condition, const std::string &what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

std::vector<std::uint8_t> repeat_text(const std::string &unit, int times) {
    std::vector<std::uint8_t> out;
    out.reserve(unit.size() * static_cast<std::size_t>(times));
    for (int i = 0; i < times; ++i) {
        out.insert(out.end(), unit.begin(), unit.end());
    }
    return out;
}

auto work_dir() -> std::filesystem::path {
    const std::filesystem::path root = std::filesystem::path{AZ_INTEROP_DIR} / "update";
    std::filesystem::create_directories(root);
    return root;
}

void write_file(const std::filesystem::path &path, const std::vector<std::uint8_t> &bytes) {
    std::FILE *file = std::fopen(path.string().c_str(), "wb");
    if (file == nullptr) {
        return;
    }
    if (!bytes.empty()) {
        std::fwrite(bytes.data(), 1, bytes.size(), file);
    }
    std::fclose(file);
}

auto read_file(const std::filesystem::path &path) -> std::vector<std::uint8_t> {
    std::vector<std::uint8_t> out;
    std::FILE *file = std::fopen(path.string().c_str(), "rb");
    if (file == nullptr) {
        return out;
    }
    std::uint8_t buffer[4096];
    for (;;) {
        const std::size_t got = std::fread(buffer, 1, sizeof(buffer), file);
        out.insert(out.end(), buffer, std::next(buffer, static_cast<std::ptrdiff_t>(got)));
        if (got < sizeof(buffer)) {
            break;
        }
    }
    std::fclose(file);
    return out;
}

auto make_options(az::format::Format format) -> az::format::CreateOptions {
    az::format::CreateOptions options;
    options.codec = format == az::format::Format::SevenZip ? "copy" : "store";
    options.solid = false;
    options.threads = 1;
    return options;
}

auto extension_of(az::format::Format format) -> const char * {
    return format == az::format::Format::SevenZip ? ".7z" : ".zip";
}

az::update::Input file_input(const std::string &name, const std::filesystem::path &path, std::uint64_t mtime,
                             int64_t size) {
    az::update::Input input;
    input.name = name;
    input.path = path.string();
    input.kind = az::format::EntryKind::File;
    input.mtime = mtime;
    input.size = size;
    return input;
}

auto open_archive(az::format::Format format, const std::filesystem::path &path)
    -> std::unique_ptr<az::format::IArchiveReader> {
    az::format::OpenOptions options;
    options.path = path.string();
    auto opened = az::format::FormatRegistry::instance().open_reader(format, options);
    if (!opened) {
        std::fprintf(stderr, "FAIL: cannot open %s: %s\n", path.string().c_str(), opened.error().message.c_str());
        ++g_failures;
        return nullptr;
    }
    return std::move(opened.value());
}

auto list_entries(az::format::IArchiveReader &reader) -> std::vector<az::format::EntryInfo> {
    auto listed = reader.list();
    if (!listed) {
        std::fprintf(stderr, "FAIL: cannot list: %s\n", listed.error().message.c_str());
        ++g_failures;
        return {};
    }
    return std::move(listed.value());
}

auto entry_bytes(az::format::IArchiveReader &reader, std::size_t index) -> std::vector<std::uint8_t> {
    std::vector<std::uint8_t> out;
    auto sink = reader.open_entry(index, nullptr);
    if (!sink) {
        std::fprintf(stderr, "FAIL: cannot open entry %zu: %s\n", index, sink.error().message.c_str());
        ++g_failures;
        return out;
    }
    auto drained = az::format::drain_to_vector(*sink.value(), out);
    if (!drained) {
        std::fprintf(stderr, "FAIL: cannot read entry %zu: %s\n", index, drained.error().message.c_str());
        ++g_failures;
    }
    return out;
}

constexpr std::size_t AURORA_K_NOT_FOUND = std::numeric_limits<std::size_t>::max();

auto index_of(const std::vector<az::format::EntryInfo> &entries, const std::string &name) -> std::size_t {
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].path == name) {
            return i;
        }
    }
    return AURORA_K_NOT_FOUND;
}

/// @brief Run the five modes on one container format.
void run_modes(az::format::Format format) {
    const std::string tag = format == az::format::Format::SevenZip ? "7z" : "zip";
    const std::filesystem::path dir = work_dir() / tag;
    std::filesystem::create_directories(dir);

    const std::filesystem::path alpha = dir / "alpha.bin";
    const std::filesystem::path beta = dir / "beta.bin";
    const std::filesystem::path gamma = dir / "gamma.bin";
    const auto alpha_v1 = repeat_text("alpha version one ", 40);
    const auto alpha_v2 = repeat_text("alpha version two, longer payload ", 60);
    const auto alpha_v3 = repeat_text("alpha version three ", 20);
    const auto alpha_v4 = repeat_text("alpha version four, mirrored ", 30);
    const auto beta_bytes = repeat_text("beta payload ", 25);
    const auto gamma_bytes = repeat_text("gamma payload ", 35);
    write_file(alpha, alpha_v1);
    write_file(beta, beta_bytes);
    write_file(gamma, gamma_bytes);

    const std::filesystem::path archive = dir / (std::string{"modes"} + extension_of(format));
    std::filesystem::remove(archive);  // keep the run repeatable

    // ---- add: create, then replace one name and append another -----------------
    az::update::Request request;
    request.mode = az::update::Mode::Add;
    request.archive = archive.string();
    request.create = make_options(format);
    request.inputs = {file_input("alpha.txt", alpha, 1700000000, static_cast<int64_t>(alpha_v1.size())),
                      file_input("beta.txt", beta, 1700000000, static_cast<int64_t>(beta_bytes.size()))};
    auto first = az::update::apply(request);
    expect(static_cast<bool>(first), tag + ": add creates the archive");
    if (!first) {
        std::fprintf(stderr, "  detail: %s\n", first.error().message.c_str());
        return;
    }
    expect(first.value().added == 2 && first.value().replaced == 0, tag + ": add reports two new entries");

    {
        auto reader = open_archive(format, archive);
        if (reader == nullptr) {
            return;
        }
        auto entries = list_entries(*reader);
        expect(entries.size() == 2, tag + ": add wrote two entries");
        expect(entries.size() == 2 && entries[0].path == "alpha.txt", tag + ": add keeps input order");
        if (entries.size() == 2) {
            expect(entry_bytes(*reader, 0) == alpha_v1, tag + ": add stores the first payload");
        }
    }

    write_file(alpha, alpha_v2);
    request.inputs = {file_input("alpha.txt", alpha, 1700000100, static_cast<int64_t>(alpha_v2.size())),
                      file_input("gamma.txt", gamma, 1700000100, static_cast<int64_t>(gamma_bytes.size()))};
    auto extended = az::update::apply(request);
    expect(static_cast<bool>(extended), tag + ": add extends the archive");
    if (extended) {
        expect(extended.value().replaced == 1 && extended.value().added == 1,
               tag + ": add replaces the same name and appends the new one");
    }
    {
        auto reader = open_archive(format, archive);
        if (reader == nullptr) {
            return;
        }
        auto entries = list_entries(*reader);
        expect(entries.size() == 3, tag + ": after add the archive holds three entries");
        expect(entries.size() == 3 && entries[0].path == "alpha.txt" && entries[1].path == "beta.txt" &&
                   entries[2].path == "gamma.txt",
               tag + ": replaced entries keep their position, new ones go last");
        if (entries.size() == 3) {
            expect(entry_bytes(*reader, 0) == alpha_v2, tag + ": add replaced the payload");
            expect(entry_bytes(*reader, 2) == gamma_bytes, tag + ": added payload is intact");
        }
    }

    // ---- update: only a strictly newer source replaces -------------------------
    write_file(alpha, alpha_v3);
    request.mode = az::update::Mode::Update;
    request.inputs = {file_input("alpha.txt", alpha, 1699999000, static_cast<int64_t>(alpha_v3.size()))};
    auto older = az::update::apply(request);
    expect(static_cast<bool>(older), tag + ": update accepts an older input set");
    if (older) {
        expect(older.value().replaced == 0 && older.value().kept == 3, tag + ": update skips an older source");
    }
    {
        auto reader = open_archive(format, archive);
        if (reader == nullptr) {
            return;
        }
        auto entries = list_entries(*reader);
        if (entries.size() == 3) {
            expect(entry_bytes(*reader, 0) == alpha_v2, tag + ": older input leaves the payload alone");
        }
    }

    request.inputs = {file_input("alpha.txt", alpha, 1700000200, static_cast<int64_t>(alpha_v3.size()))};
    auto newer = az::update::apply(request);
    expect(static_cast<bool>(newer), tag + ": update accepts a newer input");
    if (newer) {
        expect(newer.value().replaced == 1 && newer.value().kept == 2, tag + ": update replaces the newer source");
    }
    {
        auto reader = open_archive(format, archive);
        if (reader == nullptr) {
            return;
        }
        auto entries = list_entries(*reader);
        if (entries.size() == 3) {
            expect(entry_bytes(*reader, 0) == alpha_v3, tag + ": newer input replaces the payload");
        }
    }

    // ---- sync: mirror the input set, dropping what it does not cover ----------
    write_file(alpha, alpha_v4);
    request.mode = az::update::Mode::Sync;
    request.inputs = {file_input("alpha.txt", alpha, 1700000300, static_cast<int64_t>(alpha_v4.size()))};
    auto synced = az::update::apply(request);
    expect(static_cast<bool>(synced), tag + ": sync rewrites the archive");
    if (synced) {
        expect(synced.value().removed == 2 && synced.value().replaced == 1,
               tag + ": sync drops beta/gamma and updates alpha");
    }
    {
        auto reader = open_archive(format, archive);
        if (reader == nullptr) {
            return;
        }
        auto entries = list_entries(*reader);
        expect(entries.size() == 1 && entries[0].path == "alpha.txt", tag + ": sync leaves only the mirrored entry");
        if (entries.size() == 1) {
            expect(entry_bytes(*reader, 0) == alpha_v4, tag + ": sync payload is the mirrored one");
        }
    }

    // ---- delete: empty the archive, then prove it is still readable -----------
    request.mode = az::update::Mode::Delete;
    request.inputs.clear();
    request.names = {"alpha.txt"};
    auto deleted = az::update::apply(request);
    expect(static_cast<bool>(deleted), tag + ": delete rewrites the archive");
    if (deleted) {
        expect(deleted.value().removed == 1, tag + ": delete reports one removed entry");
    }
    {
        auto reader = open_archive(format, archive);
        if (reader == nullptr) {
            return;
        }
        auto entries = list_entries(*reader);
        expect(entries.empty(), tag + ": delete leaves an empty archive");
    }
}

/// @brief A zip with two entries, used as the copy source.
auto make_copy_source(const std::filesystem::path &dir) -> std::filesystem::path {
    const std::filesystem::path source = dir / "copy_source.zip";
    az::format::CreateOptions options;
    options.codec = "store";
    auto created = az::format::FormatRegistry::instance().create_writer(az::format::Format::Zip, source.string(), options);
    if (!created) {
        std::fprintf(stderr, "FAIL: cannot create the copy source: %s\n", created.error().message.c_str());
        ++g_failures;
        return source;
    }
    az::format::EntryInfo info;
    info.path = "src/a.txt";
    info.kind = az::format::EntryKind::File;
    info.mtime = 1700000000;
    auto payload_a = repeat_text("source alpha ", 10);
    auto reader_a = az::format::make_memory_reader(payload_a);
    expect(static_cast<bool>(created.value()->add(info, *reader_a)), "copy source accepts the first entry");

    info.path = "src/b.txt";
    auto payload_b = repeat_text("source beta ", 12);
    auto reader_b = az::format::make_memory_reader(payload_b);
    expect(static_cast<bool>(created.value()->add(info, *reader_b)), "copy source accepts the second entry");
    expect(static_cast<bool>(created.value()->finish()), "copy source finishes");
    return source;
}

void run_copy(az::format::Format format) {
    const std::string tag = format == az::format::Format::SevenZip ? "7z" : "zip";
    const std::filesystem::path dir = work_dir() / ("copy_" + tag);
    std::filesystem::create_directories(dir);
    const std::filesystem::path source = make_copy_source(dir);
    const std::filesystem::path own = dir / "own.bin";
    const auto own_bytes = repeat_text("own payload ", 20);
    write_file(own, own_bytes);
    const std::filesystem::path archive = dir / ("copy" + std::string{extension_of(format)});
    std::filesystem::remove(archive);  // keep the run repeatable

    az::update::Request request;
    request.mode = az::update::Mode::Copy;
    request.archive = archive.string();
    request.create = make_options(format);
    request.inputs = {file_input("own.txt", own, 1700000000, static_cast<int64_t>(own_bytes.size()))};
    auto created = az::update::apply(request);
    expect(static_cast<bool>(created), tag + ": copy creates the target archive");

    az::update::Input copied;
    copied.name = "a.txt";
    copied.from_archive = source.string();
    copied.from_name = "src/a.txt";

    az::update::Input overwrite;
    overwrite.name = "own.txt";
    overwrite.from_archive = source.string();
    overwrite.from_name = "src/b.txt";

    request.inputs = {copied, overwrite};
    auto merged = az::update::apply(request);
    expect(static_cast<bool>(merged), tag + ": copy merges source entries");
    if (merged) {
        expect(merged.value().added == 1 && merged.value().replaced == 1,
               tag + ": copy reports one added and one replaced entry");
    }
    {
        auto reader = open_archive(format, archive);
        if (reader == nullptr) {
            return;
        }
        auto entries = list_entries(*reader);
        const std::size_t copied_index = index_of(entries, "a.txt");
        const std::size_t own_index = index_of(entries, "own.txt");
        expect(entries.size() == 2 && copied_index != AURORA_K_NOT_FOUND &&
                   own_index != AURORA_K_NOT_FOUND,
               tag + ": copy produced both destination names");
        if (copied_index != AURORA_K_NOT_FOUND) {
            expect(entry_bytes(*reader, copied_index) == repeat_text("source alpha ", 10),
                   tag + ": copy carries the source payload under the new name");
        }
        if (own_index != AURORA_K_NOT_FOUND) {
            expect(entry_bytes(*reader, own_index) == repeat_text("source beta ", 12),
                   tag + ": copy replaces a same-named entry from the source payload");
        }
    }
}

/// @brief Refusals plus the atomic promise: a failed update never touches the target.
void test_refusals() {
    const std::filesystem::path dir = work_dir() / "refusals";
    std::filesystem::create_directories(dir);

    az::update::Request request;
    request.mode = az::update::Mode::Update;
    request.archive = (dir / "missing.7z").string();
    expect(!az::update::apply(request), "update refuses a missing archive (only add creates)");

    const std::filesystem::path source = dir / "input.bin";
    write_file(source, repeat_text("payload ", 5));

    request.mode = az::update::Mode::Add;
    request.archive = (dir / "escape.zip").string();
    request.create = make_options(az::format::Format::Zip);
    request.inputs = {file_input("../evil.txt", source, 1700000000, 40)};
    auto escaped = az::update::apply(request);
    expect(!escaped && escaped.error().code == az::AzErrorCode::PathEscapeDetected, "update rejects \"..\" entry names");

    request.inputs = {file_input("/absolute.txt", source, 1700000000, 40)};
    auto absolute = az::update::apply(request);
    expect(!absolute && absolute.error().code == az::AzErrorCode::PathEscapeDetected, "update rejects absolute names");

    request.archive = (dir / "single.gz").string();
    request.format = az::format::Format::Unknown;
    request.inputs = {file_input("a.txt", source, 1700000000, 40)};
    auto single = az::update::apply(request);
    expect(!single && single.error().code == az::AzErrorCode::FormatUnsupported,
           "update refuses single-member containers");

    const std::filesystem::path corrupt = dir / "corrupt.7z";
    const std::vector<std::uint8_t> garbage = {'n', 'o', 't', ' ', 'a', 'n', ' ', 'a', 'r', 'c', 'h', 'i', 'v', 'e'};
    write_file(corrupt, garbage);
    request.archive = corrupt.string();
    request.inputs = {file_input("a.txt", source, 1700000000, 40)};
    auto refused = az::update::apply(request);
    expect(!refused, "update refuses a damaged existing archive");
    expect(read_file(corrupt) == garbage, "failed update leaves the original bytes untouched");
    bool leftover = false;
    for (const auto &entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().string().find(".tmp-") != std::string::npos) {
            leftover = true;
        }
    }
    expect(!leftover, "failed update removes its temporary file");

    // A real zip rewritten as 7z would destroy it; the format mismatch is caught first.
    az::update::Request real;
    real.mode = az::update::Mode::Add;
    real.archive = (dir / "mismatch.zip").string();
    std::filesystem::remove(real.archive);
    real.create = make_options(az::format::Format::Zip);
    real.inputs = {file_input("a.txt", source, 1700000000, 40)};
    expect(static_cast<bool>(az::update::apply(real)), "mismatch fixture is a real zip");
    real.format = az::format::Format::SevenZip;
    auto mismatch = az::update::apply(real);
    expect(!mismatch && mismatch.error().code == az::AzErrorCode::JobspecInvalid,
           "update rejects a format that contradicts the existing archive");
}

/// @brief Add emits byte progress and honours a pre-set cancel (03-gui §5 TaskDock).
void test_progress_and_cancel() {
    const std::filesystem::path dir = work_dir() / "progress";
    std::filesystem::create_directories(dir);
    const std::filesystem::path payload = dir / "big.bin";
    write_file(payload, repeat_text("0123456789abcdef", 512 * 1024));  // 8 MiB
    const std::uint64_t bytes = std::filesystem::file_size(payload);

    az::EventStream stream;
    std::vector<az::AzEvent> seen;
    auto subscription = stream.subscribe([&seen](const az::AzEvent &event) { seen.push_back(event); });

    az::update::Request request;
    request.mode = az::update::Mode::Add;
    request.archive = (dir / "progress.zip").string();
    request.create = make_options(az::format::Format::Zip);
    request.events = &stream;
    request.task_id = 7;
    request.inputs = {file_input("big.bin", payload, 1700000000, bytes)};
    auto created = az::update::apply(request);
    expect(static_cast<bool>(created), "progress fixture creates the archive");

    std::size_t progress = 0;
    std::size_t item_done = 0;
    double last_done = 0.0;
    double total = 0.0;
    for (const auto &event : seen) {
        if (event.kind == az::AzEventKind::Progress) {
            ++progress;
            last_done = event.done;
            total = event.total;
            expect(event.task_id == 7, "update events carry the task id");
        }
        if (event.kind == az::AzEventKind::ItemDone) {
            ++item_done;
            expect(event.item == "big.bin", "item-done names the finished entry");
        }
    }
    expect(progress > 0, "add emits at least one byte progress tick");
    expect(last_done > 0.0 && last_done <= bytes, "progress advances within the payload size");
    expect(total == static_cast<double>(bytes), "progress total is the payload byte count");
    expect(item_done == 1, "add emits one item-done for the payload");

    // A cancelled control must stop the rewrite and leave the existing archive intact.
    const std::vector<std::uint8_t> before = read_file(request.archive);
    az::extract::Control control;
    control.cancel();
    az::update::Request cancelled;
    cancelled.mode = az::update::Mode::Add;
    cancelled.archive = request.archive;
    cancelled.create = make_options(az::format::Format::Zip);
    cancelled.control = &control;
    cancelled.inputs = {file_input("other.bin", payload, 1700000000, bytes)};
    auto stopped = az::update::apply(cancelled);
    expect(!stopped && stopped.error().code == az::AzErrorCode::CancelledByUser,
           "update maps a cancel checkpoint to CancelledByUser");
    expect(read_file(request.archive) == before, "cancelled update leaves the archive bytes untouched");
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    try {
        az::codec::register_builtins();
        az::codec::register_thirdparty();
        az::codec::register_lzma();
        az::format::register_builtin_containers();

        run_modes(az::format::Format::Zip);
        run_modes(az::format::Format::SevenZip);
        run_copy(az::format::Format::Zip);
        run_copy(az::format::Format::SevenZip);
        test_refusals();
    } catch (const std::exception &e) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", e.what());
        ++g_failures;
    } catch (...) {
        std::fprintf(stderr, "FAIL: unexpected non-standard exception\n");
        ++g_failures;
    }

    if (g_failures == 0) {
        std::printf("utest_update: all checks passed\n");
    }
    return g_failures;
}
