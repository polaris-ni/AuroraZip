/// @file src/core/crypto/cipher.cpp
/// @brief AES-CTR / HMAC-SHA1 / PBKDF2 / CSPRNG behind encrypted containers (T2.1).
///
/// The block cipher and the hash core come from the 7z SDK's public-domain C files
/// (`Aes.c`, `AesOpt.c`, `Sha1.c`, `Sha1Opt.c`, already compiled into `az_7zsdk`). This
/// file owns everything the *format* depends on: the counter convention (little-endian
/// counter starting at 1), the HMAC padding schedule, PBKDF2 blocking and the wipe rules.
///
/// Two SDK details matter for correctness:
///  - `Aes_SetKey_Enc` writes the key mode word and the round keys at `p[4...]`, while
///    `AesCbc_Init` writes only the 16-byte counter at `p[0...3]`, so the 272-byte slate is
///    laid out exactly as `AES_NUM_IVMRK_WORDS` documents;
///  - `AesCtr_Code` increments the counter *before* encrypting the block, so an all-zero
///    counter block yields counter 1 for the first block -- the WinZip AE and 7z AES
///    convention.

#include "az/crypto/cipher.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <utility>

#include "az/crypto/password.h"

#if defined(AZ_HAVE_7Z_CONTAINER)
#include <Aes.h>
#include <Sha1.h>
#include <Sha256.h>
#else
// Without the SDK the factories below report FormatUnsupported; no table setup is needed.
#endif

#if defined(_WIN32)
#include <windows.h>
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace az::crypto {
namespace {

#if defined(AZ_HAVE_7Z_CONTAINER)

/// @brief One-time SDK table setup (neither `AesGenTables` nor `Sha1Prepare` is re-entrant).
void prepare_once() {
    static std::once_flag once;
    std::call_once(once, []() {
        AesGenTables();
        Sha1Prepare();
        Sha256Prepare();
    });
}

/// @brief Copy of a mid-stream SHA-1 state, so `digest()` never consumes one.
using Sha1State = CSha1;

/// @brief Absorb `size` bytes into a SHA-1 state.
void absorb(Sha1State &state, const std::byte *data, std::size_t size) {
    if (size == 0) {
        return;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): SDK 的 C 接口取 const Byte*，字节语义不变
    Sha1_Update(&state, reinterpret_cast<const Byte *>(data), size);
}

/// @brief Complete a state into a 20-byte digest.
void finish(Sha1State &state, std::uint8_t *out) {
    std::array<Byte, 20> digest{};
    Sha1_Final(&state, digest.data());
    std::memcpy(out, digest.data(), digest.size());
    secure_wipe(digest.data(), digest.size());
}

#endif

}  // namespace

// ------------------------------------------------------------------ random

auto fill_random(unsigned char *out, std::size_t length) -> Result<void> {
    if (length == 0) {
        return Result<void>::success();
    }
    if (out == nullptr) {
        return Result<void>::failure(make_error(AzErrorCode::Unknown, "crypto: null random destination"));
    }
#if defined(_WIN32)
    // BCryptGenRandom with the system-preferred RNG: the approved CSPRNG entry point
    // (05 §1, T2.4). ULONG is the Win32 length type; the cap keeps the cast exact.
    const auto want = static_cast<ULONG>(length);
    if (::BCryptGenRandom(nullptr, out, want, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        return Result<void>::failure(make_error(AzErrorCode::Unknown, "crypto: BCryptGenRandom failed",
                                                "the system RNG is unavailable; encryption cannot proceed safely"));
    }
    return Result<void>::success();
#else
    const int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd < 0) {
        return Result<void>::failure(make_error(AzErrorCode::Unknown, "crypto: /dev/urandom is not readable"));
    }
    std::size_t done = 0;
    while (done < length) {
        const auto got = ::read(fd, out + done, length - done);
        if (got <= 0) {
            ::close(fd);
            return Result<void>::failure(make_error(AzErrorCode::Unknown, "crypto: entropy read failed"));
        }
        done += static_cast<std::size_t>(got);
    }
    ::close(fd);
    return Result<void>::success();
#endif
}

// -------------------------------------------------------------------- AES

struct AesCtr::Impl {
#if defined(AZ_HAVE_7Z_CONTAINER)
    /// iv(4 words) | key mode + round keys (64 words): the layout Aes.h documents.
    alignas(16) UInt32 slate[AES_NUM_IVMRK_WORDS] = {};
    /// Current keystream block; 16 means "no unconsumed bytes".
    alignas(16) std::array<std::uint8_t, AES_BLOCK_SIZE> keystream{};
    std::size_t pos = AES_BLOCK_SIZE;
#else
    std::size_t unused = 0;
#endif
};

AesCtr::AesCtr() noexcept = default;

AesCtr::~AesCtr() {
    if (impl_ != nullptr) {
#if defined(AZ_HAVE_7Z_CONTAINER)
        secure_wipe(impl_->slate, sizeof(impl_->slate));
        secure_wipe(impl_->keystream.data(), impl_->keystream.size());
#endif
    }
}

auto AesCtr::init(std::span<const std::byte> key, std::span<const std::byte> iv) -> Result<void> {
    if (key.size() != 16 && key.size() != 24 && key.size() != 32) {
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "crypto: AES key must be 16, 24 or 32 bytes",
                                               "the AE strength byte selects the key length"));
    }
    if (iv.size() != 16) {
        return Result<void>::failure(
            make_error(AzErrorCode::JobspecInvalid, "crypto: AES counter block must be 16 bytes"));
    }
