#pragma once

/// @file az/pipeline.h
/// @brief The compression-pipeline engine room (codespec/01-zipcore.md §3.1).
///
/// Two rules from the spec live here:
/// - Backpressure: the encode stage is a bounded queue whose depth is threads × 2, so
///   the I/O side cannot outrun compression and steady-state memory stays bounded
///   (NFR-PER ≤ 512 MB).
/// - Ordered delivery: workers finish out of order, but container packet streams must
///   be assembled in submission order, so results are collected by job id.
///
/// The pool is generic over the job result type `R`: the 7z writer submits block
/// encodes (folder metadata + packed streams), the zip writer submits entry encodes
/// (compressed bytes + crc). Codec selection happens inside the submitted callable,
/// which keeps this header free of codec and container knowledge (AGENTS.md §3.1
/// layering: the engine core never reaches into the format layer).

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "az/error.h"

namespace az::pipeline {

/// @brief Bounded job pool with ordered, by-id result collection.
///
/// Submission blocks while the number of jobs that have been submitted but not yet
/// collected reaches the window (threads × 2). That is the backpressure contract:
/// peak memory of the encode stage is window × per-job payload.
/// @tparam R Job result type carried through `Result<R>`.
template <typename R>
class JobPipeline final {
  public:
    /// @brief One unit of work; runs on a worker thread.
    using Job = std::function<Result<R>()>;

    /// @brief Start the worker pool.
    /// @param threads Worker count; 0 = hardware concurrency (01 §3.2 threads default).
    explicit JobPipeline(int threads) {
        unsigned count = threads > 0 ? static_cast<unsigned>(threads) : std::thread::hardware_concurrency();
        if (count == 0) {
            count = 1;  // unknown hardware: still correct, just serial
        }
        threads_ = static_cast<int>(count);
        window_ = static_cast<std::size_t>(threads_) * 2;  // spec: queue depth = threads × 2
        workers_.reserve(count);
        for (unsigned i = 0; i < count; ++i) {
            workers_.emplace_back([this] { worker_loop(); });
        }
    }

    /// @brief Drain any queued jobs, then join the workers.
    ~JobPipeline() {
        {
            std::lock_guard<std::mutex> guard(mutex_);
            shutdown_ = true;
        }
        queued_cv_.notify_all();
        for (std::thread &worker : workers_) {
            worker.join();
        }
    }

    JobPipeline(const JobPipeline &) = delete;
    auto operator=(const JobPipeline &) -> JobPipeline & = delete;

    /// @brief Queue one job; blocks while queued+running jobs fill the window.
    /// @param job Callable moved to a worker thread.
    /// @return Submission-order id for ready()/take().
    uint64_t submit(Job job) {
        std::unique_lock<std::mutex> lock(mutex_);
        window_cv_.wait(lock, [this] { return in_flight_ < window_ || shutdown_; });
        const uint64_t id = next_id_++;
        queue_.emplace_back(id, std::move(job));
        ++in_flight_;
        if (in_flight_ > in_flight_peak_) {
            in_flight_peak_ = in_flight_;
        }
        ++submitted_;
        queued_cv_.notify_one();
        return id;
    }

    /// @brief Non-blocking readiness probe.
    [[nodiscard]] bool ready(uint64_t id) const {
        std::lock_guard<std::mutex> guard(mutex_);
        return done_.find(id) != done_.end();
    }

    /// @brief Result of job @p id; blocks until that job completes, then frees the
    ///        stored result. A producer that submits more than `window()` jobs before
    ///        collecting must interleave take() calls, or collect completed prefixes
    ///        as the writers do -- the window bounds encode work, not result storage.
    [[nodiscard]] auto take(uint64_t id) -> Result<R> {
        std::unique_lock<std::mutex> lock(mutex_);
        done_cv_.wait(lock, [this, id] { return done_.find(id) != done_.end(); });
        auto node = done_.extract(id);
        lock.unlock();
        return std::move(node.mapped());
    }

    /// @brief Worker count this pool was constructed with (resolved).
    [[nodiscard]] int thread_count() const noexcept { return threads_; }

