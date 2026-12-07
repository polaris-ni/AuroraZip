/// @file src/core/tools/benchmark.cpp
/// @brief In-memory compression/decompression benchmark (FR-TOOL-01, 01 §10).
///
/// The run is deliberately container-free: a block is cut into fixed chunks, every chunk
/// is encoded as its own independent stream and decoded again, and the wall time of the
/// whole submission/collection cycle is what gets reported. Using the real
/// `pipeline::JobPipeline` means the backpressure window and the worker fan-out are the
/// same as in production, so a thread count that looks good here is a thread count that
/// scales in the writers.

#include "az/tools/benchmark.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/pipeline.h"

namespace az::tools {
namespace {

using Clock = std::chrono::steady_clock;

constexpr std::uint64_t AURORA_K_CORPUS_SEED = 0x9E3779B97F4A7C15ULL;
constexpr std::size_t AURORA_K_MIXED_SEGMENT = std::size_t{4} * 1024;

/// @brief splitmix64: deterministic, dependency-free byte source for the random block.
auto splitmix64(std::uint64_t &state) -> std::uint64_t {
    state += 0x9E3779B97F4A7C15ULL;
    std::uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

/// @brief Text-like payload: a small vocabulary keeps the ratio in a realistic band.
void append_text(std::vector<std::uint8_t> &out, std::size_t bytes, std::uint64_t seed) {
    static const char *const WORDS[] = {"alpha",  "bravo", "charlie", "delta", "echo",   "foxtrot", "golf",
                                        "hotel",  "india", "juliet",  "kilo",  "lima",   "mike",    "november",
                                        "oscar",  "papa",  "quebec",  "romeo", "sierra", "tango",   "uniform",
                                        "victor", "whiskey", "xray",  "yankee", "zulu"};
    const std::span<const char *const> words(WORDS);
    constexpr std::size_t word_count = sizeof(WORDS) / sizeof(WORDS[0]);
    const std::size_t target = out.size() + bytes;
    out.reserve(target);
    std::uint64_t rng = seed;
    while (out.size() < target) {
        char line[128];
        const auto counter = static_cast<unsigned>(rng & 0xFFFFFFFFULL);
        const auto &w0 = words[(rng >> 8) % word_count];
        const auto &w1 = words[(rng >> 16) % word_count];
        const auto &w2 = words[(rng >> 24) % word_count];
        const int written = std::snprintf(line, sizeof(line), "event %08x: %s %s %s id=%u\n", counter, w0, w1, w2,
                                         counter % 97U);
        if (written <= 0) {
            break;
        }
        const auto length = static_cast<std::size_t>(written);
        const std::size_t room = target - out.size();
        const std::size_t take = length < room ? length : room;
        const std::span<const char> line_view(line, take);
        out.insert(out.end(), line_view.begin(), line_view.end());
        rng = splitmix64(rng);
    }
}

/// @brief Pseudo-random payload: expands slightly under deflate, which is the honest case.
void append_random(std::vector<std::uint8_t> &out, std::size_t bytes, std::uint64_t seed) {
    std::uint64_t rng = seed;
    std::size_t have = 0;
    while (have < bytes) {
        const std::uint64_t word = splitmix64(rng);
        for (unsigned byte = 0; byte < 8 && have < bytes; ++byte) {
            out.push_back(static_cast<std::uint8_t>((word >> (8 * byte)) & 0xFFULL));
            ++have;
        }
    }
}

/// @brief Build the payload of one corpus block.
auto make_corpus(CorpusBlock block, std::size_t bytes) -> std::vector<std::uint8_t> {
    std::vector<std::uint8_t> out;
    if (bytes == 0) {
        return out;
    }
    switch (block) {
        case CorpusBlock::Compressible:
            append_text(out, bytes, AURORA_K_CORPUS_SEED);
            break;
        case CorpusBlock::Incompressible:
            out.reserve(bytes);
            append_random(out, bytes, AURORA_K_CORPUS_SEED ^ 0xA5A5A5A5A5A5A5A5ULL);
            break;
        case CorpusBlock::Mixed:
            // Alternating text and random segments: the ratio of the pair, not of either half.
            out.reserve(bytes);
            for (std::size_t at = 0; at < bytes; at += AURORA_K_MIXED_SEGMENT) {
                const std::size_t room = bytes - at;
                const std::size_t take = AURORA_K_MIXED_SEGMENT < room ? AURORA_K_MIXED_SEGMENT : room;
                if (((at / AURORA_K_MIXED_SEGMENT) % 2U) == 0U) {
                    append_text(out, take, AURORA_K_CORPUS_SEED + at);
                } else {
                    append_random(out, take, AURORA_K_CORPUS_SEED ^ at);
                }
            }
            break;
    }
    return out;
}

/// @brief Encode one chunk on a worker thread.
auto encode_chunk(const codec::Backend &backend, int level, const std::uint8_t *data, std::size_t length)
    -> Result<std::vector<std::uint8_t>> {
    auto encoder = backend.create_encoder(level);
    if (!encoder) {
        return Result<std::vector<std::uint8_t>>::failure(encoder.error());
    }
    std::vector<std::uint8_t> packed;
    packed.reserve((length / 2) + 64);
    auto pushed = encoder.value()->push(data, length, packed);
    if (!pushed) {
        return Result<std::vector<std::uint8_t>>::failure(pushed.error());
    }
    auto finished = encoder.value()->finish(packed);
    if (!finished) {
        return Result<std::vector<std::uint8_t>>::failure(finished.error());
    }
    return Result<std::vector<std::uint8_t>>::success(std::move(packed));
}

/// @brief Decode one chunk on a worker thread; the size check guards against silent loss.
auto decode_chunk(const codec::Backend &backend, const std::vector<std::uint8_t> &packed, std::size_t expected)
    -> Result<std::vector<std::uint8_t>> {
    auto decoder = backend.create_decoder();
    if (!decoder) {
        return Result<std::vector<std::uint8_t>>::failure(decoder.error());
    }
    std::vector<std::uint8_t> plain;
    plain.reserve(expected);
    auto pushed = decoder.value()->push(packed.data(), packed.size(), plain, expected);
    if (!pushed) {
        return Result<std::vector<std::uint8_t>>::failure(pushed.error());
    }
    auto finished = decoder.value()->finish(plain);
    if (!finished) {
        return Result<std::vector<std::uint8_t>>::failure(finished.error());
    }
    if (plain.size() != expected) {
        return Result<std::vector<std::uint8_t>>::failure(
            make_error(AzErrorCode::FormatCorrupt, "benchmark: decoded " + std::to_string(plain.size()) + " bytes, expected " +
                                                       std::to_string(expected)));
    }
    return Result<std::vector<std::uint8_t>>::success(std::move(plain));
}

/// @brief One timed compress pass over a block: chunk jobs on the pipeline, fixed chunking.
auto compress_pass(const codec::Backend &backend, int level, int threads, const std::vector<std::uint8_t> &input,
                   std::vector<std::vector<std::uint8_t>> &packed_out, double &seconds) -> Result<void> {
    const std::size_t chunk = chunk_bytes();
    const std::size_t chunks = (input.size() + chunk - 1) / chunk;
    packed_out.assign(chunks, {});
    pipeline::JobPipeline<std::vector<std::uint8_t>> pool(threads);
    std::vector<std::uint64_t> ids;
    ids.reserve(chunks);
    std::size_t taken = 0;

    const auto started = Clock::now();
    const std::span<const std::uint8_t> input_view(input);
    for (std::size_t i = 0; i < chunks; ++i) {
        const std::size_t offset = i * chunk;
        const std::size_t length = std::min(chunk, input.size() - offset);
        const std::span<const std::uint8_t> slice = input_view.subspan(offset, length);
        ids.push_back(pool.submit([&backend, level, slice]() {
            return encode_chunk(backend, level, slice.data(), slice.size());
        }));
        // Keep at most one window of jobs outstanding, or submit() would block with no
        // take() in flight (the pipeline bounds uncollected work on purpose).
        while (!ids.empty() && ids.size() - taken >= pool.window()) {
            auto result = pool.take(ids[taken]);
            if (!result) {
                return Result<void>::failure(result.error());
            }
            packed_out[taken] = std::move(result.value());
            ++taken;
        }
    }
    while (taken < ids.size()) {
        auto result = pool.take(ids[taken]);
        if (!result) {
            return Result<void>::failure(result.error());
        }
        packed_out[taken] = std::move(result.value());
        ++taken;
    }
    seconds = std::chrono::duration<double>(Clock::now() - started).count();
    return Result<void>::success();
}

/// @brief One timed decompress pass over the chunks produced by `compress_pass`.
auto decompress_pass(const codec::Backend &backend, int threads, const std::vector<std::vector<std::uint8_t>> &packed,
                     std::size_t input_bytes, double &seconds) -> Result<void> {
    const std::size_t chunk = chunk_bytes();
    pipeline::JobPipeline<std::vector<std::uint8_t>> pool(threads);
    std::vector<std::uint64_t> ids;
    ids.reserve(packed.size());
    std::size_t taken = 0;

    const auto started = Clock::now();
    for (std::size_t i = 0; i < packed.size(); ++i) {
        const std::size_t offset = i * chunk;
        const std::size_t length = std::min(chunk, input_bytes - offset);
        const std::vector<std::uint8_t> *buffer = &packed[i];
        ids.push_back(pool.submit([&backend, buffer, length]() { return decode_chunk(backend, *buffer, length); }));
        while (!ids.empty() && ids.size() - taken >= pool.window()) {
            auto result = pool.take(ids[taken]);
            if (!result) {
                return Result<void>::failure(result.error());
            }
            ++taken;
        }
    }
    while (taken < ids.size()) {
        auto result = pool.take(ids[taken]);
        if (!result) {
            return Result<void>::failure(result.error());
        }
        ++taken;
    }
    seconds = std::chrono::duration<double>(Clock::now() - started).count();
    return Result<void>::success();
}

/// @brief Median of the timed passes (SPEC §8.3 uses the middle pass of three).
auto median(std::vector<double> values) -> double {
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

auto mbps(std::uint64_t bytes, double seconds) -> double {
    if (seconds <= 0.0) {
        return 0.0;
    }
    return static_cast<double>(bytes) / 1e6 / seconds;
}

auto block_name(CorpusBlock block) -> const char * {
    switch (block) {
        case CorpusBlock::Compressible:
            return "compressible";
        case CorpusBlock::Incompressible:
            return "incompressible";
        case CorpusBlock::Mixed:
            return "mixed";
    }
    return "unknown";
}

void emit(EventStream *stream, AzEventKind kind, std::uint64_t task_id, double done, double total, const std::string &item,
          AzErrorCode code, const std::string &message) {
    if (stream == nullptr) {
        return;
    }
    AzEvent event;
    event.kind = kind;
    event.task_id = task_id;
    event.done = done;
    event.total = total;
    event.item = item;
    event.code = code;
    event.message = message;
    stream->emit(event);
}

/// @brief Fixed-precision append, so the JSON/CSV text is stable across platforms.
void append_number(std::string &out, double value) {
    char buffer[32];
    const int written = std::snprintf(buffer, sizeof(buffer), "%.2f", value);
    if (written > 0) {
        out.append(buffer, static_cast<std::size_t>(written));
    }
}

void append_json_string(std::string &out, const std::string &text) {
    out.push_back('"');
    for (const char character : text) {
        if (character == '"' || character == '\\') {
            out.push_back('\\');
            out.push_back(character);
            continue;
        }
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x20U) {
            char escaped[8];
            const int written = std::snprintf(escaped, sizeof(escaped), "\\u%04x", static_cast<unsigned>(byte));
            if (written > 0) {
                out.append(escaped, static_cast<std::size_t>(written));
            }
            continue;
        }
        out.push_back(character);
    }
    out.push_back('"');
}

void append_csv_row(std::string &out, const std::string &name, std::uint64_t input, std::uint64_t packed, double ratio,
                    double compress, double decompress, double compress_seconds, double decompress_seconds) {
    out.append(name);
    out.push_back(',');
    out.append(std::to_string(input));
    out.push_back(',');
    out.append(std::to_string(packed));
    out.push_back(',');
    append_number(out, ratio);
    out.push_back(',');
    append_number(out, compress);
    out.push_back(',');
    append_number(out, decompress);
    out.push_back(',');
    append_number(out, compress_seconds);
    out.push_back(',');
    append_number(out, decompress_seconds);
    out.push_back('\n');
}

}  // namespace

auto benchmark(const BenchmarkRequest &request) -> Result<BenchmarkReport> {
    const std::string slug = request.codec.empty() ? "deflate" : request.codec;
    const codec::Backend *backend = codec::Registry::instance().find_by_name(slug);
    if (backend == nullptr || !backend->caps.can_encode || !backend->caps.can_decode) {
        return Result<BenchmarkReport>::failure(
            make_error(AzErrorCode::FormatUnsupported, "benchmark: codec \"" + slug + "\" is not registered for both directions",
                       "run `--codec list`-style discovery or pick deflate/bzip2"));
    }
    if (request.level < backend->caps.min_level || request.level > backend->caps.max_level) {
        return Result<BenchmarkReport>::failure(make_error(
            AzErrorCode::JobspecInvalid,
            "benchmark: level " + std::to_string(request.level) + " is outside " + backend->name + "'s range " +
                std::to_string(backend->caps.min_level) + ".." + std::to_string(backend->caps.max_level)));
    }
    if (request.block_bytes == 0) {
        return Result<BenchmarkReport>::failure(
            make_error(AzErrorCode::JobspecInvalid, "benchmark: block size must be greater than zero"));
    }
    if (request.rounds < 1 || request.rounds > 20) {
        return Result<BenchmarkReport>::failure(
            make_error(AzErrorCode::JobspecInvalid, "benchmark: rounds must be within 1..20"));
    }

    int threads = request.threads;
    if (threads <= 0) {
        const unsigned hardware = std::thread::hardware_concurrency();
        threads = hardware == 0 ? 1 : static_cast<int>(hardware);
    }

    BenchmarkReport report;
    report.codec = backend->name;
    report.level = request.level;
    report.threads = threads;
    report.rounds = request.rounds;
    report.chunk_bytes = chunk_bytes();

    // Corpus order is the report order. A span view keeps the indexed walk free of
    // built-in array subscripts (same reason the rest of the engine uses spans).
    constexpr std::array<CorpusBlock, 3> corpus_blocks = {CorpusBlock::Compressible, CorpusBlock::Incompressible,
                                                          CorpusBlock::Mixed};
    const std::span<const CorpusBlock> blocks(corpus_blocks);
    const auto total_blocks = static_cast<double>(blocks.size());
    emit(request.events, AzEventKind::Started, request.task_id, 0.0, total_blocks, {},
         AzErrorCode::Unknown, "benchmark " + std::string{backend->name} + " level " + std::to_string(request.level));

    for (std::size_t index = 0; index < blocks.size(); ++index) {
        if (request.control != nullptr) {
            if (auto ready = request.control->checkpoint(); !ready) {
                report.cancelled = true;
                emit(request.events, AzEventKind::Cancelled, request.task_id, static_cast<double>(index), total_blocks,
                     {}, ready.error().code, ready.error().message);
                return Result<BenchmarkReport>::success(std::move(report));
            }
        }
        const CorpusBlock kind = blocks[index];
        const std::string name = block_name(kind);
        const std::vector<std::uint8_t> corpus = make_corpus(kind, request.block_bytes);

        std::vector<std::vector<std::uint8_t>> packed;
        double ignored = 0.0;
        // Warm-up pass: the first touch pays page faults and allocator growth, and
        // SPEC §8.3 times only after a warm-up.
        if (auto warmed = compress_pass(*backend, request.level, threads, corpus, packed, ignored); !warmed) {
            return Result<BenchmarkReport>::failure(warmed.error());
        }
        if (auto warmed = decompress_pass(*backend, threads, packed, corpus.size(), ignored); !warmed) {
            return Result<BenchmarkReport>::failure(warmed.error());
        }

        std::vector<double> compress_seconds;
        std::vector<double> decompress_seconds;
        std::uint64_t packed_bytes = 0;
        for (int round = 0; round < request.rounds; ++round) {
            double compress_time = 0.0;
            if (auto pass = compress_pass(*backend, request.level, threads, corpus, packed, compress_time); !pass) {
                return Result<BenchmarkReport>::failure(pass.error());
            }
            double decompress_time = 0.0;
            if (auto pass = decompress_pass(*backend, threads, packed, corpus.size(), decompress_time); !pass) {
                return Result<BenchmarkReport>::failure(pass.error());
            }
            if (request.control != nullptr) {
                if (auto ready = request.control->checkpoint(); !ready) {
                    report.cancelled = true;
                    emit(request.events, AzEventKind::Cancelled, request.task_id, static_cast<double>(index), total_blocks,
                         name, ready.error().code, ready.error().message);
                    return Result<BenchmarkReport>::success(std::move(report));
                }
            }
            compress_seconds.push_back(compress_time);
            decompress_seconds.push_back(decompress_time);
            packed_bytes = 0;
            for (const auto &chunk : packed) {
                packed_bytes += chunk.size();
            }
        }

        BenchmarkBlock row;
        row.block = kind;
        row.name = name;
        row.input_bytes = corpus.size();
        row.packed_bytes = packed_bytes;
        row.ratio = row.input_bytes == 0 ? 1.0 : static_cast<double>(packed_bytes) / static_cast<double>(row.input_bytes);
        row.compress_seconds = median(compress_seconds);
        row.decompress_seconds = median(decompress_seconds);
        row.compress_mbps = mbps(row.input_bytes, row.compress_seconds);
        row.decompress_mbps = mbps(row.input_bytes, row.decompress_seconds);
        report.input_bytes += row.input_bytes;
        report.blocks.push_back(std::move(row));
        emit(request.events, AzEventKind::Progress, request.task_id, static_cast<double>(index + 1), total_blocks, name,
             AzErrorCode::Unknown, {});
    }

    double sum_compress = 0.0;
    double sum_decompress = 0.0;
    for (const BenchmarkBlock &row : report.blocks) {
        sum_compress += row.compress_seconds;
        sum_decompress += row.decompress_seconds;
    }
    report.compress_mbps = mbps(report.input_bytes, sum_compress);
    report.decompress_mbps = mbps(report.input_bytes, sum_decompress);

    emit(request.events, AzEventKind::Finished, request.task_id, total_blocks, total_blocks, {},
         AzErrorCode::Unknown, "benchmark complete");
    return Result<BenchmarkReport>::success(std::move(report));
}

auto to_json(const BenchmarkReport &report) -> std::string {
    std::string out;
    out.reserve(1024);
    out.append("{\"codec\":");
    append_json_string(out, report.codec);
    out.append(",\"level\":");
    out.append(std::to_string(report.level));
    out.append(",\"threads\":");
    out.append(std::to_string(report.threads));
    out.append(",\"rounds\":");
    out.append(std::to_string(report.rounds));
    out.append(",\"chunk_bytes\":");
    out.append(std::to_string(report.chunk_bytes));
    out.append(",\"cancelled\":");
    out.append(report.cancelled ? "true" : "false");
    out.append(",\"input_bytes\":");
    out.append(std::to_string(report.input_bytes));
    out.append(",\"compress_mbps\":");
    append_number(out, report.compress_mbps);
    out.append(",\"decompress_mbps\":");
    append_number(out, report.decompress_mbps);
    out.append(",\"blocks\":[");
    for (std::size_t i = 0; i < report.blocks.size(); ++i) {
        const BenchmarkBlock &row = report.blocks[i];
        if (i != 0) {
            out.push_back(',');
        }
        out.append("{\"block\":");
        append_json_string(out, row.name);
        out.append(",\"input_bytes\":");
        out.append(std::to_string(row.input_bytes));
        out.append(",\"packed_bytes\":");
        out.append(std::to_string(row.packed_bytes));
        out.append(",\"ratio\":");
        append_number(out, row.ratio);
        out.append(",\"compress_mbps\":");
        append_number(out, row.compress_mbps);
        out.append(",\"decompress_mbps\":");
        append_number(out, row.decompress_mbps);
        out.append(",\"compress_seconds\":");
        append_number(out, row.compress_seconds);
        out.append(",\"decompress_seconds\":");
        append_number(out, row.decompress_seconds);
        out.push_back('}');
    }
    out.append("]}");
    return out;
}

auto to_csv(const BenchmarkReport &report) -> std::string {
    std::string out;
    out.append("block,input_bytes,packed_bytes,ratio,compress_mbps,decompress_mbps,compress_seconds,decompress_seconds\n");
    std::uint64_t packed_total = 0;
    double seconds_total = 0.0;
    double decompress_total = 0.0;
    for (const BenchmarkBlock &row : report.blocks) {
        append_csv_row(out, row.name, row.input_bytes, row.packed_bytes, row.ratio, row.compress_mbps, row.decompress_mbps,
                       row.compress_seconds, row.decompress_seconds);
        packed_total += row.packed_bytes;
        seconds_total += row.compress_seconds;
        decompress_total += row.decompress_seconds;
    }
    const double ratio = report.input_bytes == 0 ? 1.0 : static_cast<double>(packed_total) / static_cast<double>(report.input_bytes);
    append_csv_row(out, "total", report.input_bytes, packed_total, ratio, report.compress_mbps, report.decompress_mbps,
                   seconds_total, decompress_total);
    return out;
}

}  // namespace az::tools