#if defined(AZ_HAVE_7Z_CONTAINER)
    prepare_once();
    impl_ = std::make_unique<Impl>();
    Aes_SetKey_Enc(impl_->slate + 4, reinterpret_cast<const Byte *>(key.data()), static_cast<unsigned>(key.size()));
    AesCbc_Init(impl_->slate, reinterpret_cast<const Byte *>(iv.data()));
    impl_->pos = AES_BLOCK_SIZE;
    return Result<void>::success();
#else
    static_cast<void>(key);
    static_cast<void>(iv);
    return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "crypto: this build has no AES backend",
                                            "rebuild with AZ_WITH_7ZSDK=ON"));
#endif
}

void AesCtr::process(std::uint8_t *data, std::size_t size) noexcept {
#if defined(AZ_HAVE_7Z_CONTAINER)
    if (impl_ == nullptr || data == nullptr) {
        return;
    }
    std::size_t at = 0;
    while (at < size) {
        if (impl_->pos == AES_BLOCK_SIZE) {
            impl_->keystream.fill(0);
            AesCtr_Code(impl_->slate, impl_->keystream.data(), 1);
            impl_->pos = 0;
        }
        while (at < size && impl_->pos < AES_BLOCK_SIZE) {
            data[at] ^= impl_->keystream[impl_->pos];
            ++at;
            ++impl_->pos;
        }
    }
#else
    static_cast<void>(data);
    static_cast<void>(size);
#endif
}

auto AesCtr::ready() const noexcept -> bool { return impl_ != nullptr; }

// -------------------------------------------------------------- plain SHA-1

struct Sha1::Impl {
#if defined(AZ_HAVE_7Z_CONTAINER)
    CSha1 state{};
#endif
};

Sha1::Sha1() noexcept {
#if defined(AZ_HAVE_7Z_CONTAINER)
    prepare_once();
    impl_ = std::make_unique<Impl>();
    Sha1_Init(&impl_->state);
#endif
}

Sha1::~Sha1() = default;

auto Sha1::ready() const noexcept -> bool { return impl_ != nullptr; }

void Sha1::update(const std::uint8_t *data, std::size_t size) noexcept {
#if defined(AZ_HAVE_7Z_CONTAINER)
    if (impl_ == nullptr || size == 0) {
        return;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): SDK 的 C 接口取 const Byte*，字节语义不变
    Sha1_Update(&impl_->state, reinterpret_cast<const Byte *>(data), size);
#else
    static_cast<void>(data);
    static_cast<void>(size);
#endif
}

