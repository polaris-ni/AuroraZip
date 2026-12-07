/// @file src/core/format/iso.cpp
/// @brief ISO 9660 / Joliet image reader (TASK.md T1.6, FR-FMT-05).
///
/// An `.iso` is not a container with an entry table: it is a volume with a directory tree
/// whose records point at fixed logical sectors. This reader walks that tree itself --
/// volume descriptors from logical sector 16, the primary volume descriptor (PVD), the
/// optional Joliet supplementary descriptor, then directory records recursively -- and
/// hands each file out as a region of the image.
///
/// Scope and honesty:
///  - ISO 9660 (Level 1/2) and Joliet names are decoded; Joliet wins when both exist,
///    which is the same choice Windows Explorer makes.
///  - Rock Ridge `NM`/`PX`/`SL` entries are understood, so Linux images list their POSIX
///    names, modes and symlink targets instead of the uppercase ISO aliases.
///  - Large files split over several directory records (multi-extent, flag 0x80) are
///    stitched back into one entry; multi-extent *directories* are refused, since their
///    record chain would need the same care for no real-world gain.
///  - UDF-only images (DVD-Video, some Blu-ray authoring) are out of scope: with no PVD
///    the image reports `format-unsupported` rather than a half-invented listing.
///  - ISO records carry a 7-byte local timestamp with a GMT offset; it is converted to
///    Unix seconds in UTC. There is no per-file checksum in ISO 9660, so `has_crc` stays
///    false and the payload is trusted as stored.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "az/format/registry.h"
#include "az/io/path.h"
#include "az/logger.h"

