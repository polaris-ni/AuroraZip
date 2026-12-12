/// @file src/core/format/zip.cpp
/// @brief zip container reader, product-owned parse + codec registry decode (TASK.md T1.4).
///
/// The zip central directory is parsed here in product code (DESIGN.md AZ-DES-03 keeps
/// containers ours); only the per-entry byte streams go through the codec registry,
/// where the zlib/bzip2 backends already live. The reader accepts what the spec for
/// T1.4 names -- Store/Deflate/BZip2 entries, UTF-8 flag names, ZIP64, the Extended
/// Timestamp extra -- and refuses everything else through Result instead of
/// half-working:
///  - WinZip AE-1/AE-2 entries (method 99 + extra 0x9901) decrypt through
///    `crypto::AesCtr`/PBKDF2-HMAC-SHA1 and verify the 10-byte HMAC before the entry is
///    reported complete (T2.1);
///  - ZipCrypto entries (flag bit 0, no 0x9901) decrypt on the read path only and raise
///    the `crypto-weak-zipcrypto` warning, because the mode is broken by design (05 §1);
///  - a wrong or missing password surfaces as crypto-wrong-password, which is what makes
///    the extract layer ask for one (FR-EXT-09);
///  - other methods (Deflate64, LZMA, PPMD) -> format-unsupported;
///  - codepage fallback for non-UTF-8 names is T1.12's heuristic, so bytes pass through
///    only when they are valid UTF-8.

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "az/codec/codec.h"
#include "az/crypto/cipher.h"
#include "az/crypto/password.h"
#include "az/format/registry.h"
#include "az/format/zip.h"
#include "az/io/path.h"
#include "az/io/stream.h"
#include "az/logger.h"

#if defined(AZ_HAVE_ZLIB)

#include <cstdint>

namespace az::format::zip {
namespace {

// Signatures as little-endian byte patterns (APPNOTE.TXT 4.3).
constexpr uint8_t kSigLocal[] = {0x50, 0x4B, 0x03, 0x04};
constexpr uint8_t kSigCd[] = {0x50, 0x4B, 0x01, 0x02};
constexpr uint8_t kSigEocd[] = {0x50, 0x4B, 0x05, 0x06};
constexpr uint8_t kSigEocd64[] = {0x50, 0x4B, 0x06, 0x06};
constexpr uint8_t kSigEocd64Locator[] = {0x50, 0x4B, 0x06, 0x07};

constexpr uint16_t kMethodStore = 0;
constexpr uint16_t kMethodDeflate = 8;
constexpr uint16_t kMethodBZip2 = 12;
/// Method 99 is "encrypted with a real cipher"; the actual method travels in extra 0x9901.
constexpr uint16_t kMethodAes = 99;

constexpr uint16_t kFlagEncrypted = 0x0001;
constexpr uint16_t kFlagStreamed = 0x0008;  ///< sizes live in a trailing data descriptor
constexpr uint16_t kFlagUtf8 = 0x0800;

constexpr uint16_t kExtraZip64 = 0x0001;
constexpr uint16_t kExtraExtendedTimestamp = 0x5455;
/// Info-ZIP "SD" extra: self-relative Windows SECURITY_DESCRIPTOR (FR-CMP-07).
constexpr uint16_t kExtraNtfsSecurity = 0x4453;
/// WinZip AES extra field: version, "AE", strength, real method (T2.1).
constexpr uint16_t kExtraAes = 0x9901;
constexpr std::size_t kAesExtraSize = 7;

constexpr uint64_t kZip32SizeLimit = 0xFFFFFFFFull;
constexpr uint64_t kZip32CountLimit = 0xFFFFull;
/// EOCD lives at the end; the comment can be up to 64 KiB, the record itself 22 bytes.
constexpr uint64_t kMaxEocdSearch = 0xFFFF + 22;
constexpr size_t kChunkSize = 1u << 16;
/// Sentinel for "signature not found" in the recovery scan.
constexpr uint64_t kNotFound = ~uint64_t{0};

uint16_t read_u16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

uint32_t read_u32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read_u64(const uint8_t *p) { return static_cast<uint64_t>(read_u32(p)) | (static_cast<uint64_t>(read_u32(p + 4)) << 32); }

bool sig_matches(const uint8_t *p, const uint8_t (&sig)[4]) { return std::memcmp(p, sig, 4) == 0; }

/// @brief 64-bit-safe seek/tell wrappers (MSVC long is 32 bits).
int seek_to(std::FILE *file, uint64_t pos) {
#if defined(_WIN32)
    return _fseeki64(file, static_cast<int64_t>(pos), SEEK_SET);
#else
    return fseeko(file, static_cast<off_t>(pos), SEEK_SET);
#endif
}

auto file_size(std::FILE *file) -> uint64_t {
#if defined(_WIN32)
    return static_cast<uint64_t>(_ftelli64(file));
#else
    return static_cast<uint64_t>(ftello(file));
#endif
}

bool read_exact(std::FILE *file, void *out, size_t bytes) { return std::fread(out, 1, bytes, file) == bytes; }

/// @brief seek_to returns 0 on success; wrap the comparison so call sites read as intent.
bool seek64_failed(std::FILE *file, uint64_t pos) { return seek_to(file, pos) != 0; }

/// @brief MS-DOS packed date/time (APPNOTE.TXT 4.4.6) to Unix seconds, UTC.
uint32_t dos_to_unix(uint16_t time, uint16_t date) {
    if (date == 0) {
        return 0;
    }
    const uint32_t year = 1980 + ((date >> 9) & 0x7Fu);
    const uint32_t month = (date >> 5) & 0x0Fu;
    const uint32_t day = date & 0x1Fu;
    const uint32_t hour = (time >> 11) & 0x1Fu;
    const uint32_t minute = (time >> 5) & 0x3Fu;
    // DOS seconds are 2-second ticks, matching the mtime granularity we write.
    const uint32_t second = (time & 0x1Fu) * 2;
    // days_from_civil (Howard Hinnant): days since 1970-01-01 for a y/m/d.
    const int64_t y = static_cast<int64_t>(month <= 2 ? year - 1 : year);
    const uint32_t m = month > 2 ? month - 3 : month + 9;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const uint32_t yoe = static_cast<uint32_t>(y - era * 400);
    const uint32_t doy = (153u * m + 2u) / 5u + day - 1u;
    const uint32_t doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    const int64_t days = era * 146097 + static_cast<int64_t>(doe) - 719468;
    return static_cast<uint32_t>(days * 86400 + hour * 3600 + minute * 60 + second);
}

/// @brief Parsed central-directory entry plus the offsets the sink needs.
struct ZipEntry {
    EntryInfo info;
    uint64_t local_offset = 0;
    uint64_t packed_size = 0;
    uint16_t method = kMethodStore;
    uint16_t flags = 0;
    uint16_t dos_time = 0;
    /// AES parameters from extra 0x9901; `aes` is set only when the extra parsed cleanly.
    bool aes = false;
    uint16_t aes_version = 0;  ///< 1 = AE-1 (CRC kept), 2 = AE-2 (CRC must be zero)
    uint8_t aes_strength = 0;  ///< 1 = 128-bit, 2 = 192-bit, 3 = 256-bit
    uint16_t aes_method = kMethodStore;
};

/// @brief One extra-field block after the header it belongs to.
struct ExtraField {
    uint16_t id = 0;
    std::vector<uint8_t> data;
};

auto parse_extra(const uint8_t *data, size_t size) -> std::vector<ExtraField> {
    std::vector<ExtraField> fields;
    size_t pos = 0;
    while (pos + 4 <= size) {
        ExtraField field;
        field.id = read_u16(data + pos);
        const size_t length = read_u16(data + pos + 2);
        pos += 4;
        if (pos + length > size) {
            break;
        }
        field.data.assign(data + pos, data + pos + length);
        pos += length;
        fields.push_back(std::move(field));
    }
    return fields;
}

/// @brief Absorb the WinZip AES extra field (0x9901) into an entry.
///
/// Layout: version(2) | vendor "AE"(2) | strength(1) | real method(2). Anything that does
/// not match this shape is left unparsed, so `aes` stays false and `open_entry` refuses
/// the entry as unsupported rather than guessing a layout.
/// @param field Parsed extra-field block.
/// @param entry Entry to annotate.
/// @return true when the block is a valid AES extra.
auto apply_aes_extra(const ExtraField &field, ZipEntry &entry) -> bool {
    if (field.data.size() != kAesExtraSize) {
        return false;
    }
    if (field.data[2] != 'A' || field.data[3] != 'E') {
        return false;
    }
    entry.aes = true;
    entry.aes_version = read_u16(field.data.data());
    entry.aes_strength = field.data[4];
    entry.aes_method = read_u16(field.data.data() + 5);
    return true;
}

/// @brief CRC-32 table step used by the ZipCrypto key schedule.
///
/// ZipCrypto folds the CRC-32 polynomial into its keys on every byte; a table keeps
/// that O(1) per byte instead of eight shifts.
/// @param crc Running key state.
/// @param value Byte to fold in.
/// @return Next state.
auto crc32_step(std::uint32_t crc, std::uint8_t value) -> std::uint32_t {
    static const std::array<std::uint32_t, 256> table = []() {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int bit = 0; bit < 8; ++bit) {
                c = (c & 1U) != 0 ? 0xEDB88320U ^ (c >> 1) : c >> 1;
            }
            t[i] = c;
        }
        return t;
    }();
    return table[(crc ^ value) & 0xFFU] ^ (crc >> 8);
}

