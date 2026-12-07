/// @file src/core/pipeline/compress_pipeline.cpp
/// @brief Prescan estimate behind az/pipeline.h (FR-CMP-13); the job pool itself is
///        header-only so both container writers instantiate it in their own TU.

#include "az/pipeline.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <numeric>

#include "az/codec/codec.h"

namespace az::pipeline {
namespace {

/// @brief Map a container codec slug onto the registry algorithm used for sampling.
auto sampling_algorithm(const std::string &slug) -> Result<codec::Algorithm> {
    if (slug.empty() || slug == "lzma2") {
        // Containers default to their strongest codec; LZMA1 sampling approximates
        // LZMA2 and PPMD ratios from the same SDK family (documented approximation).
        return Result<codec::Algorithm>::success(codec::Algorithm::Lzma);
    }
    if (slug == "store" || slug == "copy") {
        return Result<codec::Algorithm>::success(codec::Algorithm::Store);
    }
    if (slug == "deflate" || slug == "gzip") {
        return Result<codec::Algorithm>::success(codec::Algorithm::Deflate);
    }
    if (slug == "bzip2" || slug == "bz2") {
        return Result<codec::Algorithm>::success(codec::Algorithm::BZip2);
    }
    if (slug == "zstd" || slug == "zst") {
        return Result<codec::Algorithm>::success(codec::Algorithm::Zstd);
    }
    if (slug == "lzma" || slug == "lzma1" || slug == "ppmd" || slug == "bcj2") {
        return Result<codec::Algorithm>::success(codec::Algorithm::Lzma);
    }
    return Result<codec::Algorithm>::failure(
        make_error(AzErrorCode::JobspecInvalid, "estimate: unknown codec \"" + slug + "\"",
                   "use copy, deflate, bzip2, zstd, lzma, lzma1, lzma2, ppmd or bcj2"));
}

/// @brief Compress one sample through the codec registry.
auto encode_sample(codec::Algorithm algorithm, int level, const std::vector<uint8_t> &input)
    -> Result<std::vector<uint8_t>> {
    if (algorithm == codec::Algorithm::Store) {
        return Result<std::vector<uint8_t>>::success(input);
    }
    const codec::Backend *backend = codec::Registry::instance().find(algorithm);
    if (backend == nullptr) {
        return Result<std::vector<uint8_t>>::failure(
            make_error(AzErrorCode::FormatUnsupported, "estimate: sampling backend not linked",
                       "this build lacks the requested codec"));
    }
    const int clamped = std::clamp(level, 0, 9);
    auto encoder = backend->create_encoder(clamped);
    if (!encoder) {
        return Result<std::vector<uint8_t>>::failure(encoder.error());
    }
    std::vector<uint8_t> out;
    if (auto pushed = encoder.value()->push(input.data(), input.size(), out); !pushed) {
        return Result<std::vector<uint8_t>>::failure(pushed.error());
    }
    if (auto done = encoder.value()->finish(out); !done) {
        return Result<std::vector<uint8_t>>::failure(done.error());
    }
    return Result<std::vector<uint8_t>>::success(std::move(out));
}

}  // namespace

auto estimate_size(const std::vector<std::filesystem::path> &files, const std::string &codec_slug, int level,
                   std::size_t dict_size, int threads) -> Result<EstimateReport> {
    auto algorithm = sampling_algorithm(codec_slug);
    if (!algorithm) {
        return Result<EstimateReport>::failure(algorithm.error());
    }

    EstimateReport report;
    struct Item {
        uint64_t size = 0;
        double ratio = 1.0;
        bool sampled = false;
    };
    std::vector<Item> items;
    items.reserve(files.size());
    for (const std::filesystem::path &file : files) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(file, ec)) {
            return Result<EstimateReport>::failure(
                make_error(AzErrorCode::FormatCorrupt, "estimate: \"" + file.string() + "\" is not a readable file",
                           "check the input path"));
        }
        const auto size = std::filesystem::file_size(file, ec);
        if (ec) {
            return Result<EstimateReport>::failure(
                make_error(AzErrorCode::FormatCorrupt, "estimate: cannot stat \"" + file.string() + "\""));
        }
        items.push_back(Item{.size=size, .ratio=1.0, .sampled=false});
    }
    report.input_bytes = std::accumulate(items.begin(), items.end(), 0ULL,
                                         [](uint64_t sum, const Item &item) { return sum + item.size; });
    if (items.empty() || report.input_bytes == 0) {
        report.ratio = 1.0;
        report.estimated_bytes = report.input_bytes;
        const std::size_t dict = dict_size != 0 ? dict_size : (16U << 20);  // 01 §3.2 default
        const unsigned cores = threads > 0 ? static_cast<unsigned>(threads)
                                           : std::max(1U, std::thread::hardware_concurrency());
        report.memory_hint = ((dict * cores * 12U) + 9U) / 10U;  // dict × threads × 1.2, rounded up
        return Result<EstimateReport>::success(report);
    }

    // Sort by size descending, then anchor samples evenly across the list so tiny and
    // huge files both influence the extrapolation (deterministic, no RNG).
    std::vector<std::size_t> order(items.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::sort(order.begin(), order.end(),
              [&items](std::size_t a, std::size_t b) { return items[a].size > items[b].size; });
    constexpr std::size_t k_max_samples = 16;
    constexpr std::size_t k_sample_head = 64U << 10;  // leading 64 KiB per sampled file
    const std::size_t samples = std::min<std::size_t>(k_max_samples, items.size());
    std::vector<std::size_t> anchors;
    for (std::size_t k = 0; k < samples; ++k) {
        const std::size_t index =
            order.size() == 1 ? std::size_t{0} : order[k * (order.size() - 1) / (samples - 1)];
        if (std::find(anchors.begin(), anchors.end(), index) == anchors.end()) {
            anchors.push_back(index);
        }
    }

    for (std::size_t index : anchors) {
        Item &item = items[index];
        if (item.size == 0) {
            continue;
        }
        std::ifstream in(files[index], std::ios::binary);
        if (!in) {
            return Result<EstimateReport>::failure(
                make_error(AzErrorCode::FormatCorrupt, "estimate: cannot open \"" + files[index].string() + "\""));
        }
        std::vector<uint8_t> head(static_cast<std::size_t>(std::min<uint64_t>(item.size, k_sample_head)));
        in.read(reinterpret_cast<char *>(head.data()),  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): istream::read 只收 char*
                static_cast<std::streamsize>(head.size()));
        if (in.gcount() != static_cast<std::streamsize>(head.size())) {
            return Result<EstimateReport>::failure(
                make_error(AzErrorCode::FormatCorrupt, "estimate: short read on \"" + files[index].string() + "\""));
        }
        auto encoded = encode_sample(algorithm.value(), level, head);
        if (!encoded) {
            return Result<EstimateReport>::failure(encoded.error());
        }
        item.ratio = head.empty()
                         ? 1.0
                         : static_cast<double>(encoded.value().size()) / static_cast<double>(head.size());
        item.sampled = true;
        ++report.sampled_files;
    }

    // Interpolate ratios by position in the size-descending order between sampled
    // anchors; un-sampled files inherit the nearest sampled behaviour.
    double last_ratio = items[order.front()].ratio;
    for (unsigned long long position : order) {
        Item &item = items[position];
        if (item.sampled) {
            last_ratio = item.ratio;
        } else {
            item.ratio = last_ratio;
        }
    }
    double estimated = 0.0;
    for (const Item &item : items) {
        estimated += static_cast<double>(item.size) * item.ratio;
    }
    report.estimated_bytes = static_cast<uint64_t>(std::ceil(estimated));
    report.ratio = static_cast<double>(report.estimated_bytes) / static_cast<double>(report.input_bytes);

    const std::size_t dict = dict_size != 0 ? dict_size : (16U << 20);
    const unsigned cores =
        threads > 0 ? static_cast<unsigned>(threads) : std::max(1U, std::thread::hardware_concurrency());
    report.memory_hint = ((dict * cores * 12U) + 9U) / 10U;
    return Result<EstimateReport>::success(report);
}

}  // namespace az::pipeline
