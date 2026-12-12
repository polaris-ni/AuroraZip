/// @file src/core/format/zip_writer.cpp
/// @brief zip container writer, product-owned layout over codec registry encoders (TASK.md T1.4).
///
/// The zip structures (local headers, central directory, EOCD/ZIP64 records) are emitted
/// here in product code; only the per-entry byte streams go through the codec registry
/// (zlib deflate / bzip2). Layout decisions per the T1.4 review:
///  - names are always written UTF-8 with the flag bit set (FR-FMT-07, 01 §7);
///  - mtime is stored twice: DOS date/time for baseline compatibility plus the Extended
///    Timestamp extra (0x5455) so mtime survives the round trip at second precision;
///  - ZIP64 upgrades on demand (01 §8): per-entry extras when a size crosses 4 GiB, the
///    EOCD64 pair when entry count / directory size / offset cross their limits;
///  - payloads are buffered per entry so sizes are known before the local header is
///    written -- no data descriptors. Entry encoding runs on the bounded pipeline
///    (01 §3.1): workers compress ahead of the writer while the uncollected window
///    (threads × 2) bounds peak memory; bounded streaming lands with T1.13.
///
/// Scope refusals, reported at creation time rather than by writing a half-archive:
/// volumes (T1.13), comments (P2), unknown codec slugs, out-of-range level, non-default
/// dictionary overrides (the deflate window is fixed by RFC 1951).
///
/// Encryption (T2.1) is WinZip AE-1 with AES-256: after the entry is compressed, the
/// payload is wrapped as salt(16) | password check(2) | AES-CTR ciphertext | HMAC-SHA1
/// truncated to 10 bytes, and the local header announces method 99 plus the 0x9901 extra.
/// The CRC of AE-1 stays in the header (AE-2 would zero it); the MAC is what actually
/// authenticates the ciphertext. Directories and zero-length files stay plaintext, so a
/// listing never needs a password to see entry names.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/crypto/cipher.h"
#include "az/crypto/password.h"
#include "az/format/registry.h"
#include "az/fs/sanitize.h"
#include "az/io/path.h"
#include "az/logger.h"
#include "az/pipeline.h"

#ifdef AZ_HAVE_ZLIB

namespace az::format::zip {
namespace {

constexpr uint8_t AURORA_K_SIG_LOCAL[] = {0x50, 0x4B, 0x03, 0x04};
constexpr uint8_t AURORA_K_SIG_CD[] = {0x50, 0x4B, 0x01, 0x02};
constexpr uint8_t AURORA_K_SIG_EOCD[] = {0x50, 0x4B, 0x05, 0x06};
constexpr uint8_t AURORA_K_SIG_EOCD64[] = {0x50, 0x4B, 0x06, 0x06};
constexpr uint8_t AURORA_K_SIG_EOCD64_LOCATOR[] = {0x50, 0x4B, 0x06, 0x07};

constexpr uint16_t AURORA_K_METHOD_STORE = 0;
constexpr uint16_t AURORA_K_METHOD_DEFLATE = 8;
constexpr uint16_t AURORA_K_METHOD_B_ZIP2 = 12;
/// "Encrypted with a real cipher": the real method travels in the AES extra.
constexpr uint16_t AURORA_K_METHOD_AES = 99;

constexpr uint16_t AURORA_K_FLAG_UTF8 = 0x0800;
constexpr uint16_t AURORA_K_FLAG_ENCRYPTED = 0x0001;
constexpr uint16_t AURORA_K_EXTRA_ZIP64 = 0x0001;
constexpr uint16_t AURORA_K_EXTRA_EXTENDED_TIMESTAMP = 0x5455;
constexpr uint16_t AURORA_K_EXTRA_AES = 0x9901;
/// Info-ZIP "SD" extra: a self-relative Windows SECURITY_DESCRIPTOR (FR-CMP-07).
constexpr uint16_t AURORA_K_EXTRA_NTFS_SECURITY = 0x4453;

/// AE layout constants: AES-256 always (05 §1), 16-byte salt, 2-byte check value,
/// 10-byte truncated HMAC-SHA1, 1000 PBKDF2 rounds.
constexpr std::size_t AURORA_K_AES_SALT = 16;
constexpr std::size_t AURORA_K_AES_KEY = 32;
constexpr std::size_t AURORA_K_AES_MAC = 10;
constexpr unsigned AURORA_K_AES_ROUNDS = 1000;
constexpr std::size_t AURORA_K_AES_EXTRA_SIZE = 7;  ///< payload bytes; the id+length header adds 4
/// Version needed to extract for AE entries (PKWARE 5.1 / WinZip).
constexpr uint16_t AURORA_K_AES_VERSION_NEEDED = 51;

constexpr uint64_t AURORA_K_ZIP32_SIZE_LIMIT = 0xFFFFFFFFULL;
constexpr uint64_t AURORA_K_ZIP32_COUNT_LIMIT = 0xFFFFULL;
constexpr uint64_t AURORA_K_UNIX_EPOCH_OF_DOS_EPOCH = 315532800ULL;  // 1980-01-01T00:00:00Z

void write_u16(std::vector<uint8_t> &out, uint16_t value) {
    out.push_back(static_cast<uint8_t>(value));
    out.push_back(static_cast<uint8_t>(value >> 8));
}

void write_u32(std::vector<uint8_t> &out, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) {
        out.push_back(static_cast<uint8_t>(value >> (8 * i)));
    }
}

void write_u64(std::vector<uint8_t> &out, uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) {
        out.push_back(static_cast<uint8_t>(value >> (8 * i)));
    }
}