auto Sha1::finish() -> Result<std::array<std::uint8_t, 20>> {
#if defined(AZ_HAVE_7Z_CONTAINER)
    if (impl_ == nullptr) {
        return Result<std::array<std::uint8_t, 20>>::failure(
            make_error(AzErrorCode::FormatUnsupported, "crypto: this build has no SHA-1 backend"));
    }
    std::array<std::uint8_t, 20> out{};
    ::az::crypto::finish(impl_->state, out.data());
    return Result<std::array<std::uint8_t, 20>>::success(out);
#else
    return Result<std::array<std::uint8_t, 20>>::failure(
        make_error(AzErrorCode::FormatUnsupported, "crypto: this build has no SHA-1 backend",
                   "rebuild with AZ_WITH_7ZSDK=ON"));
#endif
}

// -------------------------------------------------------------- HMAC-SHA1

struct HmacSha1::Impl {
#if defined(AZ_HAVE_7Z_CONTAINER)
    /// Inner state already primed with `key ^ 0x36`.
    CSha1 inner{};
    /// Outer state already primed with `key ^ 0x5c`.
    CSha1 outer{};
#endif
};

HmacSha1::HmacSha1() noexcept = default;

HmacSha1::~HmacSha1() {
    if (impl_ != nullptr) {
#if defined(AZ_HAVE_7Z_CONTAINER)
        secure_wipe(&impl_->inner, sizeof(impl_->inner));
        secure_wipe(&impl_->outer, sizeof(impl_->outer));
#endif
    }
}

auto HmacSha1::init(std::span<const std::byte> key) -> Result<void> {
#if defined(AZ_HAVE_7Z_CONTAINER)
    prepare_once();
    constexpr std::size_t kBlock = 64;
    std::array<std::byte, kBlock> block{};
    if (key.size() > kBlock) {
        // RFC 2104: long keys are hashed first.
        CSha1 hasher{};
        Sha1_Init(&hasher);
        absorb(hasher, key.data(), key.size());
        std::array<std::uint8_t, 20> digest{};
        finish(hasher, digest.data());
        std::memcpy(block.data(), digest.data(), digest.size());
        secure_wipe(digest.data(), digest.size());
        secure_wipe(&hasher, sizeof(hasher));
    } else {
        std::memcpy(block.data(), key.data(), key.size());
    }
    impl_ = std::make_unique<Impl>();
    std::array<std::byte, kBlock> ipad{};
    std::array<std::byte, kBlock> opad{};
    for (std::size_t i = 0; i < kBlock; ++i) {
        const auto raw = static_cast<unsigned>(block[i]);
        ipad[i] = static_cast<std::byte>(raw ^ 0x36U);
        opad[i] = static_cast<std::byte>(raw ^ 0x5CU);
    }
    Sha1_Init(&impl_->inner);
    absorb(impl_->inner, ipad.data(), ipad.size());
    Sha1_Init(&impl_->outer);
    absorb(impl_->outer, opad.data(), opad.size());
    secure_wipe(block.data(), block.size());
    secure_wipe(ipad.data(), ipad.size());
    secure_wipe(opad.data(), opad.size());
    return Result<void>::success();
#else
    static_cast<void>(key);
    return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "crypto: this build has no SHA-1 backend",
                                            "rebuild with AZ_WITH_7ZSDK=ON"));
#endif
}

void HmacSha1::update(const std::uint8_t *data, std::size_t size) noexcept {
#if defined(AZ_HAVE_7Z_CONTAINER)
    if (impl_ == nullptr || size == 0) {
        return;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): SDK 的 C 接口取 const Byte*，字节语义不变
    Sha1_Update(&impl_->inner, reinterpret_cast<const Byte *>(data), size);
#else
    static_cast<void>(data);
    static_cast<void>(size);
#endif
}