/// @brief PKZIP stream cipher as used by zip entries without 0x9901 (read only).
///
/// The mode is broken by design (a 12-byte known-plaintext header and a 32-bit
/// keystream state); the product reads it so old archives stay openable and warns
/// through `crypto-weak-zipcrypto`, but never writes it (05 §1).
struct ZipCryptoKeys {
    std::uint32_t key0 = 0x12345678U;
    std::uint32_t key1 = 0x23456789U;
    std::uint32_t key2 = 0x34567890U;

    void update(std::uint8_t value) noexcept {
        key0 = crc32_step(key0, value);
        key1 = (key1 + (key0 & 0xFFU)) * 134775813U + 1U;
        key2 = crc32_step(key2, static_cast<std::uint8_t>(key1 >> 24));
    }

    [[nodiscard]] auto stream_byte() const noexcept -> std::uint8_t {
        const std::uint32_t temp = (key2 | 2U) & 0xFFFFU;
        return static_cast<std::uint8_t>((temp * (temp ^ 1U)) >> 8);
    }

    void absorb_password(std::span<const std::byte> password) noexcept {
        for (const std::byte value : password) {
            update(static_cast<std::uint8_t>(value));
        }
    }

    void decrypt(std::uint8_t *data, std::size_t size) noexcept {
        for (std::size_t i = 0; i < size; ++i) {
            const std::uint8_t cipher = data[i];
            data[i] = static_cast<std::uint8_t>(cipher ^ stream_byte());
            update(data[i]);
        }
    }
};

/// @brief Byte source over one entry payload: plaintext, AE-CTR or ZipCrypto.
///
/// Sinks pull from here instead of from the file, so "the entry is encrypted" stays a
/// property of the source and never leaks into the codec/copy code above (05 §1).
class PayloadStream {
  public:
    /// @brief Plain slice of the file (no decryption).
    PayloadStream(std::FILE *file, uint64_t offset, uint64_t length)
        : file_(file), pos_(offset), end_(offset + length), total_(length) {}

    /// @brief Open a WinZip AE stream: reads salt, verification value and MAC first.
    /// @return Stream yielding ciphertext-decrypted plaintext bytes, or
    ///         CryptoWrongPassword when the password is missing or fails the check.
    static auto aes(std::FILE *file, uint64_t offset, uint64_t packed, std::uint8_t strength,
                    const PasswordRef &password) -> Result<std::unique_ptr<PayloadStream>>;

    /// @brief Open a ZipCrypto stream: reads and validates the 12-byte header.
    /// @return Stream yielding decrypted bytes, or CryptoWrongPassword.
    static auto zipcrypto(std::FILE *file, uint64_t offset, uint64_t packed, std::uint32_t crc,
                          std::uint16_t flags, std::uint16_t dos_time,
                          const PasswordRef &password) -> Result<std::unique_ptr<PayloadStream>>;

    ~PayloadStream() = default;
    PayloadStream(const PayloadStream &) = delete;
    auto operator=(const PayloadStream &) -> PayloadStream & = delete;
    PayloadStream(PayloadStream &&) = delete;
    auto operator=(PayloadStream &&) -> PayloadStream & = delete;

    /// @brief Produce up to `want` decoded bytes.
    /// @return Success with `got == 0` at the end of the payload.
    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void>;

    /// @brief Verify the AE authentication code once the payload is exhausted.
    /// @return Success, FormatCorrupt on a MAC mismatch.
    auto finish() -> Result<void>;

    /// @brief Bytes this stream yields in total (plaintext length for Store entries).
    [[nodiscard]] auto total_bytes() const noexcept -> uint64_t { return total_; }

  private:
    enum class Mode { Plain, Aes, ZipCrypto };

    PayloadStream(std::FILE *file, uint64_t begin, uint64_t end, uint64_t total, Mode mode)
        : file_(file), pos_(begin), end_(end), total_(total), mode_(mode) {}

    std::FILE *file_;
    uint64_t pos_;
    uint64_t end_;
    uint64_t total_;
    Mode mode_ = Mode::Plain;
    std::unique_ptr<crypto::AesCtr> aes_;
    std::unique_ptr<crypto::HmacSha1> hmac_;
    std::array<std::uint8_t, 10> mac_expected_{};
    bool mac_checked_ = false;
    ZipCryptoKeys keys_{};
};

/// @brief Read a fixed byte range at an absolute offset.
auto read_range(std::FILE *file, uint64_t offset, std::uint8_t *out, std::size_t size) -> bool {
    return seek_to(file, offset) == 0 && read_exact(file, out, size);
}

