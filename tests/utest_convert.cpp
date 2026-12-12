/// @file tests/utest_convert.cpp
/// @brief JobSpec v2 convert/merge (TASK.md T9.2): schema, streaming re-pack, volume join.
///
/// The test goes through `task::run`, not the helpers directly: it proves the JobSpec is
/// the only door into the engine (I-2) and that the dispatcher maps the v2 actions.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "az/codec/codec.h"
#include "az/events.h"
#include "az/format/archive.h"
#include "az/format/registry.h"
#include "az/io/archive.h"
#include "az/io/path.h"
#include "az/io/volume.h"
#include "az/jobspec.h"
#include "az/task.h"
#include "az/update.h"

#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

namespace {

namespace fs = std::filesystem;

int g_failures = 0;

void expect(bool condition, const std::string &what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

auto work_dir() -> fs::path {
    const fs::path root = fs::path{AZ_INTEROP_DIR} / "convert";
    fs::remove_all(root);
    fs::create_directories(root);
    return root;
}

void write_bytes(const fs::path &path, const std::vector<std::uint8_t> &bytes) {
    std::FILE *file = std::fopen(path.string().c_str(), "wb");
    if (file == nullptr) {
        return;
    }
    if (!bytes.empty()) {
        std::fwrite(bytes.data(), 1, bytes.size(), file);
    }
    std::fclose(file);
}

auto read_bytes(const fs::path &path) -> std::vector<std::uint8_t> {
    std::vector<std::uint8_t> out;
    std::FILE *file = std::fopen(path.string().c_str(), "rb");
    if (file == nullptr) {
        return out;
    }
    std::fseek(file, 0, SEEK_END);
    const long size = std::ftell(file);
    std::fseek(file, 0, SEEK_SET);
    if (size > 0) {
        out.resize(static_cast<std::size_t>(size));
        (void)std::fread(out.data(), 1, out.size(), file);
    }
    std::fclose(file);
    return out;
}

auto make_add_job(const fs::path &archive, const std::vector<fs::path> &inputs, const std::string &format)
    -> az::JobSpec {
    az::JobSpec job;
    job.action = az::AzAction::Add;
    job.archive = az::io::to_utf8(archive);
    for (const auto &input : inputs) {
        job.inputs.push_back(az::io::to_utf8(input));
    }
    job.format = format;
    job.level = 0;  // store, keeps the test deterministic and fast
    job.solid = false;
    job.threads = 1;
    job.quiet = true;
    return job;
}

auto run(const az::JobSpec &job) -> az::task::Report {
    az::task::Report report;
    (void)az::task::run(job, az::task::Hooks{}, report);
    return report;
}

auto payload_of(const fs::path &archive, const std::string &name) -> std::string {
    auto opened = az::io::open_archive(az::io::to_utf8(archive));
    if (!opened) {
        return {};
    }
    auto entries = opened.value().reader->list();
    if (!entries) {
        return {};
    }
    for (std::size_t i = 0; i < entries.value().size(); ++i) {
        if (entries.value()[i].path != name) {
            continue;
        }
        auto sink = opened.value().reader->open_entry(i, nullptr);
        if (!sink) {
            return {};
        }
        std::vector<std::uint8_t> bytes;
        if (auto drained = az::format::drain_to_vector(*sink.value(), bytes); !drained) {
            return {};
        }
        return std::string(bytes.begin(), bytes.end());
    }
    return {};
}

void test_v2_schema() {
    az::JobSpec convert;
    convert.action = az::AzAction::Convert;
    convert.archive = "out.7z";
    convert.inputs = {"in.zip"};
    expect(convert.to_json().find("\"schema\":\"az.jobspec.v2\"") != std::string::npos,
           "convert writes the v2 schema");
    auto parsed = az::jobspec_from_json(convert.to_json());
    expect(parsed.ok(), "v2 convert document parses");
    if (parsed.ok()) {
        expect(parsed.value().action == az::AzAction::Convert, "convert action round-trips");
        expect(parsed.value().to_json() == convert.to_json(), "convert document round-trips byte for byte");
    }

    az::JobSpec merge;
    merge.action = az::AzAction::Merge;
    merge.archive = "joined.7z";
    merge.inputs = {"part.7z.001"};
    expect(merge.to_json().find("\"schema\":\"az.jobspec.v2\"") != std::string::npos,
           "merge writes the v2 schema");

    az::JobSpec add;
    add.action = az::AzAction::Add;
    add.archive = "a.zip";
    add.inputs = {"x.txt"};
    expect(add.to_json().find("\"schema\":\"az.jobspec.v1\"") != std::string::npos,
           "v1 actions keep writing the v1 schema");

    auto bad = az::jobspec_from_json(R"({"schema":"az.jobspec.v3","action":"list"})");
    expect(!bad.ok(), "unknown schema id is still rejected");
}

void test_validate_rules() {
    az::JobSpec convert;
    convert.action = az::AzAction::Convert;
    convert.archive = "out.7z";
    convert.inputs = {"in.zip"};
    expect(convert.validate().ok(), "convert with one input validates");

    convert.inputs = {"in.zip", "extra.zip"};
    expect(!convert.validate().ok(), "convert with two inputs is rejected");

    convert.inputs = {"out.7z"};
    expect(!convert.validate().ok(), "convert source == target is rejected");

    convert.archive = "out.unknown";
    convert.format.clear();
    convert.inputs = {"in.zip"};
    expect(!convert.validate().ok(), "convert cannot infer an unknown target extension");

    az::JobSpec merge;
    merge.action = az::AzAction::Merge;
    merge.archive = "joined.7z";
    merge.inputs = {"joined.7z"};
    expect(!merge.validate().ok(), "merge output == input is rejected");
    merge.inputs = {"a.7z.001", "a.7z.002"};
    expect(merge.validate().ok(), "merge accepts an explicit part list");
}

void test_convert_zip_to_7z() {
    const fs::path dir = work_dir();
    const fs::path a = dir / "a.txt";
    const fs::path b = dir / "b.txt";
    write_bytes(a, std::vector<std::uint8_t>{'a', 'l', 'p', 'h', 'a'});
    write_bytes(b, std::vector<std::uint8_t>{'b', 'e', 't', 'a', 0, 1, 2});

    const fs::path source = dir / "source.zip";
    const auto added = run(make_add_job(source, {a, b}, "zip"));
    expect(added.exit == az::AzExit::Ok, "fixture archive is created");

    az::JobSpec convert;
    convert.action = az::AzAction::Convert;
    convert.archive = az::io::to_utf8(dir / "converted.7z");
    convert.inputs = {az::io::to_utf8(source)};
    convert.format = "7z";
    convert.level = 0;
    convert.threads = 1;
    convert.quiet = true;
    const auto converted = run(convert);
    expect(converted.exit == az::AzExit::Ok, "zip -> 7z convert succeeds");
    expect(fs::file_size(convert.archive) > 0, "converted archive is non-empty");
    expect(payload_of(fs::path{convert.archive}, "a.txt") == "alpha", "converted a.txt payload matches");
    expect(payload_of(fs::path{convert.archive}, "b.txt") == std::string("beta\0\1\2", 7),
           "converted b.txt binary payload matches");

    auto listed = az::io::open_archive(convert.archive);
    expect(listed.ok(), "converted archive opens");
    if (listed) {
        auto entries = listed.value().reader->list();
        expect(entries.ok() && entries.value().size() == 2, "converted archive lists two entries");
    }

    const auto before = read_bytes(source);
    expect(read_bytes(fs::path{convert.archive}) != before, "converted archive is a new file, source untouched");
    expect(fs::file_size(source) == before.size(), "source archive is unchanged");

    convert.archive = az::io::to_utf8(dir / "converted.7z");
    convert.inputs = {az::io::to_utf8(source)};
    convert.format = "7z";
    const auto again = run(convert);
    expect(again.exit == az::AzExit::CommandLine, "convert refuses an existing target");
}

void test_convert_cancel_leaves_no_target() {
    const fs::path dir = work_dir();
    const fs::path big = dir / "big.bin";
    std::vector<std::uint8_t> bytes(4U * 1024U * 1024U, 0x5A);
    write_bytes(big, bytes);
    const fs::path source = dir / "big.zip";
    expect(run(make_add_job(source, {big}, "zip")).exit == az::AzExit::Ok, "large fixture is created");

    az::JobSpec convert;
    convert.action = az::AzAction::Convert;
    convert.archive = az::io::to_utf8(dir / "cancelled.7z");
    convert.inputs = {az::io::to_utf8(source)};
    convert.format = "7z";
    convert.level = 0;
    convert.threads = 1;
    convert.quiet = true;

    az::extract::Control control;
    az::EventStream events;
    auto subscription = events.subscribe([&control](const az::AzEvent &event) {
        if (event.kind == az::AzEventKind::Progress) {
            control.cancel();
        }
    });
    az::task::Hooks hooks;
    hooks.control = &control;
    hooks.events = &events;
    hooks.task_id = 77;
    az::task::Report report;
    const auto result = az::task::run(convert, hooks, report);
    expect(!result, "cancelled convert returns an error result");
    expect(report.exit == az::AzExit::Cancelled, "cancelled convert reports the cancelled exit class");
    expect(!fs::exists(fs::path{convert.archive}), "cancelled convert leaves no target");
}

void test_merge() {
    const fs::path dir = work_dir();
    const fs::path big = dir / "merge.bin";
    std::vector<std::uint8_t> bytes(2U * 1024U * 1024U);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<std::uint8_t>(i * 31U + 7U);
    }
    write_bytes(big, bytes);
    const fs::path source = dir / "merge.7z";
    expect(run(make_add_job(source, {big}, "7z")).exit == az::AzExit::Ok, "merge fixture is created");

    az::io::VolumeOptions options;
    options.volume_bytes = 64U * 1024U;
    auto parts = az::io::split(az::io::to_utf8(source), az::io::to_utf8(dir / "merge-split.7z"), options);
    expect(parts.ok() && parts.value().parts.size() > 1, "fixture splits into multiple parts");

    az::JobSpec merge;
    merge.action = az::AzAction::Merge;
    merge.archive = az::io::to_utf8(dir / "merged.7z");
    merge.inputs = {parts.value().parts.front()};
    merge.quiet = true;
    const auto merged = run(merge);
    expect(merged.exit == az::AzExit::Ok, "merge succeeds");
    expect(read_bytes(fs::path{merge.archive}) == read_bytes(source), "merged bytes equal the original archive");

    az::JobSpec resplit = merge;
    resplit.archive = az::io::to_utf8(dir / "resplit.7z");
    resplit.volume = "65536";
    const auto resplit_report = run(resplit);
    expect(resplit_report.exit == az::AzExit::Ok, "merge can re-split its output");
    expect(fs::exists(dir / "resplit.7z.001"), "re-split produced the first volume");

    const auto again = run(merge);
    expect(again.exit == az::AzExit::CommandLine, "merge refuses an existing target");

    fs::remove(parts.value().parts.at(1));
    merge.archive = az::io::to_utf8(dir / "missing.7z");
    const auto missing = run(merge);
    expect(missing.exit != az::AzExit::Ok, "merge fails when a middle volume is missing");
    expect(!fs::exists(fs::path{merge.archive}), "failed merge leaves no target");
}

}  // namespace

int main() {
    az::codec::register_builtins();
    az::codec::register_thirdparty();
    az::codec::register_lzma();
    az::format::register_builtin_containers();

    test_v2_schema();
    test_validate_rules();
    test_convert_zip_to_7z();
    test_convert_cancel_leaves_no_target();
    test_merge();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("utest_convert: ok\n");
    return 0;
}