auto HmacSha1::digest() noexcept -> std::array<std::uint8_t, 20> {
    std::array<std::uint8_t, 20> out{};
#if defined(AZ_HAVE_7Z_CONTAINER)
    if (impl_ == nullptr) {
        return out;
    }
    // Copy both states: the outer one stays pristine so a second digest() is still exact
    // for callers that ask twice by mistake.
    CSha1 inner = impl_->inner;
    std::array<std::uint8_t, 20> middle{};
    finish(inner, middle.data());
    secure_wipe(&inner, sizeof(inner));
    CSha1 outer = impl_->outer;
    absorb(outer, reinterpret_cast<const std::byte *>(middle.data()), middle.size());
    finish(outer, out.data());
    secure_wipe(&outer, sizeof(outer));
    secure_wipe(middle.data(), middle.size());
#endif
    return out;
}

// --------------------------------------------------------------- PBKDF2

SessionKey::~SessionKey() {
    if (!bytes_.empty()) {
        secure_wipe(bytes_.data(), bytes_.size());
    }
}

SessionKey::SessionKey(SessionKey &&other) noexcept : bytes_(std::move(other.bytes_)) { other.bytes_.clear(); }

auto SessionKey::operator=(SessionKey &&other) noexcept -> SessionKey & {
    if (this != &other) {
        if (!bytes_.empty()) {
            secure_wipe(bytes_.data(), bytes_.size());
        }
        bytes_ = std::move(other.bytes_);
        other.bytes_.clear();
    }
    return *this;
}

auto SessionKey::bytes() const noexcept -> std::span<const std::byte> { return bytes_; }

auto SessionKey::size() const noexcept -> std::size_t { return bytes_.size(); }

auto pbkdf2_hmac_sha1(std::span<const std::byte> password, std::span<const std::byte> salt, unsigned iterations,
                     std::size_t out_bytes) -> Result<SessionKey> {
#if defined(AZ_HAVE_7Z_CONTAINER)
    prepare_once();
    constexpr std::size_t kBlock = 64;
    constexpr std::size_t kDigest = 20;
    if (iterations == 0) {
        iterations = 1;
    }

    // HMAC key schedule: keys longer than the block are hashed first (RFC 2104), then
    // the two padded states are built once and copied per round.
    std::array<std::byte, kBlock> block{};
    if (password.size() > kBlock) {
        CSha1 hasher{};
        Sha1_Init(&hasher);
        absorb(hasher, password.data(), password.size());
        std::array<std::uint8_t, kDigest> digest{};
        finish(hasher, digest.data());
        std::memcpy(block.data(), digest.data(), digest.size());
        secure_wipe(digest.data(), digest.size());
        secure_wipe(&hasher, sizeof(hasher));
    } else {
        std::memcpy(block.data(), password.data(), password.size());
    }

    CSha1 ipad_state{};
    CSha1 opad_state{};
    Sha1_Init(&ipad_state);
    Sha1_Init(&opad_state);
    {
        std::array<std::byte, kBlock> pad{};
        for (std::size_t i = 0; i < kBlock; ++i) {
            pad[i] = static_cast<std::byte>(static_cast<unsigned>(block[i]) ^ 0x36U);
        }
        absorb(ipad_state, pad.data(), pad.size());
        for (std::size_t i = 0; i < kBlock; ++i) {
            pad[i] = static_cast<std::byte>(static_cast<unsigned>(block[i]) ^ 0x5CU);
        }
        absorb(opad_state, pad.data(), pad.size());
        secure_wipe(pad.data(), pad.size());
    }
    secure_wipe(block.data(), block.size());

    SessionKey key;
    if (out_bytes == 0) {
        secure_wipe(&ipad_state, sizeof(ipad_state));
        secure_wipe(&opad_state, sizeof(opad_state));
        return Result<SessionKey>::success(std::move(key));
    }
    key.bytes_.resize(out_bytes);

    // One full HMAC over `msg`, starting from the precomputed padded states.
    const auto mac = [&ipad_state, &opad_state](const std::byte *msg, std::size_t size, std::uint8_t *out) {
        CSha1 inner = ipad_state;
        absorb(inner, msg, size);
        std::array<std::uint8_t, kDigest> middle{};
        finish(inner, middle.data());
        secure_wipe(&inner, sizeof(inner));
        CSha1 outer = opad_state;
        absorb(outer, reinterpret_cast<const std::byte *>(middle.data()), middle.size());
        finish(outer, out);
        secure_wipe(&outer, sizeof(outer));
        secure_wipe(middle.data(), middle.size());
    };

    std::array<std::uint8_t, kDigest> u{};
    std::array<std::uint8_t, kDigest> next{};
    const std::size_t blocks = (out_bytes + kDigest - 1) / kDigest;
    std::vector<std::byte> first_message(salt.size() + 4);
    for (std::size_t index = 1; index <= blocks; ++index) {
        // U1 = HMAC(password, salt || INT_32_BE(index)); Ui = HMAC(password, U(i-1)).
        std::memcpy(first_message.data(), salt.data(), salt.size());
        first_message[salt.size() + 0] = std::byte{0};
        first_message[salt.size() + 1] = std::byte{0};
        first_message[salt.size() + 2] = static_cast<std::byte>((index >> 8) & 0xFFU);
        first_message[salt.size() + 3] = static_cast<std::byte>(index & 0xFFU);
        mac(first_message.data(), first_message.size(), u.data());
        std::array<std::uint8_t, kDigest> t = u;
        for (unsigned round = 1; round < iterations; ++round) {
            mac(reinterpret_cast<const std::byte *>(u.data()), u.size(), next.data());
            u = next;
            for (std::size_t i = 0; i < kDigest; ++i) {
                t[i] ^= u[i];
            }
        }
        const std::size_t offset = (index - 1) * kDigest;
        const std::size_t take = std::min(kDigest, out_bytes - offset);
        std::memcpy(reinterpret_cast<std::uint8_t *>(key.bytes_.data()) + offset, t.data(), take);
        secure_wipe(t.data(), t.size());
    }
    secure_wipe(u.data(), u.size());
    secure_wipe(next.data(), next.size());
    secure_wipe(first_message.data(), first_message.size());
    secure_wipe(&ipad_state, sizeof(ipad_state));
    secure_wipe(&opad_state, sizeof(opad_state));
    return Result<SessionKey>::success(std::move(key));
#else
    static_cast<void>(password);
    static_cast<void>(salt);
    static_cast<void>(iterations);
    static_cast<void>(out_bytes);
    return Result<SessionKey>::failure(make_error(AzErrorCode::FormatUnsupported, "crypto: this build has no SHA-1 backend",
                                                  "rebuild with AZ_WITH_7ZSDK=ON"));
#endif
}

