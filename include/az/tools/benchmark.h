#pragma once

/// @file az/tools/benchmark.h
/// @brief Compression/decompression benchmark (FR-TOOL-01, 01 §10).
///
/// What is measured: the encode and decode stages of the real pipeline, in memory.
/// Three synthetic blocks (compressible / incompressible / mixed) are cut into fixed
/// 1 MiB chunks, each chunk encoded and decoded on its own through `codec::Registry`
/// and `pipeline::JobPipeline`, so `threads` shows the same parallel scaling the
/// writers get (01 §3.1). Container framing and disk I/O are excluded on purpose:
/// that is the 7-Zip Benchmark scope the numbers are meant to be compared with, and it
/// keeps the run free of temp files and disk noise.
///
/// Chunking is fixed regardless of `threads`, so the packed byte count and compression
/// ratio stay identical across thread counts; only wall time changes. Per block, the
/// median of `rounds` timed passes is reported (SPEC §8.3: warm-up, then three passes).
///
/// Export: `to_json` / `to_csv` return ASCII text, so the CLI can print or write it and
/// the GUI can show the same numbers (FR-TOOL-01 "results exportable").

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "az/error.h"
#include "az/events.h"
#include "az/extract.h"

namespace az::tools {

/// @brief The three synthetic corpus blocks, in report order.
enum class CorpusBlock : std::uint8_t {
    Compressible = 0,  ///< text-like payload, vocabulary-limited
    Incompressible,    ///< pseudo-random bytes, best case for the decoder only
    Mixed,             ///< alternating text and random segments
};

/// @brief One benchmark run.
struct BenchmarkRequest {
    std::string codec = "deflate";  ///< codec registry slug; empty = deflate
    int level = 5;                  ///< compression level within the backend's range
    int threads = 0;                ///< worker count; 0 = hardware concurrency
    std::size_t block_bytes = std::size_t{8} * 1024 * 1024;  ///< bytes per corpus block
    int rounds = 3;                 ///< timed passes per block; the median is reported
    extract::Control *control = nullptr;  ///< optional pause/cancel handle
    EventStream *events = nullptr;        ///< optional progress stream
    std::uint64_t task_id = 0;            ///< event owner id
};

/// @brief Result for one corpus block.
struct BenchmarkBlock {
    CorpusBlock block = CorpusBlock::Compressible;  ///< which block
    std::string name;              ///< ASCII slug: compressible / incompressible / mixed
    std::uint64_t input_bytes = 0; ///< plaintext bytes compressed
    std::uint64_t packed_bytes = 0;///< compressed bytes produced
    double ratio = 1.0;            ///< packed_bytes / input_bytes
    double compress_mbps = 0.0;    ///< MB/s, 1 MB = 1e6 bytes
    double decompress_mbps = 0.0;  ///< MB/s feeding plaintext out of the decoder
    double compress_seconds = 0.0; ///< median wall time of one compress pass
    double decompress_seconds = 0.0; ///< median wall time of one decompress pass
};

/// @brief What `-b` found.
struct BenchmarkReport {
    std::string codec;             ///< resolved codec slug
    int level = 0;                 ///< level used
    int threads = 0;               ///< resolved worker count
    int rounds = 0;                ///< timed passes per block
    std::size_t chunk_bytes = 0;   ///< fixed chunk size
    std::uint64_t input_bytes = 0; ///< sum over blocks
    double compress_mbps = 0.0;    ///< aggregate: total bytes / total compress seconds
    double decompress_mbps = 0.0;  ///< aggregate: total bytes / total decompress seconds
    std::vector<BenchmarkBlock> blocks;  ///< one row per block, in CorpusBlock order
    bool cancelled = false;              ///< run stopped on a cancel request

    /// @brief Whether the run produced a complete measurement.
    /// @return true when not cancelled and all three blocks were timed.
    [[nodiscard]] auto ok() const -> bool { return !cancelled && blocks.size() == 3; }
};

/// @brief Run the three-block benchmark.
///
/// A cancel request is observed between blocks and between chunk collections; a cancelled
/// run returns the partial report with `cancelled` set rather than an error (FR-EXT-05).
///
/// @param request Codec, level, threads, block size, rounds, control and events.
/// @return Report, or an error for an unknown codec, an out-of-range level or a failing
///         encode/decode pass.
[[nodiscard]] auto benchmark(const BenchmarkRequest &request) -> Result<BenchmarkReport>;

/// @brief Render a report as JSON (ASCII, fixed precision).
/// @param report Report to render.
/// @return JSON object text.
[[nodiscard]] auto to_json(const BenchmarkReport &report) -> std::string;

/// @brief Render a report as CSV (header plus one row per block plus a total row).
/// @param report Report to render.
/// @return CSV text with '\n' line endings.
[[nodiscard]] auto to_csv(const BenchmarkReport &report) -> std::string;

/// @brief Fixed chunk size the benchmark cuts blocks into.
/// @return 1 MiB.
[[nodiscard]] constexpr auto chunk_bytes() noexcept -> std::size_t { return std::size_t{1} << 20; }

}  // namespace az::tools