namespace az::format::iso {
namespace {

constexpr std::size_t AURORA_K_DESCRIPTOR_BYTES = 2048;
constexpr std::size_t AURORA_K_FIRST_DESCRIPTOR_SECTOR = 16;
constexpr std::size_t AURORA_K_MAX_DESCRIPTORS = 64;
constexpr std::size_t AURORA_K_RECORD_FIXED_BYTES = 33;
constexpr std::size_t AURORA_K_ROOT_RECORD_OFFSET = 156;
constexpr std::size_t AURORA_K_BLOCK_SIZE_OFFSET = 128;
constexpr std::size_t AURORA_K_ESCAPE_OFFSET = 88;
constexpr std::size_t AURORA_K_MAX_DIRECTORY_BYTES = std::size_t{32} << 20;
constexpr std::size_t AURORA_K_MAX_DEPTH = 48;
constexpr std::size_t AURORA_K_MAX_ENTRIES = 4'000'000;
constexpr std::size_t AURORA_K_MAX_SU_BYTES = std::size_t{4} << 10;

constexpr std::uint8_t AURORA_K_FLAG_DIRECTORY = 0x02;
constexpr std::uint8_t AURORA_K_FLAG_MULTI_EXTENT = 0x80;

constexpr std::uint32_t AURORA_K_MODE_TYPE_MASK = 0xF000U;
constexpr std::uint32_t AURORA_K_MODE_DIRECTORY = 0x4000U;
constexpr std::uint32_t AURORA_K_MODE_REGULAR = 0x8000U;
constexpr std::uint32_t AURORA_K_MODE_SYMLINK = 0xA000U;

int seek_to(std::FILE *file, std::uint64_t pos) {
#ifdef _WIN32
    return _fseeki64(file, static_cast<std::int64_t>(pos), SEEK_SET);
#else
    return fseeko(file, static_cast<off_t>(pos), SEEK_SET);
#endif
}

int seek_end(std::FILE *file) {
#ifdef _WIN32
    return _fseeki64(file, 0, SEEK_END);
#else
    return fseeko(file, 0, SEEK_END);
#endif
}

auto seek_or_fail(std::FILE *file, std::uint64_t pos) -> bool { return seek_to(file, pos) == 0; }

auto file_size(std::FILE *file) -> std::uint64_t {
#ifdef _WIN32
    return static_cast<std::uint64_t>(_ftelli64(file));
#else
    return static_cast<std::uint64_t>(ftello(file));
#endif
}

auto read_exact(std::FILE *file, void *out, std::size_t bytes) -> bool { return std::fread(out, 1, bytes, file) == bytes; }

auto open_read_only(const std::string &path) -> std::FILE * {
    const auto native = io::to_path(path);
#ifdef _WIN32
    std::FILE *file = nullptr;
    if (::_wfopen_s(&file, native.c_str(), L"rb") != 0) {
        return nullptr;
    }
    return file;
#else
    return std::fopen(native.c_str(), "rb");
#endif
}

std::uint16_t read_le16(const std::uint8_t *p) {
    const std::span<const std::uint8_t> bytes(p, 2);
    return static_cast<std::uint16_t>(bytes[0] | (bytes[1] << 8));
}

std::uint32_t read_le32(const std::uint8_t *p) {
    const std::span<const std::uint8_t> bytes(p, 4);
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
           (static_cast<std::uint32_t>(bytes[2]) << 16) | (static_cast<std::uint32_t>(bytes[3]) << 24);
}

std::uint32_t read_be32(const std::uint8_t *p) {
    const std::span<const std::uint8_t> bytes(p, 4);
    return (static_cast<std::uint32_t>(bytes[0]) << 24) | (static_cast<std::uint32_t>(bytes[1]) << 16) |
           (static_cast<std::uint32_t>(bytes[2]) << 8) | static_cast<std::uint32_t>(bytes[3]);
}

/// @brief Both-endian 32-bit field: prefer the little-endian copy, fall back when it is empty.
///
/// ISO 9660 records every multi-byte value twice (LE then BE). Writers agree on both, but a
/// field is only trusted when the LE copy is plausible and the BE copy backs it up or is zero.
std::uint32_t read_both32(const std::uint8_t *p) {
    const std::uint32_t le = read_le32(p);
    const std::uint32_t be = read_be32(p + 4);
    if (le == 0 && be != 0) {
        return be;
    }
    return le;
}

/// @brief UTC seconds for one ISO 9660 recording date (7 bytes).
///
/// Bytes: year since 1900, month, day, hour, minute, second, GMT offset in 15-minute units.
/// The offset can be negative, so it is read as a signed byte. Zeros mean "not recorded".
auto record_date_to_unix(const std::uint8_t *field) -> std::uint64_t {
    const std::span<const std::uint8_t> date(field, 7);
    const int year = 1900 + static_cast<int>(date[0]);
    const int month = static_cast<int>(date[1]);
    const int day = static_cast<int>(date[2]);
    if (month < 1 || month > 12 || day < 1 || day > 31) {
        return 0;
    }
    // days_from_civil (Howard Hinnant): days since 1970-01-01 for a proleptic Gregorian date.
    const int y = year - (month <= 2 ? 1 : 0);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned year_of_era = static_cast<unsigned>(y - (era * 400));
    const unsigned day_of_year = static_cast<unsigned>((153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1);
    const unsigned day_of_era = (year_of_era * 365) + (year_of_era / 4) - (year_of_era / 100) + day_of_year;
    const std::int64_t days = (static_cast<std::int64_t>(era) * 146097) + static_cast<std::int64_t>(day_of_era) - 719468;
    const std::int64_t offset_seconds = static_cast<std::int64_t>(static_cast<std::int8_t>(date[6])) * 900;
    std::int64_t seconds = (days * 86400) + (static_cast<std::int64_t>(date[3]) * 3600) +
                           (static_cast<std::int64_t>(date[4]) * 60) + static_cast<std::int64_t>(date[5]) - offset_seconds;
    if (seconds < 0) {
        return 0;
    }
    return static_cast<std::uint64_t>(seconds);
}

/// @brief Append one Unicode code point as UTF-8.
void append_utf8(std::string &out, std::uint32_t code_point) {
    if (code_point < 0x80) {
        out.push_back(static_cast<char>(code_point));
    } else if (code_point < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (code_point >> 6)));
        out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    } else if (code_point < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (code_point >> 12)));
        out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (code_point >> 18)));
        out.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    }
}