// --------------------------------------------------------------- AES-CBC (7z)

struct AesCbc::Impl {
#if defined(AZ_HAVE_7Z_CONTAINER)
    /// iv(4 words) | keyMode + round keys, same slate as AesCtr (Aes.h).
    alignas(16) UInt32 slate[AES_NUM_IVMRK_WORDS] = {};
    bool decrypt = false;
    /// Aligned staging area: the SDK CBC entry points require a 16-byte aligned buffer,
    /// while container callers hand us plain byte spans.
    alignas(16) std::array<std::uint8_t, 4096> scratch{};
#else
    std::size_t unused = 0;
#endif
};

AesCbc::AesCbc() noexcept = default;

AesCbc::~AesCbc() {
    if (impl_ != nullptr) {
#if defined(AZ_HAVE_7Z_CONTAINER)
        secure_wipe(impl_->slate, sizeof(impl_->slate));
        secure_wipe(impl_->scratch.data(), impl_->scratch.size());
#endif
    }
}

auto AesCbc::init(std::span<const std::byte> key, std::span<const std::byte> iv, bool decrypt) -> Result<void> {
    if (key.size() != 16 && key.size() != 24 && key.size() != 32) {
        return Result<void>::failure(
            make_error(AzErrorCode::JobspecInvalid, "crypto: AES key must be 16, 24 or 32 bytes"));
    }
    if (iv.size() != 16) {
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "crypto: AES-CBC IV must be 16 bytes"));
    }