    /// @brief Uncollected-job window (threads × 2, 01 §3.1 backpressure).
    [[nodiscard]] std::size_t window() const noexcept { return window_; }

    /// @brief Counters for tests and diagnostics.
    struct Stats {
        uint64_t submitted = 0;
        uint64_t completed = 0;
        std::size_t in_flight_peak = 0;
    };
    [[nodiscard]] auto stats() const -> Stats {
        std::lock_guard<std::mutex> guard(mutex_);
        return Stats{submitted_, completed_, in_flight_peak_};
    }

  private:
    void worker_loop() {
        for (;;) {
            std::pair<uint64_t, Job> item;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                queued_cv_.wait(lock, [this] { return shutdown_ || !queue_.empty(); });
                if (queue_.empty()) {
                    return;  // shutdown with nothing pending
                }
                item = std::move(queue_.front());
                queue_.pop_front();
            }
            Result<R> result = Result<R>::failure(
                make_error(AzErrorCode::Unknown, "pipeline job failed before producing a result"));
            try {
                result = item.second();
            } catch (const std::exception &err) {
                result = Result<R>::failure(
                    make_error(AzErrorCode::Unknown, std::string{"pipeline job threw: "} + err.what()));
            } catch (...) {
                result = Result<R>::failure(make_error(AzErrorCode::Unknown, "pipeline job threw an unknown error"));
            }
            {
                std::lock_guard<std::mutex> guard(mutex_);
                done_.emplace(item.first, std::move(result));
                --in_flight_;  // backpressure frees its slot when the work is done
                ++completed_;
            }
            done_cv_.notify_all();
            window_cv_.notify_all();
        }
    }

    int threads_ = 1;
    std::size_t window_ = 2;
    mutable std::mutex mutex_;
    std::condition_variable queued_cv_;
    std::condition_variable done_cv_;
    std::condition_variable window_cv_;
    std::deque<std::pair<uint64_t, Job>> queue_;
    std::map<uint64_t, Result<R>> done_;
    std::vector<std::thread> workers_;
    uint64_t next_id_ = 0;
    uint64_t submitted_ = 0;
    uint64_t completed_ = 0;
    std::size_t in_flight_ = 0;
    std::size_t in_flight_peak_ = 0;
    bool shutdown_ = false;
};

/// @brief Prescan estimate of the compressed archive size (FR-CMP-13, P1).
///
/// Samples the leading 64 KiB of up to 16 spread files, compresses each sample with
/// the requested codec family and extrapolates over the walked input size. The
/// memory hint follows 01 §3.1: dict × threads × 1.2, so a 1 GB-dictionary job
/// announces its cost before the pipeline allocates it (FR-CMP-02).
struct EstimateReport {
    uint64_t input_bytes = 0;      ///< sum of the walked file sizes
    uint64_t estimated_bytes = 0;  ///< extrapolated compressed size
    double ratio = 1.0;            ///< estimated_bytes / input_bytes (1.0 when input is empty)
    uint64_t memory_hint = 0;      ///< dict × threads × 1.2 rounded up
    std::size_t sampled_files = 0; ///< files actually compressed for the sample
};

/// @brief Estimate the archive size for a file set without compressing it all.
///
/// Codec slugs map onto the codec registry: deflate/bzip2/zstd sample directly,
/// lzma/lzma1/lzma2/ppmd/bcj2 sample through the LZMA backend as a documented
/// approximation (the SDK family has similar ratio characteristics), store/copy
/// report ratio 1.0.
/// @param files Files to walk; directories are ignored, missing files fail.
/// @param codec_slug Codec slug as accepted by the containers.
/// @param level Compression level 0-9.
/// @param dict_size Dictionary size; 0 = the 16 MiB balanced default (01 §3.2).
/// @param threads Worker count; 0 = hardware concurrency.
/// @return Report, or the sampling error (unknown codec, unreadable file).
[[nodiscard]] auto estimate_size(const std::vector<std::filesystem::path> &files, const std::string &codec_slug,
                                 int level, std::size_t dict_size, int threads) -> Result<EstimateReport>;

}  // namespace az::pipeline
