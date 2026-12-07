#pragma once

/// @file az/codec/codec.h
/// @brief Codec abstraction owned by the product (codespec/specification/01 §3.2).
///
/// Aurora's core/compression.h only decodes gzip/zlib/deflate byte streams and has no
/// archive-container semantics, so AuroraZip carries its own container + codec stack.
/// This header is the seam: format layers call codecs through it, and every algorithm
/// backend is a product implementation (7z SDK, zstd, lz4, brotli, zlib, bzip2 are
/// third_party sources linked into az_core, never aurora modules).

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "az/error.h"

namespace az::codec {

/// @brief Codec identifiers. Adding one is an append-only change.
enum class Algorithm : int {
    Store = 0,   ///< identity copy, level 0 / no compression
    Deflate,     ///< RFC 1951 raw deflate (product implementation)
    Deflate64,   ///< decode only
    BZip2,       ///< decode + encode
    Lzma,        ///< decode + encode (7z SDK)
    Lzma2,       ///< decode + encode (7z SDK)
    Brotli,      ///< decode + encode
    Zstd,        ///< decode + encode
    Lz4,         ///< decode + encode
};

/// @brief What a codec may do, so callers never assume symmetric support.
struct Caps {
    bool can_encode = false;  ///< has a creation path
    bool can_decode = false;  ///< has an extraction path
    bool streamable = false;  ///< supports push/feed style decoding
    int min_level = 0;        ///< lowest accepted level
    int max_level = 9;        ///< highest accepted level
};

/// @brief Streaming encoder sink: feed bytes, then finish.
class Encoder {
  public:
    virtual ~Encoder() = default;
    /// @brief Compress one chunk, appending to `out`.
    /// @param data Chunk bytes.
    /// @param length Chunk length in bytes.
    /// @param out Destination buffer appended to.
    /// @return Result carrying an error when the codec rejects the input.
    virtual auto push(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out) -> Result<void> = 0;
    /// @brief Flush remaining state.
    /// @param out Destination buffer appended to.
    /// @return Result status.
    virtual auto finish(std::vector<uint8_t> &out) -> Result<void> = 0;
};

/// @brief Streaming decoder sink.
class Decoder {
  public:
    virtual ~Decoder() = default;
    /// @brief Decompress one chunk, appending plaintext to `out`.
    /// @param data Chunk bytes.
    /// @param length Chunk length in bytes.
    /// @param out Destination buffer appended to.
    /// @param max_output Total plaintext ceiling; exceeding it is a decompression-bomb guard.
    /// @return Result carrying FormatCorrupt on bad stream, OutOfMemory when the ceiling trips.
    virtual auto push(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out, std::size_t max_output)
        -> Result<void> = 0;
    /// @brief Validate trailing state.
    /// @param out Destination buffer appended to.
    /// @return Result status.
    virtual auto finish(std::vector<uint8_t> &out) -> Result<void> = 0;

    /// @brief Offer a preset dictionary before the first `push`.
    ///
    /// CAB's MSZIP stores one deflate stream per data block but lets each block refer to
    /// the previous 32 KiB of plaintext, so the decoder needs that history as a preset
    /// dictionary. Backends whose format has no such concept inherit this default and
    /// report FormatUnsupported instead of silently ignoring the window.
    /// @param data Dictionary bytes, most recent last.
    /// @param length Byte count; must be non-zero.
    /// @return Success when the backend applied it, FormatUnsupported otherwise.
    virtual auto set_dictionary(const std::uint8_t *data, std::size_t length) -> Result<void> {
        static_cast<void>(data);
        static_cast<void>(length);
        return Result<void>::failure(
            make_error(AzErrorCode::FormatUnsupported, "this codec has no preset-dictionary path"));
    }
};

/// @brief One algorithm backend.
struct Backend {
    Algorithm algorithm = Algorithm::Store;
    const char *name = "store";        ///< stable slug used in logs and --algorithm
    Caps caps;
    /// @brief Create an encoder for the given level.
    /// @param level Compression level within [caps.min_level, caps.max_level].
    /// @return Encoder, or FormatUnsupported when the codec cannot encode.
    [[nodiscard]] virtual auto create_encoder(int level) const -> Result<std::unique_ptr<Encoder>> = 0;
    /// @brief Create a decoder.
    /// @return Decoder, or FormatUnsupported when the codec cannot decode.
    [[nodiscard]] virtual auto create_decoder() const -> Result<std::unique_ptr<Decoder>> = 0;
};

/// @brief Process-wide codec registry (product-owned, mirrors the framework's idea).
class Registry {
  public:
    /// @brief The shared instance.
    /// @return Singleton reference.
    static auto instance() -> Registry &;

    /// @brief Register or replace a backend by algorithm id.
    /// @param backend Backend; ownership is taken.
    void register_backend(std::unique_ptr<Backend> backend);

    /// @brief Look up a backend.
    /// @param algorithm Algorithm to resolve.
    /// @return Pointer valid for the process lifetime, or nullptr when unregistered.
    [[nodiscard]] auto find(Algorithm algorithm) const -> const Backend *;

    /// @brief Look up a backend by slug.
    /// @param name Backend name as it appears in --algorithm.
    /// @return Pointer or nullptr.
    [[nodiscard]] auto find_by_name(const std::string &name) const -> const Backend *;

    /// @brief Enumerate registered slugs.
    /// @return Names in registration order.
    [[nodiscard]] auto names() const -> std::vector<std::string>;

  private:
    std::vector<std::unique_ptr<Backend>> backends_;
};

/// @brief Install the first-party backends that need no third_party source.
///
/// Idempotent. `store` is complete and self-contained; the heavy single-stream
/// algorithms come from register_thirdparty() below, so capability queries always
/// answer honestly about what is actually linked into this build.
void register_builtins();

/// @brief Install third-party algorithm backends (zlib/bzip2/zstd/lz4).
///
/// Implemented in src/core/codec/backend_thirdparty.cpp, guarded per library by the
/// AZ_HAVE_* defines from cmake/AddThirdParty.cmake. Containers stay product code;
/// only the single-stream algorithms come from battle-tested libraries. These are
/// not aurora headers -- invariant I-1 is unaffected. Call after register_builtins().
void register_thirdparty();

/// @brief Install the LZMA1 backend from the 7z SDK public-domain C core (T1.3).
///
/// Implemented in src/core/codec/backend_lzma.cpp under AZ_HAVE_LZMA; it is a no-op
/// when the SDK is not linked, so the registry only ever advertises what is present.
/// The backend frames streams as self-describing .lzma (FORMAT_ALONE), the same on
/// disk layout liblzma and 7-Zip use for a single LZMA1 member.
void register_lzma();

/// @brief CRC32 over a buffer (IEEE 802.3, same polynomial as zip/gzip).
/// @param data Bytes to hash.
/// @param length Byte count.
/// @return CRC32 value.
[[nodiscard]] auto crc32(const uint8_t *data, std::size_t length) -> uint32_t;

/// @brief CRC32 accumulated over chunks.
/// @param previous Running value from the prior call (0 to start).
/// @param data Chunk bytes.
/// @param length Chunk length.
/// @return Updated CRC32 value.
[[nodiscard]] auto crc32_continue(uint32_t previous, const uint8_t *data, std::size_t length) -> uint32_t;

}  // namespace az::codec