auto PayloadStream::aes(std::FILE *file, uint64_t offset, uint64_t packed, std::uint8_t strength,
                        const PasswordRef &password) -> Result<std::unique_ptr<PayloadStream>> {
#if !defined(AZ_HAVE_7Z_CONTAINER)
    static_cast<void>(file);
    static_cast<void>(offset);
    static_cast<void>(packed);
    static_cast<void>(strength);
    static_cast<void>(password);
    return Result<std::unique_ptr<PayloadStream>>::failure(
        make_error(AzErrorCode::FormatUnsupported, "zip: this build has no AES backend",
                   "rebuild with AZ_WITH_7ZSDK=ON to read WinZip AE entries"));
#else
    const std::size_t salt_size = strength == 1 ? 8U : (strength == 2 ? 12U : 16U);
    const std::size_t key_size = strength == 1 ? 16U : (strength == 2 ? 24U : 32U);
    const std::size_t overhead = salt_size + 2U + 10U;
    if (packed < overhead) {
        return Result<std::unique_ptr<PayloadStream>>::failure(
            make_error(AzErrorCode::FormatCorrupt, "zip: AES payload shorter than its salt, check value and MAC"));
    }
    if (password == nullptr || password->empty()) {
        // Missing and wrong share one code on purpose: the host turns it into a
        // password prompt, and a second failure becomes the "wrong password" report
        // (FR-EXT-09).
        return Result<std::unique_ptr<PayloadStream>>::failure(
            make_error(AzErrorCode::CryptoWrongPassword, "zip: password required for an encrypted entry",
                       "supply -p/--password; the AE stream cannot be opened without it"));
    }
    std::vector<std::byte> salt(salt_size);
    std::array<std::uint8_t, 2> check{};
    if (!read_range(file, offset, reinterpret_cast<std::uint8_t *>(salt.data()), salt.size()) ||
        !read_range(file, offset + salt_size, check.data(), check.size())) {
        return Result<std::unique_ptr<PayloadStream>>::failure(
            make_error(AzErrorCode::FormatCorrupt, "zip: cannot read the AES header"));
    }
    std::array<std::uint8_t, 10> mac{};
    if (!read_range(file, offset + packed - mac.size(), mac.data(), mac.size())) {
        return Result<std::unique_ptr<PayloadStream>>::failure(
            make_error(AzErrorCode::FormatCorrupt, "zip: cannot read the AES authentication code"));
    }

    const auto derived = crypto::pbkdf2_hmac_sha1(password->bytes(), std::span<const std::byte>(salt), 1000,
                                                  2U * key_size + 2U);
    if (!derived) {
        return Result<std::unique_ptr<PayloadStream>>::failure(derived.error());
    }
    const auto material = derived.value().bytes();
    unsigned mismatch = 0;
    for (std::size_t i = 0; i < check.size(); ++i) {
        mismatch |= static_cast<unsigned>(material[2U * key_size + i]) ^ check[i];
    }
    if (mismatch != 0) {
        return Result<std::unique_ptr<PayloadStream>>::failure(make_error(
            AzErrorCode::CryptoWrongPassword, "zip: password does not match the entry",
            "AE stores a 2-byte verification value; check the password and try again"));
    }

    std::unique_ptr<PayloadStream> stream(
        new PayloadStream(file, offset + salt_size + 2U, offset + packed - mac.size(), packed - overhead,
                          Mode::Aes));
    stream->mac_expected_ = mac;
    stream->aes_ = std::make_unique<crypto::AesCtr>();
    const std::array<std::byte, 16> counter{};
    if (auto mounted = stream->aes_->init(material.first(key_size), counter); !mounted) {
        return Result<std::unique_ptr<PayloadStream>>::failure(mounted.error());
    }
    stream->hmac_ = std::make_unique<crypto::HmacSha1>();
    if (auto mounted = stream->hmac_->init(material.subspan(key_size, key_size)); !mounted) {
        return Result<std::unique_ptr<PayloadStream>>::failure(mounted.error());
    }
    return Result<std::unique_ptr<PayloadStream>>::success(std::move(stream));
#endif
}

auto PayloadStream::zipcrypto(std::FILE *file, uint64_t offset, uint64_t packed, std::uint32_t crc,
                              std::uint16_t flags, std::uint16_t dos_time,
                              const PasswordRef &password) -> Result<std::unique_ptr<PayloadStream>> {
    constexpr std::size_t kHeaderSize = 12;
    if (packed < kHeaderSize) {
        return Result<std::unique_ptr<PayloadStream>>::failure(
            make_error(AzErrorCode::FormatCorrupt, "zip: ZipCrypto payload shorter than its 12-byte header"));
    }
    if (password == nullptr || password->empty()) {
        return Result<std::unique_ptr<PayloadStream>>::failure(
            make_error(AzErrorCode::CryptoWrongPassword, "zip: password required for an encrypted entry",
                       "supply -p/--password; ZipCrypto needs it before any byte can be decrypted"));
    }
    ZipCryptoKeys keys;
    keys.absorb_password(password->bytes());
    std::array<std::uint8_t, kHeaderSize> header{};
    if (!read_range(file, offset, header.data(), header.size())) {
        return Result<std::unique_ptr<PayloadStream>>::failure(
            make_error(AzErrorCode::FormatCorrupt, "zip: cannot read the ZipCrypto header"));
    }
    keys.decrypt(header.data(), header.size());
    // Last header byte is the check byte: the CRC's high byte, or the DOS time high
    // byte when the entry streams (bit 3 set).
    const std::uint8_t expected = (flags & kFlagStreamed) != 0
                                      ? static_cast<std::uint8_t>((dos_time >> 8) & 0xFFU)
                                      : static_cast<std::uint8_t>(crc >> 24);
    if (header.back() != expected) {
        return Result<std::unique_ptr<PayloadStream>>::failure(make_error(
            AzErrorCode::CryptoWrongPassword, "zip: password does not match the ZipCrypto check byte",
            "check the password; ZipCrypto stores a single check byte in the header"));
    }
    std::unique_ptr<PayloadStream> stream(new PayloadStream(file, offset + kHeaderSize, offset + packed,
                                                            packed - kHeaderSize, Mode::ZipCrypto));
    stream->keys_ = keys;
    return Result<std::unique_ptr<PayloadStream>>::success(std::move(stream));
}

auto PayloadStream::read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> {
    got = 0;
    const uint64_t left = end_ - pos_;
    if (left == 0) {
        return Result<void>::success();
    }
    got = static_cast<std::size_t>(want < left ? want : left);
    if (!read_range(file_, pos_, out, got)) {
        return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: entry payload read failed"));
    }
    pos_ += got;
    if (mode_ == Mode::Aes) {
        hmac_->update(out, got);  // AE authenticates ciphertext, so MAC first
        aes_->process(out, got);
    } else if (mode_ == Mode::ZipCrypto) {
        keys_.decrypt(out, got);
    }
    return Result<void>::success();
}

auto PayloadStream::finish() -> Result<void> {
    if (mode_ != Mode::Aes || mac_checked_) {
        return Result<void>::success();
    }
    mac_checked_ = true;
    auto digest = hmac_->digest();
    unsigned mismatch = 0;
    for (std::size_t i = 0; i < mac_expected_.size(); ++i) {
        mismatch |= digest[i] ^ mac_expected_[i];
    }
    crypto::secure_wipe(digest.data(), digest.size());
    if (mismatch != 0) {
        return Result<void>::failure(make_error(
            AzErrorCode::FormatCorrupt, "zip: entry authentication code mismatch",
            "the ciphertext was altered or truncated; AE covers every encrypted byte"));
    }
    return Result<void>::success();
}


/// @brief Reader over one open zip file; sinks borrow the handle (reader outlives them).
class ZipReader final : public IArchiveReader {
  public:
    /// @param path Archive to open.
    /// @param recover Rebuild the index from local headers when EOCD/central directory is
    ///                unreadable (repair path, FR-TOOL-04).
    explicit ZipReader(std::string path, bool recover) : path_(std::move(path)), recover_(recover) {}

    ~ZipReader() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    ZipReader(const ZipReader &) = delete;
    auto operator=(const ZipReader &) -> ZipReader & = delete;