#if defined(AZ_HAVE_7Z_CONTAINER)
    prepare_once();
    impl_ = std::make_unique<Impl>();
    impl_->decrypt = decrypt;
    const Byte *key_bytes = reinterpret_cast<const Byte *>(key.data());
    if (decrypt) {
        Aes_SetKey_Dec(impl_->slate + 4, key_bytes, static_cast<unsigned>(key.size()));
    } else {
        Aes_SetKey_Enc(impl_->slate + 4, key_bytes, static_cast<unsigned>(key.size()));
    }
    AesCbc_Init(impl_->slate, reinterpret_cast<const Byte *>(iv.data()));
    return Result<void>::success();
#else
    static_cast<void>(decrypt);
    return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "crypto: this build has no AES backend",
                                            "rebuild with AZ_WITH_7ZSDK=ON"));
#endif
}

void AesCbc::process(std::uint8_t *data, std::size_t size) noexcept {
#if defined(AZ_HAVE_7Z_CONTAINER)
    if (impl_ == nullptr || data == nullptr) {
        return;
    }
    const std::size_t blocks = size / AES_BLOCK_SIZE;
    const auto code = impl_->decrypt ? g_AesCbc_Decode : g_AesCbc_Encode;
    std::size_t done = 0;
    while (done < blocks) {
        const std::size_t chunk = std::min(blocks - done, impl_->scratch.size() / AES_BLOCK_SIZE);
        const std::size_t bytes = chunk * AES_BLOCK_SIZE;
        std::memcpy(impl_->scratch.data(), data + done * AES_BLOCK_SIZE, bytes);
        code(impl_->slate, impl_->scratch.data(), chunk);
        std::memcpy(data + done * AES_BLOCK_SIZE, impl_->scratch.data(), bytes);
        done += chunk;
    }
    secure_wipe(impl_->scratch.data(), impl_->scratch.size());
#else
    static_cast<void>(data);
    static_cast<void>(size);
#endif
}

auto AesCbc::ready() const noexcept -> bool { return impl_ != nullptr; }

// ------------------------------------------------------------ 7z SHA-256 KDF

namespace {

#if defined(AZ_HAVE_7Z_CONTAINER)
/// @brief Feed each UTF-16LE code unit derived from UTF-8 `text` to `sink`.
///
/// 7-Zip hashes the password as UTF-16LE (`CKeyInfo::CalcKey` receives the
/// `UnicodeString` bytes), so every KDF below has to transcode first. Malformed UTF-8
/// maps to U+FFFD; the CLI only produces valid UTF-8, this is just a guard.
template <typename Sink>
void for_each_utf16le_unit(std::span<const std::byte> text, Sink &&sink) {
    std::size_t i = 0;
    while (i < text.size()) {
        std::uint32_t b0 = static_cast<std::uint32_t>(text[i]);
        std::uint32_t code_point = 0;
        std::size_t extra = 0;
        if (b0 < 0x80U) {
            code_point = b0;
        } else if ((b0 & 0xE0U) == 0xC0U) {
            code_point = b0 & 0x1FU;
            extra = 1;
        } else if ((b0 & 0xF0U) == 0xE0U) {
            code_point = b0 & 0x0FU;
            extra = 2;
        } else if ((b0 & 0xF8U) == 0xF0U) {
            code_point = b0 & 0x07U;
            extra = 3;
        } else {
            code_point = 0xFFFDU;
        }
        bool valid = extra == 0 || i + extra < text.size();
        for (std::size_t k = 1; valid && k <= extra; ++k) {
            const std::uint32_t cont = static_cast<std::uint32_t>(text[i + k]);
            if ((cont & 0xC0U) != 0x80U) {
                valid = false;
            } else {
                code_point = (code_point << 6) | (cont & 0x3FU);
            }
        }
        i += valid ? extra + 1 : 1;
        if (!valid) {
            code_point = 0xFFFDU;
        }
        if (code_point >= 0x10000U) {
            code_point -= 0x10000U;
            sink(static_cast<std::uint16_t>(0xD800U + (code_point >> 10)));
            sink(static_cast<std::uint16_t>(0xDC00U + (code_point & 0x3FFU)));
        } else {
            sink(static_cast<std::uint16_t>(code_point));
        }
    }
}

/// @brief 7z record order is `salt | password(UTF-16LE) | counter`, repeated per round.
auto sevenz_record_hash(std::span<const std::byte> password, std::span<const std::byte> salt,
                        std::uint32_t rounds) -> std::array<std::uint8_t, 32> {
    std::array<std::uint8_t, 32> digest{};
    CSha256 sha{};
    Sha256_Init(&sha);
    std::uint8_t stage[64] = {};
    std::size_t staged = 0;
    for (std::uint32_t round = 0; round < rounds; ++round) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): SDK 的 C 接口取 const Byte*，字节语义不变
        const Byte *salt_bytes = reinterpret_cast<const Byte *>(salt.data());
        std::uint8_t counter[8] = {};
        for (unsigned i = 0; i < 4; ++i) {
            counter[i] = static_cast<std::uint8_t>((round >> (8 * i)) & 0xFFU);
        }
        if (!salt.empty()) {
            Sha256_Update(&sha, salt_bytes, salt.size());
        }
        staged = 0;
        auto stage_unit = [&](std::uint16_t unit) {
            stage[staged++] = static_cast<std::uint8_t>(unit & 0xFFU);
            stage[staged++] = static_cast<std::uint8_t>((unit >> 8) & 0xFFU);
            if (staged == sizeof(stage)) {
                Sha256_Update(&sha, stage, staged);
                staged = 0;
            }
        };
        for_each_utf16le_unit(password, stage_unit);
        if (staged != 0) {
            Sha256_Update(&sha, stage, staged);
        }
        Sha256_Update(&sha, counter, sizeof(counter));
    }
    secure_wipe(stage, sizeof(stage));
    Sha256_Final(&sha, digest.data());
    secure_wipe(&sha, sizeof(sha));
    return digest;
}
#endif

}  // namespace