/// @brief Append a 4-byte signature constant (kept as a C array to mirror APPNOTE).
void append_sig(std::vector<uint8_t> &out, const uint8_t *sig) {
    out.insert(out.end(), sig, std::next(sig, 4));
}

/// @brief Unix seconds (UTC) to MS-DOS packed date/time (APPNOTE.TXT 4.4.6).
void unix_to_dos(uint64_t unix_seconds, uint16_t &time, uint16_t &date) {
    time = 0;
    date = 0;
    if (unix_seconds < AURORA_K_UNIX_EPOCH_OF_DOS_EPOCH) {
        return;  // pre-1980 cannot be represented; the Extended Timestamp still carries it
    }
    const uint64_t days = unix_seconds / 86400;
    const uint64_t seconds_of_day = unix_seconds % 86400;
    // civil_from_days (Howard Hinnant): y/m/d from days since 1970-01-01.
    const uint64_t z = days + 719468;
    const uint64_t era = z / 146097;
    const uint64_t doe = z - (era * 146097);
    const uint64_t yoe = (doe - (doe / 1460) + (doe / 36524) - (doe / 146096)) / 365;
    const uint64_t y = yoe + (era * 400);
    const uint64_t doy = doe - ((365 * yoe) + (yoe / 4) - (yoe / 100));
    const uint64_t mp = ((5 * doy) + 2) / 153;
    const uint64_t d = doy - (((153 * mp) + 2) / 5) + 1;
    const uint64_t m = mp < 10 ? mp + 3 : mp - 9;
    const uint64_t year = m <= 2 ? y + 1 : y;
    if (year > 2107) {
        return;  // DOS date tops out at 2107; store zero and rely on the extra field
    }
    date = static_cast<uint16_t>(((year - 1980) << 9) | (m << 5) | d);
    time = static_cast<uint16_t>(((seconds_of_day / 3600) << 11) | ((seconds_of_day / 60 % 60) << 5) |
                                 (seconds_of_day % 60 / 2));
}

enum class Method : uint8_t { Store, Deflate, BZip2 };

/// @brief Resolve the requested slug + level onto a zip method (01 §3.2 mapping).
auto next_method(const std::string &slug, int level) -> Method {
    if (slug == "store" || slug == "copy" || level == 0) {
        return Method::Store;
    }
    if (slug == "bzip2" || slug == "bz2") {
        return Method::BZip2;
    }
    return Method::Deflate;  // default: empty slug or "deflate"
}