    /// @brief Open the file and parse EOCD + central directory.
    auto open() -> Result<void> {
        file_ = io::fopen_utf8(path_, "rb");
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "cannot open archive: " + path_, "check the path and read permission"));
        }
        if (seek_absolute_end(file_) != 0 || seek_to(file_, 0) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: not a seekable file"));
        }
        total_bytes_ = file_size_of(file_);
        const auto ended = parse_end();
        if (ended) {
            const auto listed = parse_central();
            if (listed) {
                header_ok_ = true;
                log::debug(log::Channel::Format, "zip opened entries=" + std::to_string(entries_.size()), 0);
                return Result<void>::success();
            }
            if (!recover_) {
                return Result<void>::failure(listed.error());
            }
            log::debug(log::Channel::Format, "zip: central directory unreadable, scanning local headers", 0);
        } else if (!recover_) {
            return Result<void>::failure(ended.error());
        } else {
            log::debug(log::Channel::Format, "zip: end record unreadable, scanning local headers", 0);
        }
        const auto rebuilt = scan_local_headers();
        if (!rebuilt) {
            return Result<void>::failure(rebuilt.error());
        }
        header_ok_ = true;
        index_rebuilt_ = true;
        log::debug(log::Channel::Format, "zip: index rebuilt, entries=" + std::to_string(entries_.size()), 0);
        return Result<void>::success();
    }

    /// @brief Pull the local 0x4453 descriptor for a central entry.
    ///
    /// The central copy only carries the descriptor size; the descriptor itself lives in
    /// the local extra. A malformed block is ignored rather than failing the listing:
    /// ACL metadata is best-effort decoration, not archive structure.
    auto read_local_security(uint64_t local_offset, std::string &out) -> bool {
        constexpr size_t kLocalFixed = 30;
        const uint64_t resume = current_position(file_);
        const auto restore = [this, resume]() { (void)seek_to(file_, resume); };
        std::array<uint8_t, kLocalFixed> fixed{};
        if (local_offset > total_bytes_ || total_bytes_ - local_offset < kLocalFixed ||
            seek64_failed(file_, local_offset) || !read_exact(file_, fixed.data(), fixed.size()) ||
            std::memcmp(fixed.data(), "PK\x03\x04", 4) != 0) {
            restore();
            return false;
        }
        const size_t name_len = read_u16(fixed.data() + 26);
        const size_t extra_len = read_u16(fixed.data() + 28);
        if (local_offset + kLocalFixed + name_len + extra_len > total_bytes_ ||
            seek64_failed(file_, local_offset + kLocalFixed + name_len)) {
            restore();
            return false;
        }
        std::vector<uint8_t> extra(extra_len);
        if (!extra.empty() && !read_exact(file_, extra.data(), extra.size())) {
            restore();
            return false;
        }
        for (const ExtraField &field : parse_extra(extra.data(), extra.size())) {
            if (field.id != kExtraNtfsSecurity || field.data.size() < 11) {
                continue;
            }
            const uint32_t unpacked = read_u32(field.data.data());
            const uint8_t version = field.data[4];
            const uint16_t method = read_u16(field.data.data() + 5);
            const uint32_t crc = read_u32(field.data.data() + 7);
            const std::span<const uint8_t> payload(field.data.data() + 11, field.data.size() - 11);
            if (version != 0 || method != 0 || payload.size() != unpacked ||
                az::codec::crc32(payload.data(), payload.size()) != crc) {
                restore();
                return false;
            }
            out.assign(reinterpret_cast<const char *>(payload.data()), payload.size());
            restore();
            return true;
        }
        restore();
        return false;
    }

    auto list() -> Result<std::vector<EntryInfo>> override {
        if (!header_ok_) {
            return Result<std::vector<EntryInfo>>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: archive not opened"));
        }
        std::vector<EntryInfo> out;
        out.reserve(entries_.size());
        for (const ZipEntry &entry : entries_) {
            out.push_back(entry.info);
        }
        return Result<std::vector<EntryInfo>>::success(std::move(out));
    }

    auto open_entry(std::size_t idx, const PasswordRef &password)
        -> Result<std::unique_ptr<DecompressSink>> override {
        if (!header_ok_) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "zip: archive not opened"));
        }
        if (idx >= entries_.size()) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "zip: entry index out of range",
                           "list() returns " + std::to_string(entries_.size()) + " entries"));
        }
        const ZipEntry &entry = entries_[idx];
        if (entry.info.packed_size < 0) {
            // Scanned entry whose local header carried no sizes (streaming writer with a
            // data descriptor). The descriptor or the central directory holds them; a
            // rebuilt index has neither, so the payload cannot be bounded.
            return Result<std::unique_ptr<DecompressSink>>::failure(make_error(
                AzErrorCode::FormatCorrupt, "zip: entry sizes unknown",
                "the local header was written with a data descriptor; the central directory is required"));
        }
        // Method 99 hides the real method in the AES extra; every other entry stores it
        // directly in the header (01 §2).
        const uint16_t effective = entry.aes ? entry.aes_method : entry.method;
        if (effective != kMethodStore && effective != kMethodDeflate && effective != kMethodBZip2) {
            return Result<std::unique_ptr<DecompressSink>>::failure(make_error(
                AzErrorCode::FormatUnsupported, "zip: method " + std::to_string(effective) + " is not supported",
                "this build reads Store, Deflate and BZip2 entries"));
        }
        if (entry.aes && (entry.aes_version != 1 && entry.aes_version != 2)) {
            return Result<std::unique_ptr<DecompressSink>>::failure(make_error(
                AzErrorCode::FormatUnsupported, "zip: AES extra version " + std::to_string(entry.aes_version),
                "only AE-1 and AE-2 are defined by the WinZip specification"));
        }
        if (entry.aes && (entry.aes_strength < 1 || entry.aes_strength > 3)) {
            return Result<std::unique_ptr<DecompressSink>>::failure(make_error(
                AzErrorCode::FormatUnsupported, "zip: AES strength " + std::to_string(entry.aes_strength),
                "the strength byte must be 1 (128), 2 (192) or 3 (256)"));
        }

        const auto data_offset = locate_payload(entry);
        if (!data_offset) {
            return Result<std::unique_ptr<DecompressSink>>::failure(data_offset.error());
        }

        // The payload source is where password handling lives: a plain file slice, an
        // AE-CTR stream, or a ZipCrypto stream. Everything above this line stays
        // encryption-agnostic (05 §1).
        std::unique_ptr<PayloadStream> source;
        if (entry.aes) {
            auto opened = PayloadStream::aes(file_, data_offset.value(), entry.packed_size, entry.aes_strength, password);
            if (!opened) {
                return Result<std::unique_ptr<DecompressSink>>::failure(opened.error());
            }
            source = std::move(opened.value());
        } else if ((entry.flags & kFlagEncrypted) != 0) {
            auto opened = PayloadStream::zipcrypto(file_, data_offset.value(), entry.packed_size, entry.info.crc32,
                                                   entry.flags, entry.dos_time, password);
            if (!opened) {
                return Result<std::unique_ptr<DecompressSink>>::failure(opened.error());
            }
            source = std::move(opened.value());
            log::warn(log::Channel::Crypto,
                      "crypto-weak-zipcrypto: \"" + entry.info.path + "\" uses ZipCrypto (broken stream cipher)",
                      0);
        } else {
            source = std::make_unique<PayloadStream>(file_, data_offset.value(), entry.packed_size);
        }

        CrcCheck crc;
        crc.present = entry.info.has_crc;
        crc.value = entry.info.crc32;
        if (effective == kMethodStore) {
            return Result<std::unique_ptr<DecompressSink>>::success(
                std::make_unique<StoreSink>(std::move(source), crc, entry.info.size));
        }
        // Deflate/BZip2 stream through the codec registry; the backend decides support.
        const auto algorithm = effective == kMethodDeflate ? codec::Algorithm::Deflate : codec::Algorithm::BZip2;
        const codec::Backend *backend = codec::Registry::instance().find(algorithm);
        if (backend == nullptr) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatUnsupported, "zip: method " + std::to_string(effective) + " backend not linked",
                           "this build lacks the codec for this entry"));
        }
        auto decoder = backend->create_decoder();
        if (!decoder) {
            return Result<std::unique_ptr<DecompressSink>>::failure(decoder.error());
        }
        return Result<std::unique_ptr<DecompressSink>>::success(
            std::make_unique<CodecSink>(std::move(source), entry.info.size, std::move(decoder.value()), crc));
    }

    [[nodiscard]] auto meta() const -> Result<ArchiveMeta> override {
        if (!header_ok_) {
            return Result<ArchiveMeta>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: archive not opened"));
        }
        ArchiveMeta m;
        m.format = Format::Zip;
        m.entry_count = entries_.size();
        uint64_t total = 0;
        uint64_t packed = 0;
        for (const ZipEntry &entry : entries_) {
            total += static_cast<uint64_t>(entry.info.size);
            packed += entry.packed_size;
        }
        m.total_size = static_cast<int64_t>(total);
        m.packed_size = static_cast<int64_t>(packed);
        m.solid = false;          // zip compresses per entry by construction (01 §3.2)
        m.encrypted_names = false;  // central directory parsed without a password
        m.comment = comment_;
        m.index_rebuilt = index_rebuilt_;
        m.truncated = truncated_;
        return Result<ArchiveMeta>::success(m);
    }

    /// @brief Local-header recovery is implemented (FR-TOOL-04): a lost EOCD or directory
    ///        is rebuilt by scanning the file, reported through `ArchiveMeta::index_rebuilt`.
    [[nodiscard]] auto supports_repair() const -> bool override { return true; }

  private:
    static uint64_t file_size_of(std::FILE *file) {
        // Seek to end, remember, restore: simple and portable enough for a local file.
        seek_absolute_end(file);
        const uint64_t size = current_position(file);
        seek_to(file, 0);
        return size;
    }

    static int seek_absolute_end(std::FILE *file) {
#if defined(_WIN32)
        return _fseeki64(file, 0, SEEK_END);
#else
        return fseeko(file, 0, SEEK_END);
#endif
    }

    static uint64_t current_position(std::FILE *file) {
#if defined(_WIN32)
        return static_cast<uint64_t>(_ftelli64(file));
#else
        return static_cast<uint64_t>(ftello(file));
#endif
    }

    /// @brief Stored CRC and presence bit, kept together (mirrors sevenz.cpp).
    struct CrcCheck {
        uint32_t value = 0;
        bool present = false;
    };

    /// @brief Find EOCD, resolve ZIP64, remember central-directory facts.
    auto parse_end() -> Result<void> {
        const uint64_t search = total_bytes_ < kMaxEocdSearch ? total_bytes_ : kMaxEocdSearch;
        if (total_bytes_ < 22) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: file too short for an EOCD"));
        }
        std::vector<uint8_t> tail(static_cast<size_t>(search));
        if (seek64_failed(file_, total_bytes_ - search) || !read_exact(file_, tail.data(), tail.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: cannot read the trailer"));
        }
        // EOCD is the last record; scan backwards so a comment cannot hide it.
        size_t eocd_pos = SIZE_MAX;
        for (size_t i = tail.size() - 22 + 1; i-- > 0;) {
            if (sig_matches(tail.data() + i, kSigEocd)) {
                eocd_pos = i;
                break;
            }
        }
        if (eocd_pos == SIZE_MAX) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: end record not found",
                                                     "the file may be truncated; repair can rebuild the index from local headers"));
        }
        const uint8_t *eocd = tail.data() + eocd_pos;
        const uint64_t absolute_eocd = total_bytes_ - search + eocd_pos;
        // Archive comment (FR-TOOL-07): raw bytes, not re-encoded. Up to 64 KiB lives right
        // after the 22-byte record; the search window is sized to always contain it.
        const std::span<const std::uint8_t> tail_view(tail);
        const std::size_t tail_comment = read_u16(tail_view.subspan(eocd_pos + 20).data());
        if (eocd_pos + 22 + tail_comment <= tail.size()) {
            // Raw bytes, not re-encoded: the comment is the archive's, not ours.
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): 注释是原样字节，按 char 视图交给 std::string
            comment_.assign(reinterpret_cast<const char *>(tail_view.subspan(eocd_pos + 22).data()), tail_comment);
        }
        entry_count_ = read_u16(eocd + 10);
        cd_size_ = read_u32(eocd + 12);
        cd_offset_ = read_u32(eocd + 16);

        if (cd_offset_ == kZip32SizeLimit || entry_count_ == kZip32CountLimit || cd_size_ == kZip32SizeLimit) {
            // ZIP64: the locator sits right before the EOCD and points at the real record.
            if (absolute_eocd < 20) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: ZIP64 locator missing"));
            }
            uint8_t locator[20];
            if (seek64_failed(file_, absolute_eocd - 20) || !read_exact(file_, locator, sizeof(locator)) ||
                !sig_matches(locator, kSigEocd64Locator)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: ZIP64 locator missing"));
            }
            const uint64_t eocd64_offset = read_u64(locator + 8);
            uint8_t eocd64[56];
            if (eocd64_offset + sizeof(eocd64) > total_bytes_ || seek64_failed(file_, eocd64_offset) ||
                !read_exact(file_, eocd64, sizeof(eocd64)) || !sig_matches(eocd64, kSigEocd64)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: ZIP64 end record missing"));
            }
            entry_count_ = read_u64(eocd64 + 32);
            cd_size_ = read_u64(eocd64 + 40);
            cd_offset_ = read_u64(eocd64 + 48);
        }
        if (cd_offset_ > total_bytes_ || cd_size_ > total_bytes_ - cd_offset_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: central directory out of range"));
        }
        return Result<void>::success();
    }

    /// @brief Walk the central directory into `entries_`.
    auto parse_central() -> Result<void> {
        if (seek64_failed(file_, cd_offset_)) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: cannot seek to the central directory"));
        }
        entries_.clear();
        uint8_t fixed[46];
        for (uint64_t i = 0; i < entry_count_; ++i) {
            if (!read_exact(file_, fixed, sizeof(fixed)) || !sig_matches(fixed, kSigCd)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: central directory entry " +
                                                                                          std::to_string(i) + " unreadable"));
            }
            ZipEntry entry;
            entry.flags = read_u16(fixed + 8);
            entry.method = read_u16(fixed + 10);
            const uint16_t dos_time = read_u16(fixed + 12);
            const uint16_t dos_date = read_u16(fixed + 14);
            entry.info.crc32 = read_u32(fixed + 16);
            entry.info.has_crc = true;
            uint64_t packed = read_u32(fixed + 20);
            uint64_t unpacked = read_u32(fixed + 24);
            entry.local_offset = read_u32(fixed + 42);
            const uint16_t version_made = read_u16(fixed + 4);
            const uint32_t external = read_u32(fixed + 38);

            const size_t name_len = read_u16(fixed + 28);
            const size_t extra_len = read_u16(fixed + 30);
            const size_t comment_len = read_u16(fixed + 32);
            std::vector<uint8_t> name(name_len);
            std::vector<uint8_t> extra(extra_len);
            std::vector<uint8_t> comment(comment_len);
            if ((!name.empty() && !read_exact(file_, name.data(), name.size())) ||
                (!extra.empty() && !read_exact(file_, extra.data(), extra.size())) ||
                (!comment.empty() && !read_exact(file_, comment.data(), comment.size()))) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatCorrupt, "zip: central directory entry " + std::to_string(i) + " truncated"));
            }

            // ZIP64: 8-byte replacements appear in order for the fields stored as 0xFFFFFFFF.
            bool need_zip64 = packed == kZip32SizeLimit || unpacked == kZip32SizeLimit ||
                              entry.local_offset == kZip32SizeLimit;
            bool has_acl_extra = false;
            uint32_t mtime_unix = dos_to_unix(dos_time, dos_date);
            for (const ExtraField &field : parse_extra(extra.data(), extra.size())) {
                if (field.id == kExtraZip64 && need_zip64) {
                    size_t pos = 0;
                    const auto take64 = [&pos, &field]() -> uint64_t {
                        if (pos + 8 > field.data.size()) {
                            return kZip32SizeLimit;  // malformed: the size stays a sentinel
                        }
                        const uint64_t value = read_u64(field.data.data() + pos);
                        pos += 8;
                        return value;
                    };
                    if (unpacked == kZip32SizeLimit) {
                        unpacked = take64();
                    }
                    if (packed == kZip32SizeLimit) {
                        packed = take64();
                    }
                    if (entry.local_offset == kZip32SizeLimit) {
                        entry.local_offset = take64();
                    }
                } else if (field.id == kExtraExtendedTimestamp && !field.data.empty() && field.data.size() >= 5 &&
                           (field.data[0] & 0x01u) != 0) {
                    // Extended Timestamp: flags byte, then the 32-bit mtime it flags.
                    mtime_unix = read_u32(field.data.data() + 1);
                } else if (field.id == kExtraAes && entry.method == kMethodAes) {
                    // Method 99 without a valid AES extra stays `aes == false` and is
                    // refused by open_entry instead of being decoded as plaintext.
                    apply_aes_extra(field, entry);
                } else if (field.id == kExtraNtfsSecurity) {
                    has_acl_extra = true;
                }
            }
            entry.dos_time = dos_time;
            // AE-2 stores no CRC (the field must be zero), so "has_crc" follows the
            // version byte: AE-1 keeps the CRC, AE-2 relies on the HMAC alone.
            if (entry.aes) {
                entry.info.has_crc = entry.aes_version == 1;
            }

            entry.info.path.assign(reinterpret_cast<const char *>(name.data()), name.size());
            // Names pass through as bytes: UTF-8 when the flag is set (or when the bytes
            // happen to be valid UTF-8); anything else waits for the T1.12 codepage
            // heuristic, so no lossy conversion happens here.
            std::replace(entry.info.path.begin(), entry.info.path.end(), '\\', '/');
            entry.info.kind = entry.info.path.ends_with('/') ? EntryKind::Directory : EntryKind::File;
            if (entry.info.kind == EntryKind::Directory && entry.info.path.size() > 1) {
                // Engine paths carry no trailing slash; EntryKind owns the type (7z reader
                // reports the same shape for its directory members).
                entry.info.path.pop_back();
            }
            if ((version_made >> 8) == 3) {  // host system Unix: high 16 bits carry the mode
                entry.info.mode = external >> 16;
                if (((external >> 16) & 0xF000u) == 0xA000u) {  // S_IFLNK
                    entry.info.kind = EntryKind::Symlink;
                }
            }
            entry.info.win_attributes = external & 0xFFFFU;
            if (has_acl_extra) {
                (void)read_local_security(entry.local_offset, entry.info.ntfs_acl);
            }
            entry.info.size = static_cast<int64_t>(unpacked);
            entry.info.packed_size = static_cast<int64_t>(packed);
            entry.info.mtime = mtime_unix;
            entry.info.encrypted = (entry.flags & kFlagEncrypted) != 0;
            entry.info.name_utf8 = (entry.flags & kFlagUtf8) != 0;
            entry.packed_size = packed;
            entries_.push_back(std::move(entry));
        }
        return Result<void>::success();
    }

    /// @brief Find `sig` at or after `from` by scanning fixed chunks.
    /// @param from Absolute file offset to start at.
    /// @param sig Four-byte signature to look for.
    /// @return Offset of the signature, or kNotFound.
    [[nodiscard]] auto find_signature(uint64_t from, const uint8_t (&sig)[4]) const -> uint64_t {
        if (from + 4 > total_bytes_) {
            return kNotFound;
        }
        std::vector<uint8_t> buffer(kChunkSize);
        const std::span<uint8_t> window(buffer);
        uint64_t at = from;
        while (at + 4 <= total_bytes_) {
            const uint64_t left = total_bytes_ - at;
            const auto want = static_cast<std::size_t>(left < buffer.size() ? left : buffer.size());
            if (seek64_failed(file_, at) || !read_exact(file_, buffer.data(), want)) {
                return kNotFound;
            }
            const std::span<const uint8_t> chunk = window.first(want);
            for (std::size_t i = 0; i + 4 <= want; ++i) {
                if (sig_matches(chunk.subspan(i).data(), sig)) {
                    return at + i;
                }
            }
            if (want < 4) {
                break;
            }
            at += want - 3;  // overlap, so a signature straddling two chunks is still seen
        }
        return kNotFound;
    }

    /// @brief Parse one candidate local header, with plausibility checks against false hits.
    /// @param at Header offset.
    /// @param entry Filled on success (local_offset, flags, method, info).
    /// @param sizes_known false when the streaming flag hides the sizes in a descriptor.
    /// @param data_offset Payload offset, computed from the header lengths.
    /// @return true when the bytes look like a real local header.
    auto parse_local_header(uint64_t at, ZipEntry &entry, bool &sizes_known, uint64_t &data_offset) -> bool {
        uint8_t fixed[30];
        if (seek64_failed(file_, at) || !read_exact(file_, fixed, sizeof(fixed)) || !sig_matches(fixed, kSigLocal)) {
            return false;
        }
        // A span view keeps every field read free of pointer arithmetic; the surrounding
        // pre-existing code predates that convention, new code follows it.
        const std::span<const std::uint8_t> header(fixed);
        const auto u16 = [&header](std::size_t offset) { return read_u16(header.subspan(offset).data()); };
        const auto u32 = [&header](std::size_t offset) { return read_u32(header.subspan(offset).data()); };
        const uint16_t version = u16(4);
        if (version < 10 || version > 63) {  // APPNOTE versions 1.0..6.3; anything else is a false hit
            return false;
        }
        const uint16_t flags = u16(6);
        const uint16_t method = u16(8);
        if (method != kMethodStore && method != kMethodDeflate && method != kMethodBZip2 && method != kMethodAes) {
            return false;
        }
        const std::size_t name_len = u16(26);
        const std::size_t extra_len = u16(28);
        if (name_len == 0) {
            return false;
        }
        data_offset = at + 30 + static_cast<uint64_t>(name_len) + static_cast<uint64_t>(extra_len);
        if (data_offset > total_bytes_) {
            return false;
        }
        std::vector<uint8_t> name(name_len);
        std::vector<uint8_t> extra(extra_len);
        if (!read_exact(file_, name.data(), name.size()) ||
            (!extra.empty() && !read_exact(file_, extra.data(), extra.size()))) {
            return false;
        }
        if (std::find(name.begin(), name.end(), 0) != name.end()) {
            return false;  // names never carry NUL; a real header cannot contain one
        }

        const uint16_t dos_time = u16(10);
        const uint16_t dos_date = u16(12);
        const uint64_t packed = u32(18);
        const uint64_t unpacked = u32(22);
        sizes_known = (flags & kFlagStreamed) == 0;

        entry = ZipEntry{};
        entry.flags = flags;
        entry.method = method;
        entry.local_offset = at;
        entry.info.crc32 = u32(14);
        entry.info.has_crc = sizes_known;  // with a descriptor the header CRC is a placeholder
        uint32_t mtime = dos_to_unix(dos_time, dos_date);
        for (const ExtraField &field : parse_extra(extra.data(), extra.size())) {
            const std::span<const std::uint8_t> extra_data(field.data);
            if (field.id == kExtraExtendedTimestamp && extra_data.size() >= 5 && (extra_data[0] & 0x01U) != 0) {
                mtime = read_u32(extra_data.subspan(1).data());
            } else if (field.id == kExtraAes && method == kMethodAes) {
                apply_aes_extra(field, entry);
            }
        }
        entry.dos_time = dos_time;
        if (entry.aes) {
            entry.info.has_crc = sizes_known && entry.aes_version == 1;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): 名字是原样字节，按 char 视图交给 std::string
        entry.info.path.assign(reinterpret_cast<const char *>(name.data()), name.size());
        std::replace(entry.info.path.begin(), entry.info.path.end(), '\\', '/');
        entry.info.kind = entry.info.path.ends_with('/') ? EntryKind::Directory : EntryKind::File;
        if (entry.info.kind == EntryKind::Directory && entry.info.path.size() > 1) {
            entry.info.path.pop_back();
        }
        entry.info.mtime = mtime;
        entry.info.name_utf8 = (flags & kFlagUtf8) != 0;
        entry.info.encrypted = (flags & kFlagEncrypted) != 0;
        if (sizes_known) {
            entry.info.size = static_cast<int64_t>(unpacked);
            entry.info.packed_size = static_cast<int64_t>(packed);
            entry.packed_size = packed;
        } else {
            // No declared sizes: the listing still names the entry, but the payload cannot
            // be bounded, so open_entry refuses it instead of guessing a length.
            entry.info.size = -1;
            entry.info.packed_size = -1;
            entry.packed_size = 0;
        }
        return true;
    }

    /// @brief Rebuild `entries_` by scanning the whole file for local headers (FR-TOOL-04).
    ///
    /// The central directory is the authority when it is readable; this path exists only
    /// because it is not. Sizes come from the local header when the streaming flag is
    /// clear, which is what seekable writers (this product, 7-Zip, Info-ZIP) emit. The
    /// scan advances by the declared payload length, so signature bytes *inside* a
    /// compressed payload cannot create phantom entries.
    /// @return Success with a non-empty listing, or FormatCorrupt when nothing was found.
    auto scan_local_headers() -> Result<void> {
        entries_.clear();
        uint64_t cursor = 0;
        for (;;) {
            const uint64_t header_at = find_signature(cursor, kSigLocal);
            if (header_at == kNotFound) {
                break;
            }
            ZipEntry entry;
            bool sizes_known = false;
            uint64_t data_offset = 0;
            if (!parse_local_header(header_at, entry, sizes_known, data_offset)) {
                cursor = header_at + 4;  // false positive: keep looking right after it
                continue;
            }
            const uint64_t payload_end = [&]() -> uint64_t {
                if (sizes_known) {
                    const uint64_t declared_end = data_offset + entry.packed_size;
                    if (declared_end > total_bytes_) {
                        truncated_ = true;  // the entry cannot verify; the run reports it per entry
                        return total_bytes_;
                    }
                    return declared_end;
                }
                const uint64_t next = find_signature(data_offset + 1, kSigLocal);
                return next == kNotFound ? total_bytes_ : next;
            }();
            entries_.push_back(std::move(entry));
            cursor = payload_end > header_at + 4 ? payload_end : header_at + 4;
        }
        if (entries_.empty()) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt, "zip: no local headers found to rebuild the index from",
                           "the file may not be a zip, or it is damaged before the first entry"));
        }
        return Result<void>::success();
    }

    /// @brief Resolve the payload offset by walking the local header of one entry.
    auto locate_payload(const ZipEntry &entry) -> Result<uint64_t> {
        if (seek64_failed(file_, entry.local_offset)) {
            return Result<uint64_t>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: cannot seek to the entry header"));
        }
        uint8_t fixed[30];
        if (!read_exact(file_, fixed, sizeof(fixed)) || !sig_matches(fixed, kSigLocal)) {
            return Result<uint64_t>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: local header signature mismatch"));
        }
        const size_t name_len = read_u16(fixed + 26);
        const size_t extra_len = read_u16(fixed + 28);
        return Result<uint64_t>::success(entry.local_offset + 30 + name_len + extra_len);
    }

    /// @brief Sink over one entry's plaintext bytes (method 0 or a decrypted stream).
    class StoreSink final : public DecompressSink {
      public:
        StoreSink(std::unique_ptr<PayloadStream> source, CrcCheck crc, int64_t declared)
            : source_(std::move(source)), crc_(crc), declared_(declared) {}

        auto read(uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
            const auto step = source_->read(out, want, got);
            if (!step) {
                return Result<void>::failure(step.error());
            }
            done_ += got;
            crc_running_ = codec::crc32_continue(crc_running_, out, got);
            return Result<void>::success();
        }

        auto finish() -> Result<void> override {
            // Drain whatever the caller never asked for, so the verdict is final.
            std::array<uint8_t, kChunkSize> drain{};
            for (;;) {
                std::size_t got = 0;
                const auto step = read(drain.data(), drain.size(), got);
                if (!step) {
                    return Result<void>::failure(step.error());
                }
                if (got == 0) {
                    break;
                }
            }
            if (done_ != source_->total_bytes() || (declared_ >= 0 && static_cast<uint64_t>(declared_) != done_)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: entry size mismatch"));
            }
            if (auto verified = source_->finish(); !verified) {
                return Result<void>::failure(verified.error());
            }
            if (!crc_.present || crc_running_ == crc_.value) {
                return Result<void>::success();
            }
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt, "zip: entry CRC mismatch", "the payload does not match its checksum"));
        }

        [[nodiscard]] auto bytes_done() const noexcept -> uint64_t override { return done_; }

      private:
        std::unique_ptr<PayloadStream> source_;
        CrcCheck crc_;
        int64_t declared_;
        uint64_t done_ = 0;
        uint32_t crc_running_ = 0;
    };

    /// @brief Sink decoding one compressed stream through a codec backend.
    class CodecSink final : public DecompressSink {
      public:
        CodecSink(std::unique_ptr<PayloadStream> source, int64_t unpacked, std::unique_ptr<codec::Decoder> decoder,
                  CrcCheck crc)
            : source_(std::move(source)), unpacked_(unpacked), decoder_(std::move(decoder)), crc_(crc) {}

        auto read(uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
            got = 0;
            while (got < want && !decode_done_) {
                if (pending_pos_ < pending_.size()) {
                    const std::size_t take = std::min(want - got, pending_.size() - pending_pos_);
                    std::memcpy(out + got, pending_.data() + pending_pos_, take);
                    crc_running_ = codec::crc32_continue(crc_running_, pending_.data() + pending_pos_, take);
                    pending_pos_ += take;
                    got += take;
                    produced_ += take;
                    continue;
                }
                pending_.clear();
                pending_pos_ = 0;
                const auto step = pump();
                if (!step) {
                    return Result<void>::failure(step.error());
                }
                if (pending_.empty() && decode_done_) {
                    break;
                }
            }
            return Result<void>::success();
        }

        auto finish() -> Result<void> override {
            // Drain what the caller never asked for, so the CRC verdict is final.
            std::array<uint8_t, kChunkSize> drain{};
            for (;;) {
                std::size_t got = 0;
                const auto step = read(drain.data(), drain.size(), got);
                if (!step) {
                    return Result<void>::failure(step.error());
                }
                if (got == 0) {
                    break;
                }
            }
            if (auto verified = source_->finish(); !verified) {
                return Result<void>::failure(verified.error());
            }
            if (unpacked_ >= 0 && produced_ != static_cast<uint64_t>(unpacked_)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: decoded size mismatch",
                                                         "expected " + std::to_string(unpacked_) + ", got " +
                                                             std::to_string(produced_)));
            }
            if (!crc_.present || crc_running_ == crc_.value) {
                return Result<void>::success();
            }
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt, "zip: entry CRC mismatch", "the payload does not match its checksum"));
        }

        [[nodiscard]] auto bytes_done() const noexcept -> uint64_t override { return produced_; }

      private:
        /// @brief Feed one decoded chunk (or flush) into the decoder.
        auto pump() -> Result<void> {
            if (input_done_) {
                const auto done = decoder_->finish(pending_);
                if (!done) {
                    return Result<void>::failure(done.error());
                }
                decode_done_ = true;
                return Result<void>::success();
            }
            std::array<uint8_t, kChunkSize> chunk{};
            std::size_t take = 0;
            const auto step = source_->read(chunk.data(), chunk.size(), take);
            if (!step) {
                return Result<void>::failure(step.error());
            }
            if (take == 0) {
                input_done_ = true;
                return Result<void>::success();
            }
            consumed_ += take;
            const uint64_t room = unpacked_ >= 0 ? static_cast<uint64_t>(unpacked_) - produced_ : SIZE_MAX;
            const auto pushed = decoder_->push(chunk.data(), take, pending_, static_cast<std::size_t>(room));
            if (!pushed) {
                return Result<void>::failure(pushed.error());
            }
            if (take < chunk.size()) {
                input_done_ = true;
            }
            return Result<void>::success();
        }

        std::unique_ptr<PayloadStream> source_;
        int64_t unpacked_;
        std::unique_ptr<codec::Decoder> decoder_;
        CrcCheck crc_;
        std::vector<uint8_t> pending_;
        size_t pending_pos_ = 0;
        uint64_t produced_ = 0;
        uint64_t consumed_ = 0;
        uint32_t crc_running_ = 0;
        bool input_done_ = false;
        bool decode_done_ = false;
    };

    std::string path_;
    std::string comment_;  ///< EOCD archive comment, raw bytes
    std::FILE *file_ = nullptr;
    uint64_t total_bytes_ = 0;
    uint64_t cd_offset_ = 0;
    uint64_t cd_size_ = 0;
    uint64_t entry_count_ = 0;
    std::vector<ZipEntry> entries_;
    bool recover_ = false;        ///< rebuild the index when the trailer is unreadable
    bool index_rebuilt_ = false;  ///< entries_ came from the local-header scan
    bool truncated_ = false;      ///< the scan ran into a payload that ends past EOF
    bool header_ok_ = false;
};