auto sevenz_kdf_sha256(std::span<const std::byte> password, std::span<const std::byte> salt,
                       unsigned cycles_power) -> Result<SessionKey> {
#if defined(AZ_HAVE_7Z_CONTAINER)
    prepare_once();
    if (salt.size() > 16) {
        return Result<SessionKey>::failure(
            make_error(AzErrorCode::FormatUnsupported, "crypto: 7z salt longer than 16 bytes"));
    }
    SessionKey key;
    key.bytes_.resize(32);
    if (cycles_power == 0x3Fu) {
        // "No KDF" variant: salt then UTF-16LE password, zero padded / truncated to
        // 32 bytes.
        std::size_t at = 0;
        for (std::size_t i = 0; i < salt.size() && at < key.bytes_.size(); ++i) {
            key.bytes_[at++] = salt[i];
        }
        auto key_unit = [&](std::uint16_t unit) {
            if (at < key.bytes_.size()) {
                key.bytes_[at++] = static_cast<std::byte>(unit & 0xFFU);
            }
            if (at < key.bytes_.size()) {
                key.bytes_[at++] = static_cast<std::byte>((unit >> 8) & 0xFFU);
            }
        };
        for_each_utf16le_unit(password, key_unit);
        return Result<SessionKey>::success(std::move(key));
    }
    if (cycles_power > 24U) {
        // 7-Zip refuses above 2^24 as well (k_NumCyclesPower_Supported_MAX).
        return Result<SessionKey>::failure(
            make_error(AzErrorCode::FormatUnsupported, "crypto: 7z KDF cycles beyond the supported maximum"));
    }
    auto digest = sevenz_record_hash(password, salt, 1U << cycles_power);
    std::memcpy(key.bytes_.data(), digest.data(), key.bytes_.size());
    secure_wipe(digest.data(), digest.size());
    return Result<SessionKey>::success(std::move(key));
#else
    static_cast<void>(password);
    static_cast<void>(salt);
    static_cast<void>(cycles_power);
    return Result<SessionKey>::failure(make_error(AzErrorCode::FormatUnsupported, "crypto: this build has no SHA-256 backend",
                                                  "rebuild with AZ_WITH_7ZSDK=ON"));
#endif
}

}  // namespace az::crypto
