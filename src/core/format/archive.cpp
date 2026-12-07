/// @file src/core/format/archive.cpp
/// @brief Helpers shared by container implementations (codespec/specification/01 §2).

#include "az/format/archive.h"

#include <algorithm>
#include <utility>

namespace az::format {
namespace {

/// @brief ByteReader over an in-memory buffer.
class MemoryReader final : public ByteReader {
  public:
    explicit MemoryReader(std::vector<uint8_t> data) : data_(std::move(data)) {}

    auto read(uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        const std::size_t left = data_.size() - std::min(pos_, data_.size());
        const std::size_t take = std::min(want, left);
        if (take != 0) {
            std::copy_n(data_.begin() + static_cast<std::ptrdiff_t>(pos_), take, out);
        }
        pos_ += take;
        got = take;
        return Result<void>::success();
    }

  private:
    std::vector<uint8_t> data_;
    std::size_t pos_ = 0;
};

constexpr std::size_t kDrainChunk = 64u * 1024u;

}  // namespace

auto make_memory_reader(std::vector<uint8_t> data) -> std::unique_ptr<ByteReader> {
    return std::make_unique<MemoryReader>(std::move(data));
}

auto drain_to_vector(DecompressSink &sink, std::vector<uint8_t> &out) -> Result<void> {
    out.clear();
    std::vector<uint8_t> chunk(kDrainChunk);
    for (;;) {
        std::size_t got = 0;
        if (auto stepped = sink.read(chunk.data(), chunk.size(), got); !stepped) {
            return stepped;
        }
        if (got == 0) {
            break;
        }
        out.insert(out.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(got));
    }
    return sink.finish();
}

}  // namespace az::format