/// @brief ReaderFactory hook for the format registry.
auto open_zip(const OpenOptions &options) -> Result<std::unique_ptr<IArchiveReader>> {
    auto reader = std::make_unique<ZipReader>(options.path, options.recover_index);
    if (auto started = reader->open(); !started) {
        return Result<std::unique_ptr<IArchiveReader>>::failure(started.error());
    }
    return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
}

}  // namespace

void register_container() {
    if (auto reg = FormatRegistry::instance().register_reader(Format::Zip, open_zip); !reg) {
        log::error(log::Channel::Format, "zip reader registration rejected: " + reg.error().message);
    }
}

namespace {

/// @brief Truncate an open stream to `size` bytes.
auto truncate_file(std::FILE *file, std::int64_t size) -> bool {
#ifdef _WIN32
    return ::_chsize_s(::_fileno(file), size) == 0;
#else
    return ::ftruncate(::fileno(file), static_cast<off_t>(size)) == 0;
#endif
}

}  // namespace

auto set_comment(const std::string &path, std::string_view comment) -> Result<void> {
    if (comment.size() > 0xFFFFU) {
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid,
                                                "zip comments are limited to 65535 bytes", "shorten the comment"));
    }
    std::FILE *file = io::open_for_update(path);
    if (file == nullptr) {
        return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                "zip: cannot open \"" + path + "\" for update",
                                                "check that the file exists and is writable"));
    }
    struct Closer {
        std::FILE *stream;
        explicit Closer(std::FILE *owned) : stream(owned) {}
        Closer(const Closer &) = delete;
        auto operator=(const Closer &) -> Closer & = delete;
        Closer(Closer &&) = delete;
        auto operator=(Closer &&) -> Closer & = delete;
        ~Closer() { std::fclose(stream); }
    } closer(file);

    if (std::fseek(file, 0, SEEK_END) != 0) {
        return Result<void>::failure(make_error(AzErrorCode::IoDiskFull, "zip: cannot size the archive"));
    }