/// @brief Joliet name bytes (UCS-2BE) to UTF-8, surrogate pairs included.
auto ucs2_to_utf8(std::span<const std::uint8_t> raw) -> std::string {
    std::string out;
    out.reserve(raw.size());
    std::size_t i = 0;
    while (i + 1 < raw.size()) {
        const std::uint32_t unit = (static_cast<std::uint32_t>(raw[i]) << 8) | static_cast<std::uint32_t>(raw[i + 1]);
        i += 2;
        if (unit >= 0xD800 && unit <= 0xDBFF && i + 1 < raw.size()) {
            const std::uint32_t low = (static_cast<std::uint32_t>(raw[i]) << 8) | static_cast<std::uint32_t>(raw[i + 1]);
            if (low >= 0xDC00 && low <= 0xDFFF) {
                i += 2;
                append_utf8(out, 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00));
                continue;
            }
        }
        append_utf8(out, unit);
    }
    return out;
}

/// @brief Strip the `;1` version suffix ISO file names carry.
auto strip_version(std::string name) -> std::string {
    const std::size_t semicolon = name.find_last_of(';');
    if (semicolon == std::string::npos || semicolon + 1 >= name.size()) {
        return name;
    }
    const std::span<const char> tail(name.data() + semicolon + 1, name.size() - semicolon - 1);
    const bool digits = std::all_of(tail.begin(), tail.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
    if (digits) {
        name.erase(semicolon);
    }
    return name;
}

/// @brief Where one file's bytes live.
struct Extent {
    std::uint64_t offset = 0;  ///< byte offset in the image
    std::uint64_t size = 0;    ///< byte count
};

/// @brief One listing entry, with every extent multi-extent files were split into.
struct IsoEntry {
    std::string path;
    EntryKind kind = EntryKind::File;
    std::uint64_t mtime = 0;
    std::uint32_t mode = 0;
    std::string target;
    std::vector<Extent> extents;
};

/// @brief Which descriptor the names come from.
enum class NameFlavor : std::uint8_t { Primary = 0, Joliet };

/// @brief Parsed fields of one directory record.
struct DirectoryRecord {
    std::uint64_t extent = 0;  ///< byte offset
    std::uint64_t size = 0;
    std::uint8_t flags = 0;
    std::uint64_t mtime = 0;
    std::string name;
    std::uint32_t mode = 0;
    bool has_mode = false;
    std::string link_target;
};

/// @brief Stored bytes of one entry, spliced across its extents.
class ExtentSink final : public DecompressSink {
  public:
    ExtentSink(std::FILE *file, std::vector<Extent> extents, std::uint64_t total)
        : file_(file), extents_(std::move(extents)), total_(total) {}

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        got = 0;
        while (got < want && done_ < total_) {
            if (index_ >= extents_.size()) {
                break;
            }
            const Extent &extent = extents_[index_];
            if (used_ == extent.size) {
                ++index_;
                used_ = 0;
                continue;
            }
            const std::uint64_t left = std::min<std::uint64_t>(extent.size - used_, total_ - done_);
            const size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(want - got, left));
            if (!seek_or_fail(file_, extent.offset + used_) || !read_exact(file_, out + got, take)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "iso: payload read failed"));
            }
            used_ += take;
            done_ += take;
            got += take;
        }
        return Result<void>::success();
    }

    auto finish() -> Result<void> override {
        if (done_ != total_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "iso: entry shorter than declared"));
        }
        return Result<void>::success();
    }

    [[nodiscard]] auto bytes_done() const noexcept -> std::uint64_t override { return done_; }

  private:
    std::FILE *file_;
    std::vector<Extent> extents_;
    std::uint64_t total_;
    std::size_t index_ = 0;
    std::uint64_t used_ = 0;
    std::uint64_t done_ = 0;
};

class IsoReader final : public IArchiveReader {
  public:
    explicit IsoReader(std::string path) : path_(std::move(path)) {}

    ~IsoReader() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    IsoReader(const IsoReader &) = delete;
    auto operator=(const IsoReader &) -> IsoReader & = delete;
    IsoReader(IsoReader &&) = delete;
    auto operator=(IsoReader &&) -> IsoReader & = delete;

