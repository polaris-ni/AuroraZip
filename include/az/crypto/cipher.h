#pragma once

/// @file az/crypto/cipher.h
/// @brief Symmetric primitives behind encrypted containers (05 §1, TASK.md T2.1).
///
/// The product owns the key schedule, the modes and the key derivation; the 7z SDK's
/// public-domain `Aes.c` / `Sha1.c` contribute only the block cipher and the hash core
/// (cmake/AddThirdParty.cmake). Keeping the mode logic here means every container uses
/// the same counter convention and the same wipe rules:
///  - key bytes live in `SessionKey` (or on the stack) and are wiped through
///    `secure_wipe` before release; no key material is ever stored in a text type;
///  - AES-CTR starts at counter 1 with a 16-byte little-endian counter block, which is
///    the convention WinZip AE and 7z AES both use, so one stream class serves both;
///  - HMAC-SHA1 runs over ciphertext, as the AE specification requires, and the caller
///    decides where the 10-byte truncation happens.
///
/// Builds without the SDK (`AZ_HAVE_7Z_CONTAINER` off) still compile: the factories
/// report `FormatUnsupported` instead of silently producing weak output.

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "az/error.h"

namespace az::crypto {

/// @brief Fill a buffer from the operating system CSPRNG (05 §1, T2.4).
///
/// Windows calls `BCryptGenRandom` with the system-preferred RNG; POSIX reads the kernel
/// entropy device. There is no fallback to a user-space PRNG on purpose: a salt that is
/// predictable weakens AE more than a hard failure does.
/// @param out Destination buffer.
/// @param length Byte count; 0 is a successful no-op.
/// @return Success, or the io/crypto error when no entropy source answers.
[[nodiscard]] auto fill_random(unsigned char *out, std::size_t length) -> Result<void>;

/// @brief AES-CTR keystream applicator (128/192/256-bit keys).
///
/// One instance serves one stream. `process()` XORs the keystream into the buffer in
/// place; callers encrypt and decrypt with the same call because CTR is symmetric. Partial
/// blocks are handled internally, so any chunking is equivalent to one whole-buffer call.
class AesCtr final {
  public:
    /// @brief Empty instance; `init()` must succeed before `process()` is called.
    AesCtr() noexcept;
    ~AesCtr();

    AesCtr(const AesCtr &) = delete;
    auto operator=(const AesCtr &) -> AesCtr & = delete;
    AesCtr(AesCtr &&) = delete;
    auto operator=(AesCtr &&) -> AesCtr & = delete;

    /// @brief Install the key and the initial counter block.
    /// @param key 16, 24 or 32 bytes.
    /// @param iv 16-byte counter block; AE uses all zeroes and lets the mode count from 1.
    /// @return Success, JobspecInvalid for a bad key/iv length, FormatUnsupported when the
    ///         build has no AES backend.
    auto init(std::span<const std::byte> key, std::span<const std::byte> iv) -> Result<void>;

    /// @brief XOR the next keystream bytes into `data`.
    /// @param data Buffer to transform in place.
    /// @param size Byte count; may be any length.
    void process(std::uint8_t *data, std::size_t size) noexcept;

    /// @brief Whether `init()` succeeded (diagnostics only).
    /// @return true when a key is installed.
    [[nodiscard]] auto ready() const noexcept -> bool;

  private:
    struct Impl;

    std::unique_ptr<Impl> impl_;
};

/// @brief Incremental plain SHA-1 (FIPS 180-4), for containers that identify payload by it.
///
/// WIM single-instances its blobs by SHA-1, so the WIM reader both looks blobs up by digest
/// and re-checks every stream it hands out (TASK.md T1.6). This is a plain hash: unlike
/// `HmacSha1` it keys nothing, so it carries no wipe obligations and lives behind the same
/// backend gate (`AZ_HAVE_7Z_CONTAINER`, the SDK's public-domain `Sha1.c`).
class Sha1 final {
  public:
    /// @brief Empty instance; `ready()` reports whether a backend exists.
    Sha1() noexcept;
    ~Sha1();

    Sha1(const Sha1 &) = delete;
    auto operator=(const Sha1 &) -> Sha1 & = delete;
    Sha1(Sha1 &&) = delete;
    auto operator=(Sha1 &&) -> Sha1 & = delete;

    /// @brief Whether this build can hash (false without the SDK's SHA-1 core).
    /// @return true when `update()`/`finish()` work.
    [[nodiscard]] auto ready() const noexcept -> bool;

    /// @brief Absorb message bytes.
    /// @param data Bytes to absorb; may be nullptr when `size` is 0.
    /// @param size Byte count.
    void update(const std::uint8_t *data, std::size_t size) noexcept;

    /// @brief Complete the digest.
    /// @return 20 digest bytes, or FormatUnsupported when there is no backend.
    [[nodiscard]] auto finish() -> Result<std::array<std::uint8_t, 20>>;

  private:
    struct Impl;

    std::unique_ptr<Impl> impl_;
};

/// @brief Incremental HMAC-SHA1 (RFC 2104) over ciphertext.
class HmacSha1 final {
  public:
    /// @brief Empty instance; `init()` must succeed before `update()`.
    HmacSha1() noexcept;
    ~HmacSha1();

    HmacSha1(const HmacSha1 &) = delete;
    auto operator=(const HmacSha1 &) -> HmacSha1 & = delete;
    HmacSha1(HmacSha1 &&) = delete;
    auto operator=(HmacSha1 &&) -> HmacSha1 & = delete;

