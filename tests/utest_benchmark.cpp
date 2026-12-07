/// @file tests/utest_benchmark.cpp
/// @brief Benchmark tool tests (TASK.md T1.15, FR-TOOL-01).
///
/// What is pinned here:
///  - the three blocks behave as their names say (compressible shrinks, incompressible
///    stays at ~1.0, mixed sits between them), so a codec wired into the wrong direction
///    or a corpus generator that lost its entropy is caught;
///  - chunking is fixed, so the packed byte count must be identical across thread counts --
///    that is the pipeline determinism check, and it fails loudly if results are collected
///    out of order or a chunk is dropped;
///  - the export is machine-readable: the JSON/CSV fixtures left in the interop directory
///    are parsed by an independent Python run in `check_tools_interop`;
///  - bad requests (unknown codec, out-of-range level, zero rounds/block) are refused with
///    the right codes instead of silently running something else.

#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "az/engine.h"
#include "az/events.h"
#include "az/tools/benchmark.h"

#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

namespace {

namespace fs = std::filesystem;
using az::AzErrorCode;
using az::AzEvent;
using az::AzEventKind;
using az::tools::BenchmarkReport;
using az::tools::BenchmarkRequest;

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

void write_text(const fs::path &path, const std::string &text) {
    std::ofstream stream(path, std::ios::binary);
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
}

auto run(std::uint64_t block, int threads, int rounds, const std::string &codec = "deflate")
    -> az::Result<BenchmarkReport> {
    BenchmarkRequest request;
    request.codec = codec;
    request.level = 5;
    request.threads = threads;
    request.block_bytes = static_cast<std::size_t>(block);
    request.rounds = rounds;
    request.task_id = 41;
    return az::tools::benchmark(request);
}

void test_shapes(const fs::path &dir) {
    constexpr std::uint64_t kBlock = 2 * 1024 * 1024;
    auto report = run(kBlock, 1, 1);
    expect(static_cast<bool>(report), "a default benchmark run succeeds");
    if (!report) {
        return;
    }
    const BenchmarkReport &value = report.value();
    expect(value.ok(), "the report covers all three blocks");
    expect(value.blocks.size() == 3, "three corpus rows");
    expect(value.threads == 1, "the thread count is echoed");
    expect(value.chunk_bytes == az::tools::chunk_bytes(), "the fixed chunk size is reported");
    expect(value.input_bytes == 3 * kBlock, "every block contributes its full size");
    expect(value.compress_mbps > 0.0 && value.decompress_mbps > 0.0, "both directions produced a rate");
    if (value.blocks.size() != 3) {
        return;
    }
    const auto &compressible = value.blocks[0];
    const auto &incompressible = value.blocks[1];
    const auto &mixed = value.blocks[2];
    expect(compressible.name == "compressible" && incompressible.name == "incompressible" && mixed.name == "mixed",
           "block names are the stable slugs");
    expect(compressible.packed_bytes > 0 && incompressible.packed_bytes > 0 && mixed.packed_bytes > 0,
           "every block produced compressed bytes");
    expect(compressible.ratio < 0.8, "the text block compresses");
    expect(incompressible.ratio > 0.95 && incompressible.ratio < 1.1, "random bytes neither compress nor vanish");
    expect(mixed.ratio > compressible.ratio && mixed.ratio < incompressible.ratio,
           "the mixed block lands between the other two");
    expect(compressible.compress_seconds > 0.0 && compressible.decompress_seconds > 0.0, "timings are recorded");
}

void test_thread_determinism() {
    constexpr std::uint64_t kBlock = 2 * 1024 * 1024;
    auto serial = run(kBlock, 1, 1);
    auto parallel = run(kBlock, 4, 1);
    expect(static_cast<bool>(serial) && static_cast<bool>(parallel), "both thread counts run");
    if (!serial || !parallel) {
        return;
    }
    expect(parallel.value().threads == 4, "the requested thread count is used");
    const auto &a = serial.value().blocks;
    const auto &b = parallel.value().blocks;
    expect(a.size() == b.size(), "same number of rows");
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) {
        expect(a[i].packed_bytes == b[i].packed_bytes,
               "chunking is fixed, so packed bytes must not depend on the thread count (" + a[i].name + ")");
        expect(a[i].input_bytes == b[i].input_bytes, "same input per block");
    }
    expect(serial.value().input_bytes == parallel.value().input_bytes, "totals agree across thread counts");
}