#ifdef _WIN32
    const std::int64_t size = ::_ftelli64(file);
#else
    const std::int64_t size = static_cast<std::int64_t>(::ftello(file));
#endif
    if (size < 22) {
        return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: file too short for an EOCD"));
    }
    const std::int64_t window = std::min<std::int64_t>(size, 0xFFFF + 22);
    std::vector<std::uint8_t> tail(static_cast<std::size_t>(window));
    if (seek64_failed(file, static_cast<std::uint64_t>(size - window)) ||
        !read_exact(file, tail.data(), tail.size())) {
        return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: cannot read the trailer"));
    }
    const std::span<const std::uint8_t> tail_view(tail);
    std::size_t at = SIZE_MAX;
    for (std::size_t i = tail.size() - 22 + 1; i-- > 0;) {
        if (sig_matches(tail_view.subspan(i).data(), kSigEocd)) {
            at = i;
            break;
        }
    }
    if (at == SIZE_MAX) {
        return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zip: end record not found"));
    }
    const std::size_t existing = read_u16(tail_view.subspan(at + 20).data());
    if (at + 22 + existing != tail.size()) {
        return Result<void>::failure(make_error(
            AzErrorCode::FormatCorrupt, "zip: the end record is not the last structure",
            "the file has trailing data; rewriting it belongs to the repair tool"));
    }

    const auto record_offset = static_cast<std::uint64_t>(size - window + static_cast<std::int64_t>(at));
    const std::int64_t new_size = static_cast<std::int64_t>(record_offset) + 22 +
                                  static_cast<std::int64_t>(comment.size());
    std::vector<std::uint8_t> record(tail.begin() + static_cast<std::ptrdiff_t>(at),
                                     tail.begin() + static_cast<std::ptrdiff_t>(at + 22));
    record[20] = static_cast<std::uint8_t>(comment.size() & 0xFFU);
    record[21] = static_cast<std::uint8_t>((comment.size() >> 8U) & 0xFFU);

    if (seek64_failed(file, record_offset) ||
        std::fwrite(record.data(), 1, record.size(), file) != record.size() ||
        (!comment.empty() &&
         std::fwrite(comment.data(), 1, comment.size(), file) != comment.size()) ||
        std::fflush(file) != 0 || !truncate_file(file, new_size)) {
        return Result<void>::failure(make_error(AzErrorCode::IoDiskFull,
                                                "zip: cannot write the archive comment", "check free disk space"));
    }
    return Result<void>::success();
}

}  // namespace az::format::zip

#else  // !AZ_HAVE_ZLIB

namespace az::format::zip {
void register_container() {}  // zlib not linked: registry stays honest.
}  // namespace az::format::zip

#endif  // AZ_HAVE_ZLIB
