/// @file src/core/codec/codec.cpp
/// @brief Codec registry, the store backend and CRC32 (product-owned, no framework).

#include "az/codec/codec.h"

#include <memory>
#include <mutex>

namespace az::codec {
namespace {

/// @brief Identity codec: level 0 / "store" entries, fully functional.
class StoreBackend final : public Backend {
  public:
    StoreBackend() {
        algorithm = Algorithm::Store;
        name = "store";
        caps.can_encode = true;
        caps.can_decode = true;
        caps.streamable = true;
        caps.min_level = 0;
        caps.max_level = 0;
    }

    class Passthrough final : public Encoder, public Decoder {
      public:
        auto push(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out, std::size_t max_output)
            -> Result<void> {
            if (out.size() + length > max_output) {
                return Result<void>::failure(make_error(AzErrorCode::OutOfMemory, "output ceiling exceeded",
                                                        "raise the limit or reject the stream"));
            }
            out.insert(out.end(), data, data + length);
            return Result<void>::success();
        }
        auto push(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out) -> Result<void> override {
            out.insert(out.end(), data, data + length);
            return Result<void>::success();
        }
        auto finish(std::vector<uint8_t> & /*out*/) -> Result<void> override { return Result<void>::success(); }
    };

    [[nodiscard]] auto create_encoder(int level) const -> Result<std::unique_ptr<Encoder>> override {
        if (level != 0) {
            return Result<std::unique_ptr<Encoder>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "store has exactly one level (0)"));
        }
        return Result<std::unique_ptr<Encoder>>::success(std::make_unique<Passthrough>());
    }

    [[nodiscard]] auto create_decoder() const -> Result<std::unique_ptr<Decoder>> override {
        return Result<std::unique_ptr<Decoder>>::success(std::make_unique<Passthrough>());
    }
};

std::once_flag g_builtin_once;

}  // namespace

auto Registry::instance() -> Registry & {
    static Registry registry;
    return registry;
}

void Registry::register_backend(std::unique_ptr<Backend> backend) {
    if (backend == nullptr) {
        return;
    }
    for (auto &existing : backends_) {
        if (existing->algorithm == backend->algorithm) {
            existing = std::move(backend);  // replace semantics, same as the framework registry
            return;
        }
    }
    backends_.push_back(std::move(backend));
}

auto Registry::find(Algorithm algorithm) const -> const Backend * {
    for (const auto &backend : backends_) {
        if (backend->algorithm == algorithm) {
            return backend.get();
        }
    }
    return nullptr;
}

auto Registry::find_by_name(const std::string &name) const -> const Backend * {
    for (const auto &backend : backends_) {
        if (name == backend->name) {
            return backend.get();
        }
    }
    return nullptr;
}

auto Registry::names() const -> std::vector<std::string> {
    std::vector<std::string> out;
    out.reserve(backends_.size());
    for (const auto &backend : backends_) {
        out.emplace_back(backend->name);
    }
    return out;
}

void register_builtins() {
    std::call_once(g_builtin_once, [] {
        // Only the dependency-free codec ships at the skeleton stage. deflate/bzip2/
        // lzma/zstd/... register with their third_party backends (TASK.md T1.3/T1.4),
        // so a capability query never reports support that is not actually linked.
        Registry::instance().register_backend(std::make_unique<StoreBackend>());
    });
}

auto crc32_continue(uint32_t previous, const uint8_t *data, std::size_t length) -> uint32_t {
    static uint32_t table[256] = {0};
    static bool built = false;
    if (!built) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t crc = i;
            for (int k = 0; k < 8; ++k) {
                crc = (crc & 1u) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
            }
            table[i] = crc;
        }
        built = true;
    }
    uint32_t crc = ~previous;
    for (std::size_t i = 0; i < length; ++i) {
        crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return ~crc;
}

auto crc32(const uint8_t *data, std::size_t length) -> uint32_t {
    return crc32_continue(0u, data, length);
}

}  // namespace az::codec