/// @brief Central-directory record kept until finish() writes the directory.
struct CdRecord {
    std::vector<uint8_t> name;
    uint16_t version_needed = 20;
    uint16_t method = AURORA_K_METHOD_STORE;
    uint16_t flags = 0;
    uint16_t dos_time = 0;
    uint16_t dos_date = 0;
    uint32_t crc = 0;
    uint64_t packed = 0;
    uint64_t unpacked = 0;
    uint64_t local_offset = 0;
    uint32_t external = 0;
    uint32_t mtime = 0;
    /// Self-relative SECURITY_DESCRIPTOR for the 0x4453 extra; empty = not stored.
    std::vector<uint8_t> acl;
    /// AES extra payload (version | "AE" | strength | method); empty for plain entries.
    bool aes = false;
    uint16_t aes_method = AURORA_K_METHOD_STORE;
};

/// @brief Pipeline job result: encoded bytes plus the plaintext CRC.
struct ZipEncoded {
    std::vector<uint8_t> bytes;
    uint32_t crc = 0;
    /// Method the payload must be decoded with (Store/Deflate/BZip2), independent of the
    /// 99 wrapper.
    uint16_t method = AURORA_K_METHOD_STORE;
    bool encrypted = false;
};

/// @brief An entry whose encode job is queued but not yet written to disk.
struct PendingEntry {
    std::string name;
    uint16_t dos_time = 0;
    uint16_t dos_date = 0;
    uint32_t mtime = 0;
    uint64_t unpacked = 0;
    uint32_t external = 0;
    std::vector<uint8_t> acl;
    uint64_t job_id = 0;
};

class ZipWriter final : public IArchiveWriter {
  public:
    ZipWriter(const ZipWriter &) = delete;
    auto operator=(const ZipWriter &) -> ZipWriter & = delete;
    ZipWriter(ZipWriter &&) = delete;
    auto operator=(ZipWriter &&) -> ZipWriter & = delete;

    ZipWriter(std::string path, CreateOptions options)
        : path_(std::move(path)), options_(std::move(options)), pool_(options_.threads) {
        file_ = io::fopen_utf8(path_, "wb");
        if (file_ == nullptr) {
            log::error(log::Channel::Format, "zip writer: cannot open " + path_ + " for writing");
        }
    }