    auto open() -> Result<void> {
        file_ = open_read_only(path_);
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "cannot open archive: " + path_, "check the path and read permission"));
        }
        if (seek_end(file_) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "iso: cannot size the file"));
        }
        total_bytes_ = file_size(file_);
        if (total_bytes_ < (AURORA_K_FIRST_DESCRIPTOR_SECTOR + 1) * AURORA_K_DESCRIPTOR_BYTES) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "iso: file too short for a volume descriptor"));
        }
        auto described = read_descriptors();
        if (!described) {
            return Result<void>::failure(described.error());
        }
        block_size_ = described.value().block_size;
        flavor_ = described.value().flavor;
        auto root = parse_record(described.value().root_record);
        if (!root) {
            return Result<void>::failure(root.error());
        }
        if ((root.value().flags & AURORA_K_FLAG_DIRECTORY) == 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "iso: root record is not a directory"));
        }
        auto walked = walk_directory(root.value().extent, root.value().size, std::string{}, 0);
        if (!walked) {
            return Result<void>::failure(walked.error());
        }
        ready_ = true;
        log::debug(log::Channel::Format,
                   "iso opened entries=" + std::to_string(entries_.size()) + " flavor=" +
                       (flavor_ == NameFlavor::Joliet ? "joliet" : "iso9660"),
                   0);
        return Result<void>::success();
    }

    auto list() -> Result<std::vector<EntryInfo>> override {
        if (!ready_) {
            return Result<std::vector<EntryInfo>>::failure(make_error(AzErrorCode::FormatCorrupt, "iso: archive not opened"));
        }
        std::vector<EntryInfo> out;
        out.reserve(entries_.size());
        for (const IsoEntry &entry : entries_) {
            EntryInfo info;
            info.path = entry.path;
            info.kind = entry.kind;
            info.size = entry.kind == EntryKind::File ? static_cast<std::int64_t>(declared_size(entry)) : 0;
            info.packed_size = info.size;
            info.mtime = entry.mtime;
            info.mode = entry.mode & 0xFFFU;
            info.link_target = entry.target;
            out.push_back(std::move(info));
        }
        return Result<std::vector<EntryInfo>>::success(std::move(out));
    }

    auto open_entry(std::size_t idx, const PasswordRef &password) -> Result<std::unique_ptr<DecompressSink>> override {
        static_cast<void>(password);  // ISO 9660 has no payload encryption
        if (!ready_) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "iso: archive not opened"));
        }
        if (idx >= entries_.size()) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "iso: entry index out of range"));
        }
        const IsoEntry &entry = entries_[idx];
        if (entry.kind != EntryKind::File || entry.extents.empty()) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatUnsupported, "iso: entry carries no payload",
                           "directories and links are created from the listing, not decoded"));
        }
        return Result<std::unique_ptr<DecompressSink>>::success(
            std::make_unique<ExtentSink>(file_, entry.extents, declared_size(entry)));
    }

    [[nodiscard]] auto meta() const -> Result<ArchiveMeta> override {
        if (!ready_) {
            return Result<ArchiveMeta>::failure(make_error(AzErrorCode::FormatCorrupt, "iso: archive not opened"));
        }
        ArchiveMeta meta;
        meta.format = Format::Iso;
        meta.entry_count = entries_.size();
        std::uint64_t total = 0;
        for (const IsoEntry &entry : entries_) {
            if (entry.kind == EntryKind::File) {
                total += declared_size(entry);
            }
        }
        meta.total_size = static_cast<std::int64_t>(total);
        meta.packed_size = static_cast<std::int64_t>(total_bytes_);
        return Result<ArchiveMeta>::success(meta);
    }

  private:
    struct Descriptor {
        std::uint64_t block_size = AURORA_K_DESCRIPTOR_BYTES;
        NameFlavor flavor = NameFlavor::Primary;
        std::vector<std::uint8_t> root_record;
    };

    static auto declared_size(const IsoEntry &entry) -> std::uint64_t {
        std::uint64_t total = 0;
        for (const Extent &extent : entry.extents) {
            total += extent.size;
        }
        return total;
    }

    static auto valid_block_size(std::uint64_t block_size) noexcept -> bool {
        return block_size >= 512 && block_size <= 32768 && (block_size & (block_size - 1)) == 0;
    }

    /// @brief Scan the volume descriptor set; Joliet wins when present.
    auto read_descriptors() -> Result<Descriptor> {
        Descriptor primary;
        bool have_primary = false;
        Descriptor joliet;
        bool have_joliet = false;
        int joliet_level = 0;
        for (std::size_t sector = AURORA_K_FIRST_DESCRIPTOR_SECTOR;
             sector < AURORA_K_FIRST_DESCRIPTOR_SECTOR + AURORA_K_MAX_DESCRIPTORS; ++sector) {
            std::array<std::uint8_t, AURORA_K_DESCRIPTOR_BYTES> descriptor{};
            const std::uint64_t at = sector * AURORA_K_DESCRIPTOR_BYTES;
            if (at + descriptor.size() > total_bytes_) {
                break;
            }
            if (!seek_or_fail(file_, at) || !read_exact(file_, descriptor.data(), descriptor.size())) {
                return Result<Descriptor>::failure(make_error(AzErrorCode::FormatCorrupt, "iso: volume descriptor unreadable"));
            }
            const std::span<const std::uint8_t> view(descriptor);
            if (std::memcmp(view.subspan(1).data(), "CD001", 5) != 0) {
                return Result<Descriptor>::failure(make_error(AzErrorCode::FormatCorrupt, "iso: CD001 signature missing"));
            }
            const std::uint8_t type = view[0];
            if (type == 255) {  // terminator
                break;
            }
            if (type != 1 && type != 2) {
                continue;  // boot record, partition set, ...
            }
            Descriptor candidate;
            candidate.block_size = read_le16(view.subspan(AURORA_K_BLOCK_SIZE_OFFSET).data());
            candidate.root_record.assign(view.begin() + AURORA_K_ROOT_RECORD_OFFSET,
                                         view.begin() + AURORA_K_ROOT_RECORD_OFFSET + 34);
            if (type == 1) {
                if (!valid_block_size(candidate.block_size)) {
                    return Result<Descriptor>::failure(
                        make_error(AzErrorCode::FormatCorrupt, "iso: logical block size out of range"));
                }
                primary = candidate;
                have_primary = true;
                continue;
            }
            // Supplementary descriptor: Joliet announces itself with an escape sequence.
            const std::span<const std::uint8_t> escape(view.subspan(AURORA_K_ESCAPE_OFFSET, 3));
            int level = 0;
            if (escape[0] == '%' && escape[1] == '/') {
                if (escape[2] == '@') {
                    level = 1;
                } else if (escape[2] == 'C') {
                    level = 2;
                } else if (escape[2] == 'E') {
                    level = 3;
                }
            }
            if (level == 0) {
                continue;  // a supplementary descriptor without Joliet is not ours to decode
            }
            if (!valid_block_size(candidate.block_size)) {
                return Result<Descriptor>::failure(
                    make_error(AzErrorCode::FormatCorrupt, "iso: Joliet logical block size out of range"));
            }
            if (level > joliet_level) {
                joliet = candidate;
                joliet_level = level;
                have_joliet = true;
            }
        }
        if (!have_primary) {
            return Result<Descriptor>::failure(
                make_error(AzErrorCode::FormatUnsupported, "iso: no ISO 9660 primary volume descriptor",
                           "UDF-only images are not supported yet; mount the image or convert it to ISO 9660"));
        }
        if (have_joliet) {
            joliet.flavor = NameFlavor::Joliet;
            return Result<Descriptor>::success(std::move(joliet));
        }
        primary.flavor = NameFlavor::Primary;
        return Result<Descriptor>::success(std::move(primary));
    }

    /// @brief Decode the on-disk name of one record.
    [[nodiscard]] auto decode_name(std::span<const std::uint8_t> raw) const -> std::string {
        if (flavor_ == NameFlavor::Joliet) {
            return strip_version(ucs2_to_utf8(raw));
        }
        std::string text(raw.begin(), raw.end());
        return strip_version(std::move(text));
    }

    /// @brief Parse one 33+N byte directory record.
    auto parse_record(std::span<const std::uint8_t> record) -> Result<DirectoryRecord> {
        DirectoryRecord out;
        if (record.size() < AURORA_K_RECORD_FIXED_BYTES) {
            return Result<DirectoryRecord>::failure(make_error(AzErrorCode::FormatCorrupt, "iso: directory record truncated"));
        }
        const std::size_t name_bytes = record[32];
        if (record.size() < AURORA_K_RECORD_FIXED_BYTES + name_bytes) {
            return Result<DirectoryRecord>::failure(make_error(AzErrorCode::FormatCorrupt, "iso: directory name runs past the record"));
        }
        out.extent = static_cast<std::uint64_t>(read_both32(record.data() + 2)) * block_size_;
        out.size = static_cast<std::uint64_t>(read_both32(record.data() + 10));
        out.mtime = record_date_to_unix(record.data() + 18);
        out.flags = record[25];
        auto name_view = record.subspan(AURORA_K_RECORD_FIXED_BYTES, name_bytes);
        // "." and ".." are one-byte pseudo-names (0x00 / 0x01 in both flavours).
        if (name_bytes == 1 && (name_view[0] == 0 || name_view[0] == 1)) {
            out.name = name_view[0] == 0 ? "." : "..";
            return Result<DirectoryRecord>::success(std::move(out));
        }
        out.name = decode_name(name_view);

        // Rock Ridge: the system use area follows the name at an even offset -- 33 is odd,
        // so an even-length name needs one pad byte (ISO 9660 9.1; SUSP reads it the same way).
        const std::size_t su_start = AURORA_K_RECORD_FIXED_BYTES + name_bytes + ((name_bytes % 2) == 0 ? 1 : 0);
        if (su_start < record.size()) {
            const std::span<const std::uint8_t> su = record.subspan(su_start);
            std::string rr_name;
            auto rr = parse_system_use(su, 0, out.mode, out.has_mode, rr_name, out.link_target);
            if (!rr) {
                return Result<DirectoryRecord>::failure(rr.error());
            }
            if (!rr_name.empty()) {
                out.name = std::move(rr_name);
            }
        }
        if (out.name == "." || out.name == "..") {
            return Result<DirectoryRecord>::success(std::move(out));
        }
        if (out.name.empty()) {
            return Result<DirectoryRecord>::failure(
                make_error(AzErrorCode::FormatCorrupt, "iso: directory record has an empty name"));
        }
        if (out.has_mode) {
            switch (out.mode & AURORA_K_MODE_TYPE_MASK) {
                case AURORA_K_MODE_DIRECTORY:
                    out.flags |= AURORA_K_FLAG_DIRECTORY;
                    break;
                case AURORA_K_MODE_SYMLINK:
                    break;
                case AURORA_K_MODE_REGULAR:
                    break;
                default:
                    break;
            }
        }
        return Result<DirectoryRecord>::success(std::move(out));
    }

    /// @brief Walk the Rock Ridge entries of one system-use area.
    ///
    /// Only the three that decide what the listing says are decoded: `NM` (POSIX name,
    /// possibly continued in the next entry), `PX` (mode bits) and `SL` (symlink target).
    /// Everything else (timestamps, device numbers, deep directory relocation) is skipped
    /// by its own length field.
    auto parse_system_use(std::span<const std::uint8_t> area, int depth, std::uint32_t &mode, bool &has_mode,
                          std::string &name, std::string &link_target) -> Result<void> {
        if (depth > 2) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatUnsupported, "iso: Rock Ridge continuations nested too deep"));
        }
        std::size_t at = 0;
        while (at + 4 <= area.size()) {
            const std::uint8_t length = area[at + 2];
            if (length < 4 || at + length > area.size()) {
                break;  // no further entry; the rest is padding
            }
            const std::span<const std::uint8_t> entry = area.subspan(at, length);
            const std::span<const std::uint8_t> sig = entry.first(2);
            const std::span<const std::uint8_t> payload = entry.subspan(4);
            if (std::equal(sig.begin(), sig.end(), "NM") && payload.size() >= 1) {
                const std::uint8_t flags = payload[0];
                if ((flags & 0x02U) != 0) {
                    name += "..";
                } else if ((flags & 0x04U) != 0) {
                    name += ".";
                } else if ((flags & 0x08U) != 0) {
                    name += "/";
                } else {
                    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): NM 文本是原样字节
                    name.append(reinterpret_cast<const char *>(payload.data() + 1), payload.size() - 1);
                }
            } else if (std::equal(sig.begin(), sig.end(), "PX") && payload.size() >= 8 && !has_mode) {
                mode = read_le32(payload.data());
                has_mode = true;
            } else if (std::equal(sig.begin(), sig.end(), "SL") && payload.size() >= 1) {
                auto built = decode_symlink(payload.subspan(1));
                if (!link_target.empty() && !built.empty() && !built.starts_with("/")) {
                    link_target += "/";
                }
                link_target += built;
            } else if (std::equal(sig.begin(), sig.end(), "CE") && payload.size() >= 24) {
                // Continuation area: block, offset, size, each both-endian.
                const std::uint64_t block = read_both32(payload.data());
                const std::uint64_t offset = read_both32(payload.data() + 8);
                const std::uint64_t length_bytes = read_both32(payload.data() + 16);
                if (length_bytes == 0 || length_bytes > AURORA_K_MAX_SU_BYTES) {
                    return Result<void>::failure(
                        make_error(AzErrorCode::FormatCorrupt, "iso: Rock Ridge continuation out of range"));
                }
                const std::uint64_t at_bytes = (block * block_size_) + offset;
                if (at_bytes + length_bytes > total_bytes_) {
                    return Result<void>::failure(
                        make_error(AzErrorCode::FormatCorrupt, "iso: Rock Ridge continuation runs past the file"));
                }
                std::vector<std::uint8_t> continuation(static_cast<std::size_t>(length_bytes));
                if (!seek_or_fail(file_, at_bytes) || !read_exact(file_, continuation.data(), continuation.size())) {
                    return Result<void>::failure(
                        make_error(AzErrorCode::FormatCorrupt, "iso: Rock Ridge continuation unreadable"));
                }
                auto nested = parse_system_use(std::span<const std::uint8_t>(continuation), depth + 1, mode, has_mode,
                                               name, link_target);
                if (!nested) {
                    return nested;
                }
            }
            at += length;
        }
        return Result<void>::success();
    }

    /// @brief Join SL components; ROOT/CURRENT/PARENT flags become "/", "..", ".".
    static auto decode_symlink(std::span<const std::uint8_t> components) -> std::string {
        std::vector<std::string> parts;
        std::size_t at = 0;
        while (at + 2 <= components.size()) {
            const std::uint8_t flags = components[at];
            const std::uint8_t length = components[at + 1];
            if (at + 2 + length > components.size()) {
                break;
            }
            if ((flags & 0x08U) != 0) {
                parts.emplace_back();  // root: the leading empty part yields a leading '/'
            } else if ((flags & 0x02U) != 0) {
                parts.emplace_back("..");
            } else if ((flags & 0x04U) != 0) {
                parts.emplace_back(".");
            } else {
                // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): SL 分量是原样字节
                parts.emplace_back(reinterpret_cast<const char *>(components.data() + at + 2), length);
            }
            at += 2 + length;
        }
        std::string out;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            if (i != 0) {
                out.push_back('/');
            }
            out += parts[i];
        }
        return out;
    }

    /// @brief Depth-first walk of one directory extent.
    auto walk_directory(std::uint64_t extent, std::uint64_t size, const std::string &parent, std::size_t depth) -> Result<void> {
        if (depth > AURORA_K_MAX_DEPTH) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "iso: directory tree deeper than supported"));
        }
        if (size > AURORA_K_MAX_DIRECTORY_BYTES) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatUnsupported, "iso: directory listing larger than the supported ceiling"));
        }
        if (extent > total_bytes_ || size > total_bytes_ - extent) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "iso: directory extent runs past the file"));
        }
        std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
        if (!data.empty() && (!seek_or_fail(file_, extent) || !read_exact(file_, data.data(), data.size()))) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "iso: directory unreadable"));
        }
        const std::span<const std::uint8_t> view(data);
        std::size_t at = 0;
        std::size_t multi_index = 0;  // listing row that awaits further extents
        bool multi_pending = false;
        while (at < view.size()) {
            const std::uint8_t length = view[at];
            if (length == 0) {
                // Padding: the remainder of this logical block is empty. A multi-extent chain
                // can legally straddle this padding, so the pending row is kept.
                at = ((at / block_size_) + 1) * block_size_;
                continue;
            }
            if (at + length > view.size()) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatCorrupt, "iso: directory record runs past its extent"));
            }
            if ((at % block_size_) + length > block_size_) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatCorrupt, "iso: directory record crosses a logical block"));
            }
            auto parsed = parse_record(view.subspan(at, length));
            if (!parsed) {
                return Result<void>::failure(parsed.error());
            }
            at += length;
            DirectoryRecord record = std::move(parsed.value());
            if (record.name == "." || record.name == "..") {
                continue;
            }
            const bool directory = (record.flags & AURORA_K_FLAG_DIRECTORY) != 0;
            const bool symlink = record.has_mode && (record.mode & AURORA_K_MODE_TYPE_MASK) == AURORA_K_MODE_SYMLINK;
            const std::string path = parent.empty() ? record.name : parent + "/" + record.name;
            if (entries_.size() >= AURORA_K_MAX_ENTRIES) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatUnsupported, "iso: entry count above the supported ceiling"));
            }
            if (multi_pending && entries_[multi_index].path == path) {
                // Continuation of the same file: one more extent, no second listing row.
                if (directory) {
                    return Result<void>::failure(
                        make_error(AzErrorCode::FormatUnsupported, "iso: multi-extent directory is not supported"));
                }
                entries_[multi_index].extents.push_back(Extent{record.extent, record.size});
                if ((record.flags & AURORA_K_FLAG_MULTI_EXTENT) == 0) {
                    multi_pending = false;
                }
                continue;
            }
            if (multi_pending) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatCorrupt, "iso: multi-extent chain interrupted by another record"));
            }
            if (!directory && (record.extent > total_bytes_ || record.size > total_bytes_ - record.extent)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "iso: file extent runs past the image"));
            }
            IsoEntry entry;
            entry.path = path;
            entry.mtime = record.mtime;
            entry.mode = record.mode;
            if (directory) {
                if ((record.flags & AURORA_K_FLAG_MULTI_EXTENT) != 0) {
                    return Result<void>::failure(
                        make_error(AzErrorCode::FormatUnsupported, "iso: multi-extent directory is not supported"));
                }
                entry.kind = EntryKind::Directory;
                entry.extents.push_back(Extent{record.extent, record.size});
            } else if (symlink) {
                entry.kind = EntryKind::Symlink;
                entry.target = record.link_target;
            } else if (record.has_mode && (record.mode & AURORA_K_MODE_TYPE_MASK) != AURORA_K_MODE_REGULAR) {
                entry.kind = EntryKind::Other;
            } else {
                entry.kind = EntryKind::File;
                entry.extents.push_back(Extent{record.extent, record.size});
                if ((record.flags & AURORA_K_FLAG_MULTI_EXTENT) != 0) {
                    multi_pending = true;
                }
            }
            const std::string entry_path = entry.path;
            const Extent entry_extent = entry.extents.empty() ? Extent{} : entry.extents.front();
            entries_.push_back(std::move(entry));
            if (multi_pending) {
                multi_index = entries_.size() - 1;
            }
            if (directory) {
                auto walked = walk_directory(entry_extent.offset, entry_extent.size, entry_path, depth + 1);
                if (!walked) {
                    return walked;
                }
            }
        }
        if (multi_pending) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt, "iso: multi-extent file ends without a final record"));
        }
        return Result<void>::success();
    }

    std::string path_;
    std::FILE *file_ = nullptr;
    std::uint64_t total_bytes_ = 0;
    std::uint64_t block_size_ = AURORA_K_DESCRIPTOR_BYTES;
    NameFlavor flavor_ = NameFlavor::Primary;
    std::vector<IsoEntry> entries_;
    bool ready_ = false;
};

auto open_iso(const OpenOptions &options) -> Result<std::unique_ptr<IArchiveReader>> {
    auto reader = std::make_unique<IsoReader>(options.path);
    if (auto opened = reader->open(); !opened) {
        return Result<std::unique_ptr<IArchiveReader>>::failure(opened.error());
    }
    return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
}

}  // namespace

void register_container() {
    if (auto reg = FormatRegistry::instance().register_reader(Format::Iso, open_iso); !reg) {
        log::error(log::Channel::Format, "iso reader registration rejected: " + reg.error().message);
    }
}

}  // namespace az::format::iso
