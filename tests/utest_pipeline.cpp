/// @file tests/utest_pipeline.cpp
/// @brief Compression-pipeline tests: ordering, backpressure, error propagation and
///        the FR-CMP-13 prescan estimate (TASK.md T1.8, 01 §3.1).
///
/// The job pool is the engine room both container writers run on, so the assertions
/// here are the contract they rely on: results come back by submission order, the
/// uncollected window never exceeds threads × 2, worker failures surface through
/// take(), and the estimate report is deterministic on a fixed corpus.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "az/codec/codec.h"
#include "az/pipeline.h"

#ifndef AZ_REPO_ROOT
#define AZ_REPO_ROOT "."
#endif

namespace {

int g_failures = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 断言计数按本测试框架惯例集中一处

void expect(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

void test_order_preserved() {
    az::pipeline::JobPipeline<std::vector<uint8_t>> pool(4);
    std::vector<uint64_t> ids;
    for (unsigned i = 0; i < 64; ++i) {
        auto job = [i]() -> az::Result<std::vector<uint8_t>> {
            return az::Result<std::vector<uint8_t>>::success(std::vector<uint8_t>{static_cast<uint8_t>(i),
                                                                                  static_cast<uint8_t>(i >> 8)});
        };
        ids.push_back(pool.submit(std::move(job)));
    }
    expect(ids.front() == 0 && ids.back() == 63, "ids are submission-ordered");
    for (unsigned i = 0; i < ids.size(); ++i) {
        auto result = pool.take(ids[i]);
        expect(static_cast<bool>(result), "every job succeeds");
        if (result.ok()) {
            expect(result.value().size() == 2 && result.value()[0] == i && result.value()[1] == (i >> 8),
                   "results return in submission order");
        }
    }
}

void test_backpressure_window() {
    // Two workers, window 4: 20 slow jobs must never let the uncollected count pass 4.
    az::pipeline::JobPipeline<int> pool(2);
    expect(pool.window() == 4, "window is threads x 2");
    std::vector<uint64_t> ids;
    for (int i = 0; i < 20; ++i) {
        auto job = [i]() -> az::Result<int> {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return az::Result<int>::success(i);
        };
        ids.push_back(pool.submit(std::move(job)));
    }
    const auto stats = pool.stats();
    expect(stats.in_flight_peak <= pool.window(), "in-flight peak never exceeds the window");
    for (uint64_t id : ids) {
        auto result = pool.take(id);
        expect(static_cast<bool>(result), "slow jobs all complete");
    }
    expect(pool.stats().completed == 20, "completed count matches submissions");
}

void test_error_propagation() {
    az::pipeline::JobPipeline<int> pool(3);
    const uint64_t bad = pool.submit(
        []() -> az::Result<int> { return az::Result<int>::failure(az::make_error(az::AzErrorCode::FormatUnsupported, "boom")); });
    const uint64_t good = pool.submit([]() -> az::Result<int> { return az::Result<int>::success(7); });
    auto failed = pool.take(bad);
    expect(!failed.ok(), "worker failure surfaces through take()");
    if (!failed.ok()) {
        expect(failed.error().code == az::AzErrorCode::FormatUnsupported, "error code survives the pipeline");
        expect(failed.error().message == "boom", "error message survives the pipeline");
    }
    auto ok = pool.take(good);
    expect(ok.ok() && ok.value() == 7, "healthy job after a failing one");
}

void test_thrown_exception_becomes_failure() {
    az::pipeline::JobPipeline<int> pool(2);
    const uint64_t id = pool.submit(
        []() -> az::Result<int> { throw std::runtime_error("worker blew up"); });
    auto result = pool.take(id);
    expect(!result.ok(), "a thrown exception becomes a failure result");
}

/// @brief Fixed corpus for the estimate: deterministic content and sizes.
struct Corpus {
    std::vector<std::filesystem::path> files;
    uint64_t total = 0;
};

auto make_corpus(const char *tag) -> Corpus {
    const std::filesystem::path dir = std::filesystem::path{AZ_REPO_ROOT} / "build" / "utest_estimate" / tag;
    std::filesystem::create_directories(dir);
    Corpus corpus;
    const std::string unit = "AuroraZip estimate sample line with steady compressibility. ";
    for (int i = 0; i < 6; ++i) {
        const int times = i % 2 == 0 ? 300 : 60;
        std::string content;
        for (int k = 0; k < times; ++k) {
            content += unit;
        }
        const auto path = dir / ("sample_" + std::to_string(i) + ".txt");
        std::ofstream out(path, std::ios::binary);
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.close();
        corpus.files.push_back(path);
        corpus.total += content.size();
    }
    return corpus;
}

void test_estimate_deterministic() {
    const Corpus corpus = make_corpus("deflate");
    auto report = az::pipeline::estimate_size(corpus.files, "deflate", 5, 0, 4);
    expect(static_cast<bool>(report), "estimate runs on a readable corpus");
    if (report.ok()) {
        expect(report.value().input_bytes == corpus.total, "estimate walks the exact input size");
        expect(report.value().sampled_files >= 1 && report.value().sampled_files <= 6, "sample count bounded");
        expect(report.value().ratio > 0.0 && report.value().ratio < 1.0, "repetitive text compresses below 1.0");
        // memory hint = dict x threads x 1.2, rounded up (01 §3.1).
        const uint64_t expected_hint = (((16ULL << 20) * 4ULL * 12ULL) + 9ULL) / 10ULL;
        expect(report.value().memory_hint == expected_hint, "memory hint follows dict x threads x 1.2");
    }
    // Same corpus again: identical report (no hidden state).
    auto again = az::pipeline::estimate_size(corpus.files, "deflate", 5, 0, 4);
    expect(static_cast<bool>(again) && again.value().estimated_bytes == report.value().estimated_bytes,
           "estimate is deterministic");

    auto stored = az::pipeline::estimate_size(corpus.files, "store", 0, 0, 2);
    expect(static_cast<bool>(stored), "store estimate runs");
    if (stored.ok()) {
        expect(stored.value().estimated_bytes == corpus.total, "store reports ratio 1.0");
    }
    auto explicit_dict = az::pipeline::estimate_size(corpus.files, "bzip2", 5, 900ULL * 1024ULL * 1024ULL, 3);
    expect(static_cast<bool>(explicit_dict), "explicit dict accepted");
    if (explicit_dict.ok()) {
        const uint64_t hint = ((900ULL * 1024ULL * 1024ULL * 3ULL * 12ULL) + 9ULL) / 10ULL;
        expect(explicit_dict.value().memory_hint == hint, "explicit dict drives the memory hint");
    }
    auto missing = az::pipeline::estimate_size({std::filesystem::path{"definitely-not-here-9182.bin"}}, "deflate", 5, 0, 1);
    expect(!missing.ok(), "missing input file refused");
    auto unknown = az::pipeline::estimate_size(corpus.files, "rot13", 5, 0, 1);
    expect(!unknown.ok(), "unknown codec refused");
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    try {
        // The estimate samples through the codec registry; register the backends the
        // engine would wire (engine_init() is what production code calls).
        az::codec::register_builtins();
        az::codec::register_thirdparty();
        az::codec::register_lzma();
        test_order_preserved();
        test_backpressure_window();
        test_error_propagation();
        test_thrown_exception_becomes_failure();
        test_estimate_deterministic();
    } catch (const std::exception &e) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", e.what());
        ++g_failures;
    } catch (...) {
        std::fprintf(stderr, "FAIL: unexpected non-standard exception\n");
        ++g_failures;
    }
    if (g_failures == 0) {
        std::printf("utest_pipeline: all checks passed\n");
    }
    return g_failures;
}
