#pragma once

/// @file az/tools/hash.h
/// @brief Digest registry for `-c/--checksum` and `-i` (FR-TOOL-02, 01 §10).
///
/// One registry, one streaming interface: the CLI picks an algorithm by the same slug it
/// prints, and every algorithm feeds bytes in exactly the same way, so a partial read or
/// a 4 MiB block boundary cannot change the result.
///
/// Provenance matters here: MD5 / SHA-1 / SHA-256 come from the 7z SDK's public-domain C
/// implementations (already linked for the container work), CRC32 from the product codec
/// table, CRC64 is the ECMA-182 variant xz uses, and BLAKE3 is product code because no
/// dependency provides it. Every one of them is pinned against published test vectors in
/// `utest_hash`, and the file-level path is cross-checked against Python's hashlib by
/// `tools/check_hash_interop.py`.
///
/// 01 §10 also lists BLAKE2sp as a *candidate*. It is not admitted: the build only has the
/// 8-way parallel variant, whose output differs from BLAKE2s, and no consumer in SPEC.md's
/// frozen `--algorithm` set asks for it. Should it be admitted later, it joins this
/// registry without touching callers.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "az/error.h"

namespace az::tools {

/// @brief Algorithms the registry can compute.
enum class Digest : std::uint8_t {
    Crc32 = 0,  ///< IEEE 802.3, 4 bytes (same table zip/gzip use)
    Crc64,      ///< ECMA-182 reflected (xz), 8 bytes
    Md5,        ///< 16 bytes; legacy interop only
    Sha1,       ///< 20 bytes; legacy interop only
    Sha256,     ///< 32 bytes; CLI default
    Blake3,     ///< 32 bytes; SPEC.md's fast modern option
};

/// @brief Stable slug used by `--algorithm` and JSON output.
/// @param kind Algorithm.
/// @return Lowercase name ("crc32", "sha256", ...); never null.
[[nodiscard]] auto digest_name(Digest kind) noexcept -> const char *;

/// @brief Output size in bytes.
/// @param kind Algorithm.
/// @return Digest length.
[[nodiscard]] auto digest_size(Digest kind) noexcept -> std::size_t;

/// @brief Parse an `--algorithm` value.
/// @param name Slug as printed by digest_name().
/// @param out Algorithm written on success.
/// @return false when the name is unknown.
[[nodiscard]] auto digest_parse(std::string_view name, Digest &out) noexcept -> bool;

/// @brief Streaming hasher; feed bytes in any chunking, finish once.
///
/// Not copyable: the SDK hash states are large and copying them buys nothing. `finish()`
/// consumes the state, so a second call returns an empty string rather than a wrong hash.
class Hasher {
  public:
    /// @brief Build a hasher for one algorithm.
    /// @param kind Algorithm.
    /// @return Hasher, or FormatUnsupported when the build lacks the backend.
    [[nodiscard]] static auto create(Digest kind) -> Result<std::unique_ptr<Hasher>>;

    Hasher(Hasher &&other) noexcept;
    auto operator=(Hasher &&other) noexcept -> Hasher &;
    Hasher(const Hasher &) = delete;
    auto operator=(const Hasher &) -> Hasher & = delete;
    ~Hasher();

    /// @brief Absorb more bytes.
    /// @param bytes Chunk; may be empty.
    void update(std::span<const std::uint8_t> bytes);

    /// @brief Hex digest of everything fed so far; the hasher must not be reused.
    /// @return Lowercase hex string, empty when already finished.
    [[nodiscard]] auto finish() -> std::string;

    /// @brief Algorithm this hasher implements.
    /// @return Digest value.
    [[nodiscard]] auto kind() const noexcept -> Digest;

    /// @brief Opaque per-algorithm state; defined in the implementation file.
    struct Impl;

  private:
    Hasher(Digest kind, std::unique_ptr<Impl> impl);
    Digest kind_ = Digest::Sha256;
    std::unique_ptr<Impl> impl_;
};

/// @brief Hash a whole buffer.
/// @param bytes Input.
/// @param kind Algorithm.
/// @return Lowercase hex digest; empty when the algorithm is unavailable.
[[nodiscard]] auto hash_bytes(std::span<const std::uint8_t> bytes, Digest kind) -> std::string;

/// @brief Hash one file through the io layer's buffered reader.
/// @param path UTF-8 path.
/// @param kind Algorithm.
/// @return Hex digest, or the io error when the file cannot be read.
[[nodiscard]] auto hash_file(const std::string &path, Digest kind) -> Result<std::string>;

}  // namespace az::tools
