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
///    written -- no data descriptors. Bounded streaming lands with T1.8.
///
/// Scope refusals, reported at creation time rather than by writing a half-archive:
/// AES (T2.1), volumes (T1.13), comments (P2), unknown codec slugs, out-of-range level.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/format/registry.h"
#include "az/logger.h"

#if defined(AZ_HAVE_ZLIB)

namespace az::format::zip {
namespace {

constexpr uint8_t kSigLocal[] = {0x50, 0x4B, 0x03, 0x04};
constexpr uint8_t kSigCd[] = {0x50, 0x4B, 0x01, 0x02};
constexpr uint8_t kSigEocd[] = {0x50, 0x4B, 0x05, 0x06};
constexpr uint8_t kSigEocd64[] = {0x50, 0x4B, 0x06, 0x06};
constexpr uint8_t kSigEocd64Locator[] = {0x50, 0x4B, 0x06, 0x07};

constexpr uint16_t kMethodStore = 0;
constexpr uint16_t kMethodDeflate = 8;
constexpr uint16_t kMethodBZip2 = 12;

constexpr uint16_t kFlagUtf8 = 0x0800;
constexpr uint16_t kExtraZip64 = 0x0001;
constexpr uint16_t kExtraExtendedTimestamp = 0x5455;

constexpr uint64_t kZip32SizeLimit = 0xFFFFFFFFull;
constexpr uint64_t kZip32CountLimit = 0xFFFFull;
constexpr uint64_t kUnixEpochOfDosEpoch = 315532800ull;  // 1980-01-01T00:00:00Z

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

/// @brief Unix seconds (UTC) to MS-DOS packed date/time (APPNOTE.TXT 4.4.6).
void unix_to_dos(uint64_t unix_seconds, uint16_t &time, uint16_t &date) {
    time = 0;
    date = 0;
    if (unix_seconds < kUnixEpochOfDosEpoch) {
        return;  // pre-1980 cannot be represented; the Extended Timestamp still carries it
    }
    const uint64_t days = unix_seconds / 86400;
    const uint64_t seconds_of_day = unix_seconds % 86400;
    // civil_from_days (Howard Hinnant): y/m/d from days since 1970-01-01.
    const uint64_t z = days + 719468;
    const uint64_t era = z / 146097;
    const uint64_t doe = z - era * 146097;
    const uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const uint64_t y = yoe + era * 400;
    const uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const uint64_t mp = (5 * doy + 2) / 153;
    const uint64_t d = doy - (153 * mp + 2) / 5 + 1;
    const uint64_t m = mp < 10 ? mp + 3 : mp - 9;
    const uint64_t year = m <= 2 ? y + 1 : y;
    if (year > 2107) {
        return;  // DOS date tops out at 2107; store zero and rely on the extra field
    }
    date = static_cast<uint16_t>(((year - 1980) << 9) | (m << 5) | d);
    time = static_cast<uint16_t>(((seconds_of_day / 3600) << 11) | ((seconds_of_day / 60 % 60) << 5) |
                                 (seconds_of_day % 60 / 2));
}

enum class Method : int { Store, Deflate, BZip2 };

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
    uint16_t method = kMethodStore;
    uint16_t dos_time = 0;
    uint16_t dos_date = 0;
    uint32_t crc = 0;
    uint64_t packed = 0;
    uint64_t unpacked = 0;
    uint64_t local_offset = 0;
    uint32_t external = 0;
    uint32_t mtime = 0;
};

class ZipWriter final : public IArchiveWriter {
  public:
    ZipWriter(std::string path, CreateOptions options) : path_(std::move(path)), options_(std::move(options)) {
#if defined(_WIN32)
        fopen_s(&file_, path_.c_str(), "wb");
#else
        file_ = std::fopen(path_.c_str(), "wb");
#endif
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

        std::string name = info.path;
        std::replace(name.begin(), name.end(), '\\', '/');
        if (name.empty() || name.front() == '/') {
            return Result<void>::failure(make_error(AzErrorCode::PathEscapeDetected, "zip writer: entry name \"" + name + "\" is invalid",
                                                     "entry names must be relative and non-empty"));
        }

        std::vector<uint8_t> payload;
        uint32_t external = 0;
        if (info.kind == EntryKind::Symlink) {
            // Symlink target travels as the entry payload (unix convention in zip).
            payload.assign(info.link_target.begin(), info.link_target.end());
            external = 0xA1FF0000u;  // S_IFLNK | 0777 in the high half
        } else if (info.kind == EntryKind::Directory) {
            if (!name.ends_with('/')) {
                name.push_back('/');
            }
            external = ((040755u << 16) | 0x10u);
        } else {
            auto bytes = read_all(source);
            if (!bytes) {
                return Result<void>::failure(bytes.error());
            }
            payload = std::move(bytes.value());
            external = info.mode != 0 ? ((info.mode & 0xFFFFu) << 16) : (0100644u << 16);
        }

        const Method method = next_method(options_.codec, options_.level);
        std::vector<uint8_t> compressed;
        if (info.kind != EntryKind::Directory && method != Method::Store) {
            const auto algorithm = method == Method::BZip2 ? codec::Algorithm::BZip2 : codec::Algorithm::Deflate;
            auto encoded = encode(algorithm, payload, options_.level);
            if (!encoded) {
                return Result<void>::failure(encoded.error());
            }
            compressed = std::move(encoded.value());
            if (compressed.size() >= payload.size()) {
                // Never store an expansion: fall back to stored bytes (7-Zip behaviour).
                compressed.clear();
            }
        }
        const bool stored = compressed.empty();
        const std::vector<uint8_t> &out_bytes = stored ? payload : compressed;

        CdRecord record;
        record.name.assign(name.begin(), name.end());
        record.method = static_cast<uint16_t>(stored ? kMethodStore : (method == Method::BZip2 ? kMethodBZip2 : kMethodDeflate));
        record.version_needed = static_cast<uint16_t>(method == Method::BZip2 && !stored ? 46 : 20);
        record.packed = out_bytes.size();
        record.unpacked = payload.size();
        record.crc = az::codec::crc32(payload.data(), payload.size());
        record.external = external;
        unix_to_dos(options_.store_mtime ? info.mtime : 0, record.dos_time, record.dos_date);
        record.mtime = options_.store_mtime ? static_cast<uint32_t>(info.mtime) : 0;
        record.local_offset = offset_;

        std::vector<uint8_t> header;
        header.reserve(30 + name.size() + 32);
        header.insert(header.end(), kSigLocal, kSigLocal + 4);
        write_u16(header, record.version_needed);
        write_u16(header, kFlagUtf8);
        write_u16(header, record.method);
        write_u16(header, record.dos_time);
        write_u16(header, record.dos_date);
        write_u32(header, record.crc);
        // ZIP64 sentinels in the local header when either size crosses 4 GiB.
        const bool entry_zip64 = record.packed >= kZip32SizeLimit || record.unpacked >= kZip32SizeLimit;
        write_u32(header, entry_zip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(record.packed));
        write_u32(header, entry_zip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(record.unpacked));
        const size_t name_len = record.name.size();
        write_u16(header, static_cast<uint16_t>(name_len));
        const size_t extra_len = (entry_zip64 ? 20u : 0u) + (options_.store_mtime ? 9u : 0u);
        write_u16(header, static_cast<uint16_t>(extra_len));
        header.insert(header.end(), name.begin(), name.end());
        if (entry_zip64) {
            write_u16(header, kExtraZip64);
            write_u16(header, 16);
            write_u64(header, record.unpacked);
            write_u64(header, record.packed);
        }
        if (options_.store_mtime) {
            // Extended Timestamp: id, size, flags byte, 32-bit mtime (UTC seconds).
            write_u16(header, kExtraExtendedTimestamp);
            write_u16(header, 5);
            header.push_back(0x01);
            write_u32(header, record.mtime);
        }

        if (!emit(header) || !(out_bytes.empty() || emit(out_bytes))) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "zip writer could not write " + name, "check free disk space"));
        }
        records_.push_back(std::move(record));
        return Result<void>::success();
    }

    auto finish() -> Result<void> override {
        if (finished_) {
            return Result<void>::success();
        }
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "zip writer target not open", "check the output path"));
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
        const bool zip64 = records_.size() > kZip32CountLimit || cd_size >= kZip32SizeLimit || cd_offset >= kZip32SizeLimit;
        if (zip64) {
            // EOCD64 record, then its locator, then the classic EOCD with sentinels.
            std::vector<uint8_t> eocd64;
            eocd64.reserve(56);
            eocd64.insert(eocd64.end(), kSigEocd64, kSigEocd64 + 4);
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
            locator.insert(locator.end(), kSigEocd64Locator, kSigEocd64Locator + 4);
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
        eocd.insert(eocd.end(), kSigEocd, kSigEocd + 4);
        write_u16(eocd, 0);
        write_u16(eocd, 0);
        write_u16(eocd, static_cast<uint16_t>(zip64 ? kZip32CountLimit : records_.size()));
        write_u16(eocd, static_cast<uint16_t>(zip64 ? kZip32CountLimit : records_.size()));
        write_u32(eocd, zip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(cd_size));
        write_u32(eocd, zip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(cd_offset));
        write_u16(eocd, 0);  // no archive comment slot yet (FR-CMP-12 is P2)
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
        std::array<uint8_t, 1u << 16> buffer{};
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

    /// @brief Serialize one central-directory entry (46 bytes + name + extra).
    void append_cd_entry(const CdRecord &record, std::vector<uint8_t> &out) const {
        const bool size_zip64 = record.packed >= kZip32SizeLimit || record.unpacked >= kZip32SizeLimit;
        const bool offset_zip64 = record.local_offset >= kZip32SizeLimit;
        out.insert(out.end(), kSigCd, kSigCd + 4);
        write_u16(out, static_cast<uint16_t>(0x0300u | record.version_needed));  // unix host, this writer's version
        write_u16(out, record.version_needed);
        write_u16(out, kFlagUtf8);
        write_u16(out, record.method);
        write_u16(out, record.dos_time);
        write_u16(out, record.dos_date);
        write_u32(out, record.crc);
        write_u32(out, size_zip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(record.packed));
        write_u32(out, size_zip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(record.unpacked));
        const size_t zip64_extra_len = (size_zip64 ? (offset_zip64 ? 24u : 16u) : (offset_zip64 ? 8u : 0u));
        write_u16(out, static_cast<uint16_t>(record.name.size()));
        write_u16(out, static_cast<uint16_t>(zip64_extra_len + (options_.store_mtime ? 9u : 0u)));
        write_u16(out, 0);  // no per-entry comment
        write_u16(out, 0);  // disk start
        write_u16(out, 0);  // internal attributes
        write_u32(out, record.external);
        write_u32(out, offset_zip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(record.local_offset));
        out.insert(out.end(), record.name.begin(), record.name.end());
        if (size_zip64 || offset_zip64) {
            // ZIP64 CD extra: 8-byte replacements in order, only for sentinel fields.
            write_u16(out, kExtraZip64);
            write_u16(out, static_cast<uint16_t>(size_zip64 ? (offset_zip64 ? 24u : 16u) : 8u));
            if (size_zip64) {
                write_u64(out, record.unpacked);
                write_u64(out, record.packed);
            }
            if (offset_zip64) {
                write_u64(out, record.local_offset);
            }
        }
        if (options_.store_mtime) {
            write_u16(out, kExtraExtendedTimestamp);
            write_u16(out, 5);
            out.push_back(0x01);
            write_u32(out, record.mtime);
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
};

auto create_writer(const std::string &path, const CreateOptions &options) -> Result<std::unique_ptr<IArchiveWriter>> {
    if (options.level < 0 || options.level > 9) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::JobspecInvalid, "compression level out of range", "use 0-9"));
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
    if (!options.comment.empty()) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::FormatUnsupported, "zip comments are not implemented", "leave comment empty (P2)"));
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