void test_export(const fs::path &dir) {
    constexpr std::uint64_t kBlock = 1024 * 1024;
    auto report = run(kBlock, 2, 1);
    expect(static_cast<bool>(report), "the export run succeeds");
    if (!report) {
        return;
    }
    const std::string json = az::tools::to_json(report.value());
    expect(!json.empty() && json.front() == '{' && json.back() == '}', "JSON is one object");
    expect(json.find("\"codec\":\"deflate\"") != std::string::npos, "JSON names the codec");
    expect(json.find("\"compressible\"") != std::string::npos, "JSON lists the blocks");
    expect(json.find("\"decompress_mbps\"") != std::string::npos, "JSON carries both rates");
    expect(json.find('\n') == std::string::npos, "JSON is a single line");

    const std::string csv = az::tools::to_csv(report.value());
    std::size_t lines = 0;
    for (const char character : csv) {
        lines += character == '\n' ? 1 : 0;
    }
    expect(lines == 5, "CSV is header + three blocks + total");
    expect(csv.find("block,input_bytes,packed_bytes,ratio,compress_mbps") == 0, "CSV starts with its header");

    write_text(dir / "benchmark.json", json);
    write_text(dir / "benchmark.csv", csv);
}

void test_events_and_cancel() {
    constexpr std::uint64_t kBlock = 256 * 1024;
    az::EventStream stream;
    int started = 0;
    int progress = 0;
    int finished = 0;
    const auto subscription = stream.subscribe([&](const AzEvent &event) {
        started += event.kind == AzEventKind::Started ? 1 : 0;
        progress += event.kind == AzEventKind::Progress ? 1 : 0;
        finished += event.kind == AzEventKind::Finished ? 1 : 0;
    });
    BenchmarkRequest request;
    request.block_bytes = static_cast<std::size_t>(kBlock);
    request.rounds = 1;
    request.threads = 1;
    request.events = &stream;
    request.task_id = 42;
    auto report = az::tools::benchmark(request);
    expect(static_cast<bool>(report), "the event run succeeds");
    expect(started == 1 && progress == 3 && finished == 1, "Started, one Progress per block, Finished");

    az::EventStream cancel_stream;
    int cancelled_events = 0;
    const auto cancel_subscription = cancel_stream.subscribe([&](const AzEvent &event) {
        cancelled_events += event.kind == AzEventKind::Cancelled ? 1 : 0;
    });
    az::extract::Control control;
    control.cancel();
    BenchmarkRequest cancelled_request = request;
    cancelled_request.events = &cancel_stream;
    cancelled_request.control = &control;
    auto cancelled = az::tools::benchmark(cancelled_request);
    expect(static_cast<bool>(cancelled), "a cancelled run still returns a report");
    if (cancelled) {
        expect(cancelled.value().cancelled, "the report says it was cancelled");
        expect(!cancelled.value().ok(), "a cancelled run is not complete");
        expect(cancelled.value().blocks.empty(), "nothing was timed after the cancel");
    }
    expect(cancelled_events == 1, "exactly one Cancelled event");
}

void test_refusals() {
    BenchmarkRequest request;
    request.block_bytes = 64 * 1024;
    request.rounds = 1;
    request.codec = "nope";
    auto unknown = az::tools::benchmark(request);
    expect(!unknown && unknown.error().code == AzErrorCode::FormatUnsupported, "an unknown codec is refused");

    request.codec = "deflate";
    request.level = 99;
    auto level = az::tools::benchmark(request);
    expect(!level && level.error().code == AzErrorCode::JobspecInvalid, "an out-of-range level is refused");

    request.level = 5;
    request.rounds = 0;
    auto rounds = az::tools::benchmark(request);
    expect(!rounds && rounds.error().code == AzErrorCode::JobspecInvalid, "zero rounds is refused");

    request.rounds = 1;
    request.block_bytes = 0;
    auto block = az::tools::benchmark(request);
    expect(!block && block.error().code == AzErrorCode::JobspecInvalid, "a zero block size is refused");
}

void test_bzip2() {
    auto report = run(256 * 1024, 1, 1, "bzip2");
    expect(static_cast<bool>(report), "the benchmark runs through a second codec");
    if (report) {
        expect(report.value().codec == "bzip2", "the codec slug is echoed");
        expect(report.value().ok(), "bzip2 covers all three blocks");
        if (report.value().blocks.size() == 3) {
            expect(report.value().blocks[0].ratio < report.value().blocks[1].ratio, "bzip2 compresses the text block");
        }
    }
}

}  // namespace

int main() {
    az::engine_init();
    try {
        const fs::path dir = work_dir();
        test_shapes(dir);
        test_thread_determinism();
        test_export(dir);
        test_events_and_cancel();
        test_refusals();
        test_bzip2();
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d benchmark assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_benchmark: all assertions passed\n");
    return 0;
}