    ~ZipWriter() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    auto add(const EntryInfo &info, ByteReader &source) -> Result<void> override {
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "zip writer target not open", "check the output path"));
        }
        if (finished_) {
            return Result<void>::failure(
                make_error(AzErrorCode::JobspecInvalid, "zip writer already finished", "create a new writer per archive"));
        }

        auto safe = az::fs::sanitize_path({}, info.path);
        if (!safe) {
            return Result<void>::failure(safe.error());
        }
        std::string name = std::move(safe.value().name);

        std::vector<uint8_t> payload;
        uint32_t external = 0;
        const uint32_t win_attributes = info.win_attributes & 0xFFFFU;
        if (info.kind == EntryKind::Symlink) {
            // Symlink target travels as the entry payload (unix convention in zip).
            payload.assign(info.link_target.begin(), info.link_target.end());
            external = 0xA1FF0000U | win_attributes;  // S_IFLNK | 0777 in the high half
        } else if (info.kind == EntryKind::Directory) {
            if (!name.ends_with('/')) {
                name.push_back('/');
            }
            external = (040755U << 16) | (win_attributes != 0 ? win_attributes : 0x10U);
        } else {
            auto bytes = read_all(source);
            if (!bytes) {
                return Result<void>::failure(bytes.error());
            }
            payload = std::move(bytes.value());
            external = info.mode != 0 ? ((info.mode & 0xFFFFU) << 16) : (0100644U << 16);
            external |= win_attributes;
        }

        const Method method = next_method(options_.codec, options_.level);
        PendingEntry pending;
        pending.name = name;
        pending.unpacked = payload.size();
        pending.external = external;
        unix_to_dos(options_.store_mtime ? info.mtime : 0, pending.dos_time, pending.dos_date);
        pending.mtime = options_.store_mtime ? static_cast<uint32_t>(info.mtime) : 0;
        // The local 0x4453 block costs 15 bytes of framing; keep the 16-bit size honest.
        if (!info.ntfs_acl.empty() && info.ntfs_acl.size() <= 0xFFF0U) {
            pending.acl.assign(info.ntfs_acl.begin(), info.ntfs_acl.end());
        }

        const codec::Algorithm algorithm =
            method == Method::BZip2 ? codec::Algorithm::BZip2 : codec::Algorithm::Deflate;
        // Directories keep the T1.4 behaviour: stored, never encoded (their payload
        // is empty and bzip2/deflate take no empty-input BZ_RUN/compress round).
        const bool encode_payload = info.kind != EntryKind::Directory && method != Method::Store;
        // Empty payloads stay plaintext: AE would add 28 bytes of framing to a file that
        // carries nothing, and WinZip's own writer skips them for the same reason.
        const bool encrypt = options_.password != nullptr && info.kind != EntryKind::Directory && !payload.empty();
        auto job = [algorithm, encode_payload, method, level = options_.level, payload = std::move(payload),
                    encrypt, password = options_.password]() mutable -> Result<ZipEncoded> {
            ZipEncoded out;
            out.crc = az::codec::crc32(payload.data(), payload.size());
            std::vector<uint8_t> clear;
            if (!encode_payload) {
                clear = std::move(payload);
                out.method = AURORA_K_METHOD_STORE;
            } else {
                auto compressed = encode(algorithm, payload, level);
                if (!compressed) {
                    return Result<ZipEncoded>::failure(compressed.error());
                }
                if (compressed.value().size() >= payload.size()) {
                    // Never store an expansion: fall back to stored bytes (7-Zip behaviour).
                    clear = std::move(payload);
                    out.method = AURORA_K_METHOD_STORE;
                } else {
                    clear = std::move(compressed.value());
                    out.method = static_cast<uint16_t>(method == Method::BZip2 ? AURORA_K_METHOD_B_ZIP2
                                                                               : AURORA_K_METHOD_DEFLATE);
                }
            }
            if (!encrypt) {
                out.bytes = std::move(clear);
                return Result<ZipEncoded>::success(std::move(out));
            }

#if !defined(AZ_HAVE_7Z_CONTAINER)
            return Result<ZipEncoded>::failure(
                make_error(AzErrorCode::FormatUnsupported, "zip: this build cannot encrypt",
                           "rebuild with AZ_WITH_7ZSDK=ON to write WinZip AE-1"));
#else
            out.encrypted = true;
            std::array<std::byte, AURORA_K_AES_SALT> salt{};
            if (auto filled = crypto::fill_random(reinterpret_cast<unsigned char *>(salt.data()), salt.size());
                !filled) {
                return Result<ZipEncoded>::failure(filled.error());
            }
            const auto derived = crypto::pbkdf2_hmac_sha1(password->bytes(), std::span<const std::byte>(salt),
                                                          AURORA_K_AES_ROUNDS, (2U * AURORA_K_AES_KEY) + 2U);
            if (!derived) {
                return Result<ZipEncoded>::failure(derived.error());
            }
            const auto material = derived.value().bytes();
            crypto::AesCtr aes;
            const std::array<std::byte, 16> counter{};
            if (auto mounted = aes.init(material.first(AURORA_K_AES_KEY), counter); !mounted) {
                return Result<ZipEncoded>::failure(mounted.error());
            }
            crypto::HmacSha1 mac;
            if (auto mounted = mac.init(material.subspan(AURORA_K_AES_KEY, AURORA_K_AES_KEY)); !mounted) {
                return Result<ZipEncoded>::failure(mounted.error());
            }

            // salt | 2-byte check value | ciphertext | 10-byte MAC
            out.bytes.resize(AURORA_K_AES_SALT + 2U + clear.size() + AURORA_K_AES_MAC);
            std::memcpy(out.bytes.data(), salt.data(), salt.size());
            std::memcpy(out.bytes.data() + AURORA_K_AES_SALT,
                        material.data() + (2U * AURORA_K_AES_KEY), 2U);
            std::uint8_t *cipher = out.bytes.data() + AURORA_K_AES_SALT + 2U;
            std::memcpy(cipher, clear.data(), clear.size());
            aes.process(cipher, clear.size());
            mac.update(cipher, clear.size());  // AE authenticates ciphertext, not plaintext
            crypto::secure_wipe(clear.data(), clear.size());
            const auto digest = mac.digest();
            std::memcpy(out.bytes.data() + AURORA_K_AES_SALT + 2U + clear.size(), digest.data(), AURORA_K_AES_MAC);
            return Result<ZipEncoded>::success(std::move(out));
#endif
        };
        pending.job_id = pool_.submit(std::move(job));
        pending_.push_back(std::move(pending));
        // Write whatever completed in order; this entry stays queued until its turn.
        return drain_ready(false);
    }

    auto finish() -> Result<void> override {
        if (finished_) {
            return Result<void>::success();
        }
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "zip writer target not open", "check the output path"));
        }
        auto drained = drain_ready(true);
        if (!drained) {
            return Result<void>::failure(drained.error());
        }
        const uint64_t cd_offset = offset_;
        std::vector<uint8_t> directory;
        for (const CdRecord &record : records_) {
            append_cd_entry(record, directory);
        }
        if (!directory.empty() && !emit(directory)) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "zip writer could not write the central directory", "check free disk space"));
        }
        const uint64_t cd_size = directory.size();
        const bool zip64 = records_.size() > AURORA_K_ZIP32_COUNT_LIMIT || cd_size >= AURORA_K_ZIP32_SIZE_LIMIT || cd_offset >= AURORA_K_ZIP32_SIZE_LIMIT;
        if (zip64) {
            // EOCD64 record, then its locator, then the classic EOCD with sentinels.
            std::vector<uint8_t> eocd64;
            eocd64.reserve(56);
            append_sig(eocd64, AURORA_K_SIG_EOCD64);
            write_u64(eocd64, 44);  // bytes after this size field
            write_u16(eocd64, 0x032E);
            write_u16(eocd64, 0x002E);
            write_u32(eocd64, 0);
            write_u32(eocd64, 0);
            write_u64(eocd64, records_.size());
            write_u64(eocd64, records_.size());
            write_u64(eocd64, cd_size);
            write_u64(eocd64, cd_offset);
            std::vector<uint8_t> locator;
            locator.reserve(20);
            append_sig(locator, AURORA_K_SIG_EOCD64_LOCATOR);
            write_u32(locator, 0);
            write_u64(locator, cd_offset + cd_size);
            write_u32(locator, 1);
            if (!emit(eocd64) || !emit(locator)) {
                return Result<void>::failure(
                    make_error(AzErrorCode::IoDiskFull, "zip writer could not write the ZIP64 records", "check free disk space"));
            }
        }
        std::vector<uint8_t> eocd;
        eocd.reserve(22);
        append_sig(eocd, AURORA_K_SIG_EOCD);
        write_u16(eocd, 0);
        write_u16(eocd, 0);
        write_u16(eocd, static_cast<uint16_t>(zip64 ? AURORA_K_ZIP32_COUNT_LIMIT : records_.size()));
        write_u16(eocd, static_cast<uint16_t>(zip64 ? AURORA_K_ZIP32_COUNT_LIMIT : records_.size()));
        write_u32(eocd, zip64 ? 0xFFFFFFFFU : static_cast<uint32_t>(cd_size));
        write_u32(eocd, zip64 ? 0xFFFFFFFFU : static_cast<uint32_t>(cd_offset));
        write_u16(eocd, static_cast<uint16_t>(options_.comment.size()));
        eocd.insert(eocd.end(), options_.comment.begin(), options_.comment.end());
        if (!emit(eocd) || std::fflush(file_) != 0) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "zip writer could not flush " + path_, "check free disk space"));
        }
        finished_ = true;
        return Result<void>::success();
    }

  private:
    static auto read_all(ByteReader &source) -> Result<std::vector<uint8_t>> {
        std::vector<uint8_t> out;
        std::array<uint8_t, 1U << 16> buffer{};
        for (;;) {
            size_t got = 0;
            auto result = source.read(buffer.data(), buffer.size(), got);
            if (!result) {
                return Result<std::vector<uint8_t>>::failure(result.error());
            }
            if (got == 0) {
                break;
            }
            out.insert(out.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(got));
        }
        return Result<std::vector<uint8_t>>::success(std::move(out));
    }

    /// @brief Compress one payload through the codec registry backend.
    static auto encode(codec::Algorithm algorithm, const std::vector<uint8_t> &input, int level)
        -> Result<std::vector<uint8_t>> {
        const codec::Backend *backend = codec::Registry::instance().find(algorithm);
        if (backend == nullptr) {
            return Result<std::vector<uint8_t>>::failure(
                make_error(AzErrorCode::FormatUnsupported, "zip: encoder backend not linked",
                           "this build lacks the requested codec"));
        }
        const int clamped = std::clamp(level, backend->caps.min_level, backend->caps.max_level);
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

    /// @brief Finalize one entry: local header + encoded bytes to disk, CD record kept.
    auto write_entry(const PendingEntry &pending, const ZipEncoded &encoded) -> Result<void> {
        CdRecord record;
        record.name.assign(pending.name.begin(), pending.name.end());
        record.flags = static_cast<uint16_t>(AURORA_K_FLAG_UTF8 |
                                             (encoded.encrypted ? AURORA_K_FLAG_ENCRYPTED : 0));
        record.method = encoded.encrypted ? AURORA_K_METHOD_AES : encoded.method;
        record.aes = encoded.encrypted;
        record.aes_method = encoded.method;
        record.version_needed = static_cast<uint16_t>(
            encoded.encrypted ? AURORA_K_AES_VERSION_NEEDED : (encoded.method == AURORA_K_METHOD_B_ZIP2 ? 46 : 20));
        record.packed = encoded.bytes.size();
        record.unpacked = pending.unpacked;
        record.crc = encoded.crc;
        record.external = pending.external;
        record.acl = std::move(pending.acl);
        record.dos_time = pending.dos_time;
        record.dos_date = pending.dos_date;
        record.mtime = pending.mtime;
        record.local_offset = offset_;

        std::vector<uint8_t> header;
        header.reserve(30 + record.name.size() + 48);
        append_sig(header, AURORA_K_SIG_LOCAL);
        write_u16(header, record.version_needed);
        write_u16(header, record.flags);
        write_u16(header, record.method);
        write_u16(header, record.dos_time);
        write_u16(header, record.dos_date);
        write_u32(header, record.crc);
        // ZIP64 sentinels in the local header when either size crosses 4 GiB.
        const bool entry_zip64 = record.packed >= AURORA_K_ZIP32_SIZE_LIMIT || record.unpacked >= AURORA_K_ZIP32_SIZE_LIMIT;
        write_u32(header, entry_zip64 ? 0xFFFFFFFFU : static_cast<uint32_t>(record.packed));
        write_u32(header, entry_zip64 ? 0xFFFFFFFFU : static_cast<uint32_t>(record.unpacked));
        write_u16(header, static_cast<uint16_t>(record.name.size()));
        const size_t extra_len = (entry_zip64 ? 20U : 0U) + (record.aes ? AURORA_K_AES_EXTRA_SIZE + 4U : 0U) +
                                 (options_.store_mtime ? 9U : 0U) +
                                 (record.acl.empty() ? 0U : record.acl.size() + 15U);
        write_u16(header, static_cast<uint16_t>(extra_len));
        header.insert(header.end(), record.name.begin(), record.name.end());
        if (entry_zip64) {
            write_u16(header, AURORA_K_EXTRA_ZIP64);
            write_u16(header, 16);
            write_u64(header, record.unpacked);
            write_u64(header, record.packed);
        }
        if (record.aes) {
            append_aes_extra(header, 1, record.aes_method);
        }
        if (options_.store_mtime) {
            // Extended Timestamp: id, size, flags byte, 32-bit mtime (UTC seconds).
            write_u16(header, AURORA_K_EXTRA_EXTENDED_TIMESTAMP);
            write_u16(header, 5);
            header.push_back(0x01);
            write_u32(header, record.mtime);
        }
        if (!record.acl.empty()) {
            append_ntfs_security_local(header, record.acl);
        }

        if (!emit(header) || !(encoded.bytes.empty() || emit(encoded.bytes))) {
            return Result<void>::failure(make_error(AzErrorCode::IoDiskFull,
                                                    "zip writer could not write " + pending.name,
                                                    "check free disk space"));
        }
        records_.push_back(std::move(record));
        return Result<void>::success();
    }

    /// @brief Emit the WinZip AES extra payload (0x9901): version, "AE", strength, method.
    static void append_aes_extra(std::vector<uint8_t> &out, uint16_t version, uint16_t method) {
        write_u16(out, AURORA_K_EXTRA_AES);
        write_u16(out, static_cast<uint16_t>(AURORA_K_AES_EXTRA_SIZE));
        write_u16(out, version);
        out.push_back('A');
        out.push_back('E');
        out.push_back(3);  // 3 = AES-256, the only strength this writer emits
        write_u16(out, method);
    }

    /// @brief Local 0x4453 block: sizes, version 0, stored descriptor, CRC.
    static void append_ntfs_security_local(std::vector<uint8_t> &out, const std::vector<uint8_t> &acl) {
        write_u16(out, AURORA_K_EXTRA_NTFS_SECURITY);
        write_u16(out, static_cast<uint16_t>(11U + acl.size()));
        write_u32(out, static_cast<uint32_t>(acl.size()));
        out.push_back(0);   // version 0: a single self-relative SECURITY_DESCRIPTOR
        write_u16(out, 0);  // compression: stored
        write_u32(out, az::codec::crc32(acl.data(), acl.size()));
        out.insert(out.end(), acl.begin(), acl.end());
    }

    /// @brief Central 0x4453 block: the uncompressed descriptor size only.
    static void append_ntfs_security_central(std::vector<uint8_t> &out, const std::vector<uint8_t> &acl) {
        write_u16(out, AURORA_K_EXTRA_NTFS_SECURITY);
        write_u16(out, 4);
        write_u32(out, static_cast<uint32_t>(acl.size()));
    }

    /// @brief Write every queued entry whose job finished, in submission order.
    ///
    /// With force=false this drains the completed prefix and leaves the rest queued
    /// (workers keep compressing ahead); finish() forces the tail.
    auto drain_ready(bool force) -> Result<void> {
        while (!pending_.empty()) {
            if (!force && !pool_.ready(pending_.front().job_id)) {
                break;
            }
            auto encoded = pool_.take(pending_.front().job_id);
            if (!encoded) {
                return Result<void>::failure(encoded.error());
            }
            auto wrote = write_entry(pending_.front(), encoded.value());
            if (!wrote) {
                return Result<void>::failure(wrote.error());
            }
            pending_.pop_front();
        }
        return Result<void>::success();
    }

    /// @brief Serialize one central-directory entry (46 bytes + name + extra).
    void append_cd_entry(const CdRecord &record, std::vector<uint8_t> &out) const {
        const bool size_zip64 = record.packed >= AURORA_K_ZIP32_SIZE_LIMIT || record.unpacked >= AURORA_K_ZIP32_SIZE_LIMIT;
        const bool offset_zip64 = record.local_offset >= AURORA_K_ZIP32_SIZE_LIMIT;
        append_sig(out, AURORA_K_SIG_CD);
        write_u16(out, static_cast<uint16_t>(0x0300U | record.version_needed));  // unix host, this writer's version
        write_u16(out, record.version_needed);
        write_u16(out, record.flags);
        write_u16(out, record.method);
        write_u16(out, record.dos_time);
        write_u16(out, record.dos_date);
        write_u32(out, record.crc);
        write_u32(out, size_zip64 ? 0xFFFFFFFFU : static_cast<uint32_t>(record.packed));
        write_u32(out, size_zip64 ? 0xFFFFFFFFU : static_cast<uint32_t>(record.unpacked));
        const size_t zip64_extra_len = (size_zip64 ? (offset_zip64 ? 24U : 16U) : (offset_zip64 ? 8U : 0U));
        write_u16(out, static_cast<uint16_t>(record.name.size()));
        write_u16(out, static_cast<uint16_t>(zip64_extra_len + (record.aes ? AURORA_K_AES_EXTRA_SIZE + 4U : 0U) +
                                             (options_.store_mtime ? 9U : 0U) +
                                             (record.acl.empty() ? 0U : 8U)));
        write_u16(out, 0);  // no per-entry comment
        write_u16(out, 0);  // disk start
        write_u16(out, 0);  // internal attributes
        write_u32(out, record.external);
        write_u32(out, offset_zip64 ? 0xFFFFFFFFU : static_cast<uint32_t>(record.local_offset));
        out.insert(out.end(), record.name.begin(), record.name.end());
        if (size_zip64 || offset_zip64) {
            // ZIP64 CD extra: 8-byte replacements in order, only for sentinel fields.
            write_u16(out, AURORA_K_EXTRA_ZIP64);
            write_u16(out, static_cast<uint16_t>(size_zip64 ? (offset_zip64 ? 24U : 16U) : 8U));
            if (size_zip64) {
                write_u64(out, record.unpacked);
                write_u64(out, record.packed);
            }
            if (offset_zip64) {
                write_u64(out, record.local_offset);
            }
        }
        if (record.aes) {
            append_aes_extra(out, 1, record.aes_method);
        }
        if (options_.store_mtime) {
            write_u16(out, AURORA_K_EXTRA_EXTENDED_TIMESTAMP);
            write_u16(out, 5);
            out.push_back(0x01);
            write_u32(out, record.mtime);
        }
        if (!record.acl.empty()) {
            append_ntfs_security_central(out, record.acl);
        }
    }

    bool emit(const std::vector<uint8_t> &bytes) {
        if (bytes.empty()) {
            return true;
        }
        if (std::fwrite(bytes.data(), 1, bytes.size(), file_) != bytes.size()) {
            return false;
        }
        offset_ += bytes.size();
        return true;
    }

    std::string path_;
    CreateOptions options_;
    std::FILE *file_ = nullptr;
    bool finished_ = false;
    uint64_t offset_ = 0;
    std::vector<CdRecord> records_;
    pipeline::JobPipeline<ZipEncoded> pool_;
    std::deque<PendingEntry> pending_;
};