    /// @brief Install the MAC key (any length; long keys are hashed per RFC 2104).
    /// @param key Key bytes, read once.
    /// @return Success, or FormatUnsupported when the build has no SHA-1 backend.
    auto init(std::span<const std::byte> key) -> Result<void>;

    /// @brief Absorb message bytes.
    /// @param data Bytes to absorb.
    /// @param size Byte count.
    void update(const std::uint8_t *data, std::size_t size) noexcept;

    /// @brief Complete the MAC.
    /// @return 20-byte digest; AE truncates to its first 10 bytes.
    /// @note The instance is spent afterwards; a second call needs a fresh `init()`.
    [[nodiscard]] auto digest() noexcept -> std::array<std::uint8_t, 20>;

  private:
    struct Impl;

    std::unique_ptr<Impl> impl_;
};

/// @brief Derived key material that wipes itself on release.
///
/// Returned by the KDF so a caller never has to remember `secure_wipe`: the vector's
/// storage is zeroed in the destructor and before every move-assignment.
class SessionKey final {
  public:
    SessionKey() noexcept = default;
    ~SessionKey();

    SessionKey(const SessionKey &) = delete;
    auto operator=(const SessionKey &) -> SessionKey & = delete;
    SessionKey(SessionKey &&other) noexcept;
    auto operator=(SessionKey &&other) noexcept -> SessionKey &;

    /// @brief Read-only view of the derived bytes.
    /// @return Span over the key material.
    [[nodiscard]] auto bytes() const noexcept -> std::span<const std::byte>;

    /// @brief Byte count.
    /// @return Key length.
    [[nodiscard]] auto size() const noexcept -> std::size_t;

  private:
    std::vector<std::byte> bytes_;

    friend auto pbkdf2_hmac_sha1(std::span<const std::byte>, std::span<const std::byte>, unsigned,
                                 std::size_t) -> Result<SessionKey>;
    friend auto sevenz_kdf_sha256(std::span<const std::byte>, std::span<const std::byte>, unsigned)
        -> Result<SessionKey>;
};

/// @brief AES-CBC over whole blocks, the mode 7z AES-256 uses (05 §1, T2.1).
///
/// 7z encrypts a pack stream with zero padding to the block boundary and stores the
/// unpadded length in the header, so `process()` only takes whole blocks; the caller
/// truncates. One instance serves one stream: the chaining state lives in the slate, so
/// chunked calls are equivalent to one whole-buffer call.
class AesCbc final {
  public:
    /// @brief Empty instance; `init()` must succeed before `process()` is called.
    AesCbc() noexcept;
    ~AesCbc();

    AesCbc(const AesCbc &) = delete;
    auto operator=(const AesCbc &) -> AesCbc & = delete;
    AesCbc(AesCbc &&) = delete;
    auto operator=(AesCbc &&) -> AesCbc & = delete;

    /// @brief Install the key, the IV and the direction.
    /// @param key 16, 24 or 32 bytes.
    /// @param iv 16-byte IV; 7z stores it in the coder properties.
    /// @param decrypt true selects the decrypt schedule (Aes_SetKey_Dec).
    /// @return Success, JobspecInvalid for a bad length, FormatUnsupported without AES.
    auto init(std::span<const std::byte> key, std::span<const std::byte> iv, bool decrypt) -> Result<void>;

    /// @brief Transform whole blocks in place.
    /// @param data Buffer to transform in place.
    /// @param size Byte count; a non-multiple of 16 is ignored (caller contract).
    void process(std::uint8_t *data, std::size_t size) noexcept;

    /// @brief Whether `init()` succeeded (diagnostics only).
    /// @return true when a key is installed.
    [[nodiscard]] auto ready() const noexcept -> bool;

  private:
    struct Impl;

    std::unique_ptr<Impl> impl_;
};

/// @brief PBKDF2 with HMAC-SHA1 (RFC 2898), the derivation WinZip AE specifies.
/// @param password Password bytes.
/// @param salt Salt bytes (8/12/16 for AE; 16 for 7z).
/// @param iterations Round count; AE uses 1000. Zero is treated as one.
/// @param out_bytes Derived length; AE asks for 2*key + 2 bytes.
/// @return Key material, or FormatUnsupported when the build has no SHA-1 backend.
[[nodiscard]] auto pbkdf2_hmac_sha1(std::span<const std::byte> password, std::span<const std::byte> salt,
                                   unsigned iterations, std::size_t out_bytes) -> Result<SessionKey>;

/// @brief 7z AES key derivation: SHA-256 over `2^cycles_power` `salt|password|counter` records.
///
/// This is 7-Zip's own scheme (CKeyInfo::CalcKey), not PBKDF2: every round contributes a
/// record to one running SHA-256, and the final digest is the key. `counter` is an 8-byte
/// little-endian round index whose upper half stays zero. `0x3F` selects the "no KDF"
/// variant, where the key is `salt|password` zero-padded to 32 bytes.
///
/// 7-Zip hashes the password as **UTF-16LE**, not as the bytes the CLI received, so this
/// function transcodes `password` (UTF-8) first; callers pass `SecureBuffer::bytes()`.
/// @param password Password as UTF-8 bytes.
/// @param salt Salt bytes (0..16; 7-Zip's own encoder writes none by default).
/// @param cycles_power log2 of the round count; 0x3F means "raw key material".
/// @return 32-byte key, or FormatUnsupported outside the supported cycle range.
[[nodiscard]] auto sevenz_kdf_sha256(std::span<const std::byte> password, std::span<const std::byte> salt,
                                     unsigned cycles_power) -> Result<SessionKey>;

}  // namespace az::crypto
