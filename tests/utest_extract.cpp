/// @file tests/utest_extract.cpp
/// @brief Extraction-side tests (TASK.md T1.11, FR-EXT-01/02/03/05/07).
///
/// Four areas, one per requirement the task names:
///  - smart layout: single root directory lands directly, multiple roots get a wrapper,
///    and here / named-dir / flat are pinned against the same archive;
///  - conflict policy machine: skip / overwrite / rename / keep-newer, the asker path with
///    a session-wide "apply to all", and the no-asker fallback;
///  - pause / cancel: cancelled before start, cancelled mid-run through the event stream,
///    paused then resumed, and cancelled while paused -- each inside the 1 s budget;
///  - best-effort recovery: a payload with a broken CRC fails alone, the rest still lands,
///    and the safety guards (traversal, absolute name, escaping symlink) refuse writes.
///
/// The cases written under AZ_INTEROP_DIR double as the corpus for
/// tools/check_extract_interop.py, which re-derives the same layout with python's stdlib
/// and compares every byte.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/crypto/password.h"
#include "az/extract.h"
#include "az/format/archive.h"
#include "az/format/format.h"
#include "az/format/registry.h"
#include "az/interact.h"

#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

namespace {

namespace fs = std::filesystem;
using az::AzErrorCode;
using az::extract::Mode;
using az::extract::Policy;
using az::extract::Report;
using az::format::EntryInfo;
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

/// @brief One entry to write into a test archive.
struct Spec {
    std::string name;
    EntryKind kind = EntryKind::File;
    std::string payload;
    std::string link;
    std::uint64_t mtime = 0;
};

auto dir_entry(std::string name) -> Spec {
    Spec spec;
    spec.name = std::move(name);
    spec.kind = EntryKind::Directory;
    return spec;
}

auto file_entry(std::string name, std::string payload, std::uint64_t mtime = 0) -> Spec {
    Spec spec;
    spec.name = std::move(name);
    spec.payload = std::move(payload);
    spec.mtime = mtime;
    return spec;
}

auto link_entry(std::string name, std::string target) -> Spec {
    Spec spec;
    spec.name = std::move(name);
    spec.kind = EntryKind::Symlink;
    spec.link = std::move(target);
    return spec;
}

void build_archive(const fs::path &path, Format format, const std::vector<Spec> &specs,
                   const std::string &codec = {},
                   az::PasswordRef password = nullptr) {
    az::format::CreateOptions options;
    options.codec = codec;
    options.password = password;
    auto created = az::format::FormatRegistry::instance().create_writer(format, path.string(), options);
    if (!created) {
        expect(false, "cannot create writer for " + path.string());
        return;
    }
    az::format::IArchiveWriter &writer = *created.value();
    for (const auto &spec : specs) {
        EntryInfo info;
        info.path = spec.name;
        info.kind = spec.kind;
        info.size = spec.kind == EntryKind::File ? static_cast<std::int64_t>(spec.payload.size()) : 0;
        info.mtime = spec.mtime;
        info.link_target = spec.link;
        auto source = az::format::make_memory_reader(std::vector<std::uint8_t>(spec.payload.begin(), spec.payload.end()));
        auto added = writer.add(info, *source);
        if (!added) {
            expect(false, "cannot add " + spec.name + " to " + path.string());
        }
    }
    auto finished = writer.finish();
    expect(static_cast<bool>(finished), "archive finish: " + path.string());
}

auto slurp(const fs::path &path) -> std::string {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

void spit(const fs::path &path, const std::string &text) {
    fs::create_directories(path.parent_path());
    std::FILE *file = std::fopen(path.string().c_str(), "wb");
    if (file == nullptr) {
        return;
    }
    std::fwrite(text.data(), 1, text.size(), file);
    std::fclose(file);
}

auto extract(const fs::path &archive, const fs::path &out, Mode mode, Policy policy = Policy::Overwrite,
             az::extract::Asker asker = {}, az::extract::Control *control = nullptr,
             az::EventStream *events = nullptr, az::interact::Gate *gate = nullptr) -> az::Result<Report> {
    az::extract::Request request;
    request.archive = archive.string();
    request.options.mode = mode;
    request.options.policy = policy;
    request.options.out_dir = out.string();
    request.options.ask = std::move(asker);
    request.options.gate = gate;
    request.control = control;
    request.events = events;
    request.task_id = 7;
    return az::extract::run(request);
}

void test_layouts(const fs::path &dir) {
    build_archive(dir / "single.zip", Format::Zip,
                  {dir_entry("pkg"),
                   file_entry("pkg/a.txt", "alpha"),
                   dir_entry("pkg/sub"),
                   file_entry("pkg/sub/b.txt", "beta")});
    build_archive(dir / "multi.zip", Format::Zip,
                  {file_entry("a.txt", "one"), file_entry("b.txt", "two")});
    build_archive(dir / "multi.tar", Format::Tar,
                  {file_entry("a.txt", "one"),
                   file_entry("b.txt", "two"),
                   file_entry("nested/c.txt", "three")});

    // Layout planning is decision-only: no reader, just the entry list.
    std::vector<EntryInfo> single_entries(4);
    single_entries[0].path = "pkg";
    single_entries[0].kind = EntryKind::Directory;
    single_entries[1].path = "pkg/a.txt";
    single_entries[2].path = "pkg/sub";
    single_entries[2].kind = EntryKind::Directory;
    single_entries[3].path = "pkg/sub/b.txt";
    expect(az::extract::plan_prefix(single_entries, Mode::Smart, "single.zip").empty(),
           "smart keeps a single root directory without a wrapper");
    expect(az::extract::plan_prefix(single_entries, Mode::Here, "single.zip").empty(), "here never wraps");
    expect(az::extract::plan_prefix(single_entries, Mode::NamedDir, "single.zip") == "single/", "named-dir wraps");
    expect(az::extract::plan_prefix(single_entries, Mode::Flat, "single.zip").empty(), "flat never wraps");

    std::vector<EntryInfo> multi_entries(2);
    multi_entries[0].path = "a.txt";
    multi_entries[1].path = "b.txt";
    expect(az::extract::plan_prefix(multi_entries, Mode::Smart, "multi.zip") == "multi/",
           "smart wraps multiple roots");
    std::vector<EntryInfo> lone_file(1);
    lone_file[0].path = "only.txt";
    expect(az::extract::plan_prefix(lone_file, Mode::Smart, "lone.zip") == "lone/",
           "a lone root file is not a root directory");

    {
        auto ran = extract(dir / "single.zip", dir / "smart_single", Mode::Smart);
        expect(static_cast<bool>(ran), "smart single extracts");
        expect(fs::is_directory(dir / "smart_single" / "pkg"), "single root directory lands directly");
        expect(!fs::exists(dir / "smart_single" / "single"), "smart does not double-wrap a single root");
        expect(slurp(dir / "smart_single" / "pkg" / "a.txt") == "alpha", "nested payload lands");
        expect(slurp(dir / "smart_single" / "pkg" / "sub" / "b.txt") == "beta", "deep payload lands");
    }
    {
        auto ran = extract(dir / "multi.zip", dir / "smart_multi", Mode::Smart);
        expect(static_cast<bool>(ran), "smart multi extracts");
        expect(slurp(dir / "smart_multi" / "multi" / "a.txt") == "one", "multi root wrapped under stem");
        expect(slurp(dir / "smart_multi" / "multi" / "b.txt") == "two", "second root lands under the wrapper");
    }
    {
        // Same rule over a second container: the layout decision is format independent.
        auto ran = extract(dir / "multi.tar", dir / "smart_tar", Mode::Smart);
        expect(static_cast<bool>(ran), "smart tar extracts");
        expect(slurp(dir / "smart_tar" / "multi" / "nested" / "c.txt") == "three",
               "tar roots land under the wrapper");
    }
    {
        auto ran = extract(dir / "single.zip", dir / "named_single", Mode::NamedDir);
        expect(static_cast<bool>(ran), "named-dir extracts");
        expect(fs::is_directory(dir / "named_single" / "single" / "pkg"), "named-dir always wraps");
    }
    {
        auto ran = extract(dir / "single.zip", dir / "here_single", Mode::Here);
        expect(static_cast<bool>(ran), "here extracts");
        expect(slurp(dir / "here_single" / "pkg" / "a.txt") == "alpha", "here keeps the structure");
    }
    {
        auto ran = extract(dir / "single.zip", dir / "flat_single", Mode::Flat);
        expect(static_cast<bool>(ran), "flat extracts");
        expect(slurp(dir / "flat_single" / "a.txt") == "alpha", "flat strips directories");
        expect(slurp(dir / "flat_single" / "b.txt") == "beta", "flat collates every file");
        expect(!fs::exists(dir / "flat_single" / "pkg"), "flat creates no directories");
    }
    {
        // UTF-8 entry names must reach the filesystem unmangled (fs::path from u8string).
        build_archive(dir / "unicode.zip", Format::Zip,
                      {dir_entry("\xE8\xB5\x84\xE6\x96\x99"),
                       file_entry("\xE8\xB5\x84\xE6\x96\x99/\xE8\xAF\xB4\xE6\x98\x8E.txt", "\xE4\xB8\xAD\xE6\x96\x87")});
        auto ran = extract(dir / "unicode.zip", dir / "unicode_out", Mode::Here);
        expect(static_cast<bool>(ran), "unicode archive extracts");
        const fs::path unicode_dir = fs::path{u8"\u8D44\u6599"};
        const fs::path unicode_file = fs::path{u8"\u8BF4\u660E.txt"};
        expect(fs::is_directory(dir / "unicode_out" / unicode_dir), "utf-8 directory name reaches the disk");
        expect(slurp(dir / "unicode_out" / unicode_dir / unicode_file) == "\xE4\xB8\xAD\xE6\x96\x87",
               "utf-8 entry name and payload survive");
    }
}

void test_overwrite_matrix(const fs::path &dir) {
    const std::uint64_t now = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    const fs::path archive = dir / "conflict.zip";
    build_archive(archive, Format::Zip, {file_entry("x.txt", "new", now)});
    build_archive(dir / "conflict2.zip", Format::Zip,
                  {file_entry("x.txt", "new", now), file_entry("y.txt", "new", now)});

    const auto prepare = [](const fs::path &out) {
        std::error_code ec;
        fs::remove_all(out, ec);
        fs::create_directories(out);
        spit(out / "x.txt", "old");
        spit(out / "y.txt", "old");
    };

    {
        const fs::path out = dir / "policy_skip";
        prepare(out);
        auto ran = extract(archive, out, Mode::Here, Policy::Skip);
        expect(static_cast<bool>(ran), "skip policy extracts");
        expect(slurp(out / "x.txt") == "old", "skip keeps the existing file");
        expect(ran.value().skipped == 1 && ran.value().extracted == 0, "skip is counted as skipped");
    }
    {
        const fs::path out = dir / "policy_overwrite";
        prepare(out);
        auto ran = extract(archive, out, Mode::Here, Policy::Overwrite);
        expect(static_cast<bool>(ran), "overwrite policy extracts");
        expect(slurp(out / "x.txt") == "new", "overwrite replaces the file");
        expect(ran.value().replaced == 1, "overwrite is counted as replaced");
    }
    {
        const fs::path out = dir / "policy_rename";
        prepare(out);
        auto ran = extract(archive, out, Mode::Here, Policy::Rename);
        expect(static_cast<bool>(ran), "rename policy extracts");
        expect(slurp(out / "x.txt") == "old", "rename leaves the existing file alone");
        expect(slurp(out / "x (2).txt") == "new", "rename writes the second copy");
        expect(ran.value().renamed == 1, "rename is counted");
        // A third pass must pick the next ordinal instead of overwriting " (2)".
        auto again = extract(archive, out, Mode::Here, Policy::Rename);
        expect(static_cast<bool>(again), "rename extracts twice");
        expect(slurp(out / "x (3).txt") == "new", "rename picks the next free ordinal");
    }
    {
        // Entry time older than the file on disk: keep-newer skips.
        build_archive(dir / "older.zip", Format::Zip, {file_entry("x.txt", "new", now - 3600)});
        const fs::path out = dir / "policy_newer_skip";
        prepare(out);
        auto ran = extract(dir / "older.zip", out, Mode::Here, Policy::KeepNewer);
        expect(static_cast<bool>(ran), "keep-newer extracts");
        expect(slurp(out / "x.txt") == "old", "keep-newer keeps the newer file on disk");
        expect(ran.value().skipped == 1, "keep-newer skip is counted");
    }
    {
        // Entry time newer than the file on disk: keep-newer replaces.
        build_archive(dir / "newer.zip", Format::Zip, {file_entry("x.txt", "new", now + 3600)});
        const fs::path out = dir / "policy_newer_write";
        prepare(out);
        auto ran = extract(dir / "newer.zip", out, Mode::Here, Policy::KeepNewer);
        expect(static_cast<bool>(ran), "keep-newer extract replaces");
        expect(slurp(out / "x.txt") == "new", "keep-newer replaces an older file");
        expect(ran.value().replaced == 1, "keep-newer replace is counted");
    }
    {
        // Ask with a live asker: first answer carries apply-to-all, second must not ask.
        const fs::path out = dir / "policy_ask_all";
        prepare(out);
        int asked = 0;
        auto asker = [&asked](const az::extract::Conflict &conflict) {
            ++asked;
            expect(conflict.entry == "x.txt" || conflict.entry == "y.txt", "asker sees the entry name");
            expect(!conflict.target.empty(), "asker sees the target path");
            return az::extract::Answer{.policy = Policy::Rename, .apply_to_all = true};
        };
        auto ran = extract(dir / "conflict2.zip", out, Mode::Here, Policy::Ask, asker);
        expect(static_cast<bool>(ran), "ask policy extracts");
        expect(asked == 1, "apply-to-all stops further questions");
        expect(slurp(out / "x (2).txt") == "new" && slurp(out / "y (2).txt") == "new",
               "apply-to-all answer governs the rest of the task");
        expect(ran.value().renamed == 2, "both rename answers are counted");
    }
    {
        // Ask with nobody to answer: skip with one warning, never block.
        const fs::path out = dir / "policy_ask_none";
        prepare(out);
        auto ran = extract(archive, out, Mode::Here, Policy::Ask);
        expect(static_cast<bool>(ran), "ask without an asker still completes");
        expect(slurp(out / "x.txt") == "old", "no-asker fallback skips");
        expect(ran.value().skipped == 1, "no-asker skip is counted");
    }
    {
        // Output timestamps come from the entry, not from now.
        build_archive(dir / "stamped.zip", Format::Zip, {file_entry("s.txt", "s", 1600000000)});
        const fs::path out = dir / "stamped_out";
        auto ran = extract(dir / "stamped.zip", out, Mode::Here, Policy::Overwrite);
        expect(static_cast<bool>(ran), "stamped archive extracts");
        std::error_code ec;
        const auto write_time = fs::last_write_time(out / "s.txt", ec);
        expect(!ec, "stamped file has a timestamp");
        if (!ec) {
            const auto offset = fs::file_time_type::clock::now().time_since_epoch() -
                                std::chrono::system_clock::now().time_since_epoch();
            const auto unix_time = std::chrono::duration_cast<std::chrono::seconds>(write_time.time_since_epoch() - offset).count();
            // The file-clock/system-clock offset is sampled around the call, so a
            // one-second rounding wobble is expected; the value must still be the entry's.
            const auto delta = unix_time > 1600000000 ? unix_time - 1600000000 : 1600000000 - unix_time;
            expect(delta <= 2, "entry mtime is applied to the extracted file");
        }
    }
}

void test_control(const fs::path &dir) {
    std::string big(std::size_t{2} * 1024U * 1024U, 'x');
    const fs::path archive = dir / "big.zip";
    build_archive(archive, Format::Zip,
                  {file_entry("one.bin", big), file_entry("two.bin", big), file_entry("three.bin", big),
                   file_entry("four.bin", big)});

    {
        const fs::path out = dir / "cancel_pre";
        az::extract::Control control;
        control.cancel();
        auto ran = extract(archive, out, Mode::Here, Policy::Overwrite, {}, &control);
        expect(static_cast<bool>(ran), "cancel before start is not an error");
        expect(ran.value().cancelled, "cancel before start is reported");
        expect(ran.value().extracted == 0, "cancel before start writes nothing");
        expect(control.is_cancelled(), "control acknowledges the cancel");
    }
    {
        // Cancel from the first progress event: deterministic, no timing race.
        const fs::path out = dir / "cancel_mid";
        az::extract::Control control;
        az::EventStream events;
        std::atomic<bool> requested{false};
        auto started = std::chrono::steady_clock::now();
        auto subscription = events.subscribe([&](const az::AzEvent &event) {
            if (event.kind == az::AzEventKind::Progress && !requested.exchange(true)) {
                started = std::chrono::steady_clock::now();
                control.cancel();
            }
        });
        auto ran = extract(archive, out, Mode::Here, Policy::Overwrite, {}, &control, &events);
        const auto elapsed = std::chrono::steady_clock::now() - started;
        expect(static_cast<bool>(ran), "cancel mid-run is not an error");
        expect(requested.load(), "progress events reached the subscriber");
        expect(ran.value().cancelled, "mid-run cancel is reported");
        expect(ran.value().extracted == 1, "the entry in flight finished, the rest did not start");
        expect(elapsed < std::chrono::seconds(1), "cancel is observed inside the 1 s budget");
    }
    {
        // Pause before start, then resume from another thread.
        const fs::path out = dir / "pause_resume";
        az::extract::Control control;
        control.pause();
        std::atomic<bool> ran_flag{false};
        Report report;
        auto worker = std::thread([&] {
            auto ran = extract(archive, out, Mode::Here, Policy::Overwrite, {}, &control);
            ran_flag = true;
            if (ran) {
                report = ran.value();
            }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        expect(!ran_flag.load(), "a paused task does not finish");
        expect(!fs::exists(out / "one.bin"), "a paused task writes no bytes");
        control.resume();
        worker.join();
        expect(ran_flag.load(), "resume releases the task");
        expect(report.extracted == 4 && !report.cancelled, "resume completes every entry");
    }
    {
        // Cancel while paused: the paused worker must wake and stop inside the budget.
        const fs::path out = dir / "cancel_paused";
        az::extract::Control control;
        control.pause();
        auto worker = std::thread([&] {
            auto ran = extract(archive, out, Mode::Here, Policy::Overwrite, {}, &control);
            static_cast<void>(ran);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        const auto asked = std::chrono::steady_clock::now();
        control.cancel();
        worker.join();
        const auto elapsed = std::chrono::steady_clock::now() - asked;
        expect(elapsed < std::chrono::seconds(1), "cancel wakes a paused task inside the 1 s budget");
        expect(control.is_cancelled(), "paused task acknowledges the cancel");
    }
}

void test_recovery(const fs::path &dir) {
    const std::string marker = "CORRUPTME-";
    std::string payload;
    for (int i = 0; i < 64; ++i) {
        payload += marker;
    }
    const fs::path archive = dir / "damaged.zip";
    // Stored on purpose: the test patches the payload bytes in place, which only makes a
    // readable CRC mismatch when the bytes are not deflated.
    build_archive(archive, Format::Zip,
                  {file_entry("ok1.txt", "alpha"),
                   file_entry("bad.txt", payload),
                   file_entry("ok2.txt", "omega")},
                  "store");

    // Flip one payload byte of the middle entry so its CRC no longer matches.
    std::string bytes = slurp(archive);
    const std::size_t at = bytes.find(marker);
    expect(at != std::string::npos, "the marker is present in the stored payload");
    if (at != std::string::npos) {
        bytes[at + 5] = static_cast<char>(bytes[at + 5] ^ 0x5A);
        spit(archive, bytes);
    }

    const fs::path out = dir / "damaged_out";
    auto ran = extract(archive, out, Mode::Here, Policy::Overwrite);
    expect(static_cast<bool>(ran), "a damaged entry does not fail the task");
    if (ran) {
        expect(ran.value().partial(), "the report says it is partial");
        expect(ran.value().failed == 1, "exactly one entry failed");
        const bool named = !ran.value().failures.empty() && ran.value().failures.front().entry == "bad.txt";
        expect(named, "the failing entry is named");
        expect(named && ran.value().failures.front().code == AzErrorCode::FormatCorrupt,
               "a broken payload reports format-corrupt");
    }
    expect(slurp(out / "ok1.txt") == "alpha", "entries before the damage still land");
    expect(slurp(out / "ok2.txt") == "omega", "entries after the damage still land");
    expect(!fs::exists(out / "bad.txt"), "the half-written file is removed");
}

void test_safety(const fs::path &dir) {
    // The writer now sanitises names (T2.2), so build a legal same-length name and patch
    // its bytes in both the local header and the central directory to "../evil.txt".
    build_archive(dir / "escape.zip", Format::Zip, {file_entry("aa/evil.txt", "boom")});
    {
        std::string bytes = slurp(dir / "escape.zip");
        std::size_t at = bytes.find("aa/evil.txt");
        while (at != std::string::npos) {
            bytes.replace(at, 11, "../evil.txt");
            at = bytes.find("aa/evil.txt", at + 1);
        }
        spit(dir / "escape.zip", bytes);
    }
    // The writer refuses a leading '/', so build a legal name and patch its first byte:
    // both the local header and the central-directory copy must say "/abs.txt".
    build_archive(dir / "absolute.zip", Format::Zip, {file_entry("xabs.txt", "boom")});
    {
        std::string bytes = slurp(dir / "absolute.zip");
        std::size_t at = bytes.find("xabs.txt");
        while (at != std::string::npos) {
            bytes[at] = '/';
            at = bytes.find("xabs.txt", at + 1);
        }
        spit(dir / "absolute.zip", bytes);
    }
    build_archive(dir / "links.zip", Format::Zip,
                  {link_entry("link_out", "../../outside.txt"),
                   link_entry("link_in", "inner/target.txt")});

    {
        const fs::path out = dir / "escape_out";
        auto ran = extract(dir / "escape.zip", out, Mode::Here, Policy::Overwrite);
        expect(static_cast<bool>(ran), "escaping name does not fail the task");
        expect(!fs::exists(dir / "evil.txt"), "a traversal name writes nothing above the root");
        if (ran) {
            expect(ran.value().failed == 1, "the traversal entry is refused");
            expect(!ran.value().failures.empty() && ran.value().failures.front().code == AzErrorCode::PathEscapeDetected,
                   "the traversal refusal carries path-escape-detected");
        }
    }
    {
        const fs::path out = dir / "absolute_out";
        auto ran = extract(dir / "absolute.zip", out, Mode::Here, Policy::Overwrite);
        expect(static_cast<bool>(ran), "absolute name does not fail the task");
        if (ran) {
            expect(ran.value().failed == 1, "the absolute entry is refused");
        }
    }
    {
        const fs::path out = dir / "links_out";
        fs::create_directories(out / "inner");
        auto ran = extract(dir / "links.zip", out, Mode::Here, Policy::Overwrite);
        expect(static_cast<bool>(ran), "symlink archive does not fail the task");
        expect(!fs::exists(dir / "outside.txt"), "an escaping symlink is never created");
        if (ran) {
            expect(ran.value().failed >= 1, "the escaping symlink is refused");
            expect(std::any_of(ran.value().failures.begin(), ran.value().failures.end(), [](const az::extract::Failure &failure) {
                       return failure.entry == "link_out" && failure.code == AzErrorCode::PathEscapeDetected;
                   }),
                   "the escaping symlink reports path-escape-detected");
        }
#ifndef _WIN32
        expect(fs::is_symlink(out / "link_in"), "an inner symlink is created on platforms that allow it");
#endif
    }
}

/// @brief Corpus descriptor for the external gate: layout mode, archive, output directory.
void write_interop_manifest(const fs::path &dir) {
    const std::vector<std::tuple<std::string, std::string, std::string>> cases = {
        {"smart", "single.zip", "smart_single"},
        {"smart", "multi.zip", "smart_multi"},
        {"smart", "multi.tar", "smart_tar"},
        {"named", "single.zip", "named_single"},
        {"flat", "single.zip", "flat_single"},
    };
    std::string text;
    for (const auto &[mode, archive, out] : cases) {
        text.append(mode).append("\t").append(archive).append("\t").append(out).append("\n");
    }
    spit(dir / "cases.txt", text);
}

/// @brief FR-EXT-09: a payload-only encrypted entry parks on NeedsPassword, then
/// continues with the answered SecureBuffer.
void test_password_prompt(const fs::path &dir) {
    const fs::path archive = dir / "password.zip";
    auto secret = std::make_shared<az::SecureBuffer>("t56-secret");
    build_archive(archive, Format::Zip,
                  {file_entry("secret.txt", "classified payload", 1700000000), },
                  {}, secret.get());

    az::EventStream events;
    std::vector<az::AzEvent> seen;
    auto subscription = events.subscribe([&seen](const az::AzEvent &event) { seen.push_back(event); });
    az::interact::Gate gate(&events, 56);
    std::thread host([&gate, secret] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (gate.pending() == 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        const auto ids = gate.pending_ids();
        if (!ids.empty()) {
            (void)gate.answer(ids.front(),
                              az::interact::Answer{.kind = az::interact::AnswerKind::Password,
                                                   .secret = secret});
        }
    });
    auto report = extract(archive, dir / "password_out", Mode::Here, Policy::Overwrite, {}, nullptr,
                          &events, &gate);
    host.join();

    expect(static_cast<bool>(report), "password prompt extraction completes");
    expect(report && report.value().failed == 0, "the answered entry lands");
    expect(slurp(dir / "password_out" / "secret.txt") == "classified payload",
           "the decrypted payload is byte-identical");
    bool saw_prompt = false;
    for (const auto &event : seen) {
        if (event.kind == az::AzEventKind::NeedsPassword) {
            saw_prompt = true;
            expect(event.item == "secret.txt", "the prompt names the encrypted entry");
            expect(event.target.empty(), "a password prompt carries no destination");
        }
        expect(event.message.find("t56-secret") == std::string::npos,
               "no event text leaks the secret");
    }
    expect(saw_prompt, "NeedsPassword was emitted before the entry could be opened");
}

/// @brief TASK.md T5.7: `Options::selection` lands only the named entries, and a
/// directory name selects its whole subtree (what drag-out from the GUI sends).
void test_selection(const fs::path &dir) {
    const fs::path archive = dir / "selection.zip";
    build_archive(archive, Format::Zip,
                  {dir_entry("docs"), file_entry("docs/a.txt", "alpha"),
                   file_entry("docs/sub/b.txt", "beta"), file_entry("other.txt", "gamma")});

    // One file: exactly that entry, and no root wrapper sneaks in around it.
    az::extract::Request single;
    single.archive = archive.string();
    single.options.mode = Mode::Here;
    single.options.policy = Policy::Overwrite;
    single.options.out_dir = (dir / "selection_file").string();
    single.options.selection = {"docs/a.txt"};
    single.task_id = 11;
    auto single_report = az::extract::run(single);
    expect(static_cast<bool>(single_report), "selection extraction completes");
    expect(slurp(dir / "selection_file" / "docs" / "a.txt") == "alpha",
           "the selected file lands");
    expect(single_report && single_report.value().extracted == 1,
           "only the selected file is written");
    expect(!fs::exists(dir / "selection_file" / "docs" / "sub" / "b.txt"),
           "a sibling under the same directory is left alone");
    expect(!fs::exists(dir / "selection_file" / "other.txt"),
           "an unrelated top-level entry is left alone");

    // A directory name brings its subtree along.
    az::extract::Request subtree;
    subtree.archive = archive.string();
    subtree.options.mode = Mode::Here;
    subtree.options.policy = Policy::Overwrite;
    subtree.options.out_dir = (dir / "selection_dir").string();
    subtree.options.selection = {"docs"};
    subtree.task_id = 12;
    auto subtree_report = az::extract::run(subtree);
    expect(static_cast<bool>(subtree_report), "subtree extraction completes");
    expect(slurp(dir / "selection_dir" / "docs" / "a.txt") == "alpha",
           "the subtree file lands");
    expect(slurp(dir / "selection_dir" / "docs" / "sub" / "b.txt") == "beta",
           "a nested subtree file lands");
    expect(!fs::exists(dir / "selection_dir" / "other.txt"),
           "a directory selection excludes unrelated roots");
    expect(subtree_report && subtree_report.value().extracted == 3,
           "the directory record and its two files are written");
}

}  // namespace

auto main() -> int {
    try {
        az::codec::register_builtins();
        az::codec::register_thirdparty();
        az::codec::register_lzma();
        az::format::register_builtin_containers();

        const fs::path dir = work_dir();
        test_layouts(dir);
        test_overwrite_matrix(dir);
        test_control(dir);
        test_password_prompt(dir);
        test_recovery(dir);
        test_safety(dir);
        test_selection(dir);
        write_interop_manifest(dir);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", e.what());
        ++g_failures;
    } catch (...) {
        std::fprintf(stderr, "FAIL: unexpected non-standard exception\n");
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d extraction test(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_extract: all extraction checks passed\n");
    return 0;
}