auto create_writer(const std::string &path, const CreateOptions &options) -> Result<std::unique_ptr<IArchiveWriter>> {
    if (options.level < 0 || options.level > 9) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::JobspecInvalid, "compression level out of range", "use 0-9"));
    }
    if (options.dict_size != 0) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(make_error(
            AzErrorCode::FormatUnsupported, "zip does not support dictionary overrides",
            "the deflate window is fixed by RFC 1951; leave dict_size 0 (bzip2 has no dictionary knob)"));
    }
    const std::string &codec = options.codec;
    if (!codec.empty() && codec != "store" && codec != "copy" && codec != "deflate" && codec != "bzip2" && codec != "bz2") {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::JobspecInvalid, "unknown zip codec \"" + codec + "\"",
                       "supported: store, deflate, bzip2"));
    }
    if (!options.volume_size.empty()) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::FormatUnsupported, "zip volumes are not implemented", "leave volume_size empty (T1.13)"));
    }
    if (options.password != nullptr && options.password->empty()) {
        // An empty string is not "no password": AE would derive a key from nothing and the
        // user would think the archive is protected. Refuse instead (05 §4).
        return Result<std::unique_ptr<IArchiveWriter>>::failure(make_error(
            AzErrorCode::CliOptionInvalid, "zip: empty password", "omit the password for a plaintext archive"));
    }
    if (options.comment.size() > 0xFFFFU) {
        // The EOCD comment length is 16-bit; silently truncating would corrupt the record.
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::JobspecInvalid, "zip comments are limited to 65535 bytes",
                       "shorten the comment"));
    }
    return Result<std::unique_ptr<IArchiveWriter>>::success(std::make_unique<ZipWriter>(path, options));
}

}  // namespace

void register_writer() {
    if (auto reg = FormatRegistry::instance().register_writer(Format::Zip, create_writer); !reg) {
        log::error(log::Channel::Format, "zip writer registration rejected: " + reg.error().message);
    }
}

}  // namespace az::format::zip

#else  // !AZ_HAVE_ZLIB

namespace az::format::zip {
void register_writer() {}  // zlib not linked: registry stays honest.
}  // namespace az::format::zip

#endif  // AZ_HAVE_ZLIB
