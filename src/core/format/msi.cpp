/// @file src/core/format/msi.cpp
/// @brief MSI reader: a read-only Compound File Binary wrapper (TASK.md T1.6, FR-FMT-05).
///
/// An `.msi` is a CFB (OLE2) compound file whose directory tree is the listing: storages
/// become directories, streams become files, and stream bytes are handed out untransformed
/// -- CFB stores everything uncompressed, so the sink is a chain walk over FAT sectors (or
/// mini-FAT sectors for streams below the 4096-byte cutoff). This matches what 7-Zip
/// presents for an MSI: the raw table streams, with the SQL view layer left to the caller.
///
/// Kept honest: the CFB signature alone is ambiguous (any .doc/.xls shares it), so `probe()`
/// routes by extension and this reader re-verifies the header; v3 (512-byte sectors) and
/// v4 (4096-byte sectors) are both parsed, and a damaged FAT/DIFAT chain or a cyclic
/// directory tree is refused as `format-unsupported`'s corrupt sibling rather than partially
/// listed.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "az/format/registry.h"
#include "az/io/path.h"
#include "az/logger.h"

namespace az::format::msi {
namespace {

constexpr std::uint32_t kEndOfChain = 0xFFFFFFFEU;
constexpr std::uint32_t kFreeSect = 0xFFFFFFFFU;
constexpr std::uint32_t kFatSect = 0xFFFFFFFDU;
constexpr std::uint32_t kReservedLow = 0xFFFFFFFAU;  // DIFAT and below are special
constexpr std::size_t kHeaderSize = 512;
constexpr std::size_t kDirEntrySize = 128;
constexpr std::uint64_t kMiniStreamCutoff = 4096;
constexpr std::size_t kMaxTreeDepth = 1024;  // cyclic trees are refused, not recursed into

auto le16(const std::uint8_t *p) -> std::uint16_t {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}

auto le32(const std::uint8_t *p) -> std::uint32_t {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

auto le64(const std::uint8_t *p) -> std::uint64_t {
    return static_cast<std::uint64_t>(le32(p)) | (static_cast<std::uint64_t>(le32(p + 4)) << 32);
}

int seek_to(std::FILE *file, std::uint64_t pos) {
#ifdef _WIN32
    return _fseeki64(file, static_cast<std::int64_t>(pos), SEEK_SET);
#else
    return fseeko(file, static_cast<off_t>(pos), SEEK_SET);
#endif
}

auto seek_end(std::FILE *file) -> bool {
#ifdef _WIN32
    return _fseeki64(file, 0, SEEK_END) == 0;
#else
    return fseeko(file, 0, SEEK_END) == 0;
#endif
}

auto file_size(std::FILE *file) -> std::uint64_t {
#ifdef _WIN32
    return static_cast<std::uint64_t>(_ftelli64(file));
#else
    return static_cast<std::uint64_t>(ftello(file));
#endif
}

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

auto read_at(std::FILE *file, std::uint64_t pos, void *out, std::size_t bytes) -> bool {
    if (seek_to(file, pos) != 0) {
        return false;
    }
    return std::fread(out, 1, bytes, file) == bytes;
}

/// @brief UTF-16LE directory name to UTF-8 (self-contained, same policy as iso.cpp).
auto utf16le_to_utf8(const std::uint8_t *data, std::size_t units) -> std::string {
    std::string out;
    out.reserve(units);
    const auto append = [&out](std::uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    };
    for (std::size_t i = 0; i < units; ++i) {
        const std::uint32_t unit = le16(data + i * 2);
        if (unit >= 0xD800 && unit <= 0xDBFF && i + 1 < units) {
            const std::uint32_t low = le16(data + (i + 1) * 2);
            if (low >= 0xDC00 && low <= 0xDFFF) {
                append(0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00));
                ++i;
                continue;
            }
        }
        append(unit);
    }
    return out;
}

/// @brief One parsed directory entry (128 bytes on disk).
struct DirEntry {
    std::string name;
    int type = 0;  // 1 storage, 2 stream, 5 root; 0 = unused slot
    std::uint32_t left = kEndOfChain;
    std::uint32_t right = kEndOfChain;
    std::uint32_t child = kEndOfChain;
    std::uint32_t start = kEndOfChain;
    std::uint64_t size = 0;
    std::uint64_t mtime = 0;  // Unix seconds, 0 when the entry carries no timestamp
};

/// @brief File-time (1601-01-01 UTC, 100 ns units) to Unix seconds.
auto filetime_to_unix(std::uint64_t value) -> std::uint64_t {
    if (value == 0) {
        return 0;  // no timestamp, not "the epoch"
    }
    constexpr std::uint64_t kTicksPerSecond = 10'000'000;
    constexpr std::uint64_t kEpochDelta = 11'644'473'600;  // 1601 -> 1970
    const std::uint64_t seconds = value / kTicksPerSecond;
    return seconds >= kEpochDelta ? seconds - kEpochDelta : 0;
}

class CfbError final {
  public:
    explicit CfbError(std::string message) : message_(std::move(message)) {}
    [[nodiscard]] auto message() const -> const std::string & { return message_; }

  private:
    std::string message_;
};

/// @brief Parsed container: FAT, mini FAT, directory tree, mini stream bytes.
class CfbFile {
  public:
    std::vector<DirEntry> entries;  // index == directory ID

    /// @brief Parse the whole structure up front; throws CfbError on damage.
    void parse(std::FILE *file) {
        file_ = file;
        if (!seek_end(file_)) {
            throw CfbError("msi: cannot size the file");
        }
        total_bytes_ = file_size(file_);
        if (total_bytes_ < kHeaderSize) {
            throw CfbError("msi: file shorter than the CFB header");
        }
        std::array<std::uint8_t, kHeaderSize> header{};
        if (!read_at(file_, 0, header.data(), header.size())) {
            throw CfbError("msi: cannot read the CFB header");
        }
        constexpr std::array<std::uint8_t, 8> kSignature = {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
        if (std::memcmp(header.data(), kSignature.data(), kSignature.size()) != 0) {
            throw CfbError("msi: missing the CFB signature");
        }
        if (le16(&header[0x1C]) != 0xFFFE) {
            throw CfbError("msi: byte order marker is not 0xFFFE");
        }
        const std::uint16_t sector_shift = le16(&header[0x1E]);
        const std::uint16_t mini_shift = le16(&header[0x20]);
        if ((sector_shift != 9 && sector_shift != 12) || mini_shift != 6) {
            throw CfbError("msi: unsupported sector shifts");
        }
        sector_size_ = std::size_t{1} << sector_shift;
        mini_size_ = std::size_t{1} << mini_shift;

        const std::uint32_t fat_count = le32(&header[0x2C]);
        const std::uint32_t dir_start = le32(&header[0x30]);
        const std::uint32_t minifat_start = le32(&header[0x3C]);
        const std::uint32_t minifat_count = le32(&header[0x40]);
        const std::uint32_t difat_start = le32(&header[0x44]);
        const std::uint32_t difat_count = le32(&header[0x48]);

        // ---- DIFAT: header keeps the first 109 sector numbers, the chain the rest.
        std::vector<std::uint32_t> fat_sectors;
        fat_sectors.reserve(fat_count);
        for (std::size_t i = 0; i < 109; ++i) {
            const std::uint32_t sect = le32(&header[0x4C + i * 4]);
            if (sect < kReservedLow) {
                fat_sectors.push_back(sect);
            }
        }
        std::uint32_t difat_cursor = difat_start;
        std::uint32_t difat_seen = 0;
        std::unordered_set<std::uint32_t> difat_visited;
        while (difat_cursor < kReservedLow) {
            if (!difat_visited.insert(difat_cursor).second) {
                throw CfbError("msi: cyclic DIFAT chain");
            }
            const std::uint64_t pos = sector_pos(difat_cursor);
            std::vector<std::uint8_t> sect(sector_size_);
            if (!read_at(file_, pos, sect.data(), sect.size())) {
                throw CfbError("msi: DIFAT sector out of range");
            }
            const std::size_t per_sector = sector_size_ / 4 - 1;  // last entry = next DIFAT
            for (std::size_t i = 0; i < per_sector && fat_sectors.size() < fat_count; ++i) {
                const std::uint32_t sect_id = le32(sect.data() + i * 4);
                if (sect_id < kReservedLow) {
                    fat_sectors.push_back(sect_id);
                }
            }
            ++difat_seen;
            if (difat_seen > difat_count && difat_count != 0) {
                throw CfbError("msi: DIFAT chain longer than declared");
            }
            difat_cursor = le32(sect.data() + per_sector * 4);
        }
        if (fat_sectors.size() != fat_count) {
            throw CfbError("msi: FAT sector count does not match the header");
        }

        // ---- FAT: concatenate every FAT sector's entries.
        for (const std::uint32_t sect : fat_sectors) {
            std::vector<std::uint8_t> sect_bytes(sector_size_);
            if (!read_at(file_, sector_pos(sect), sect_bytes.data(), sect_bytes.size())) {
                throw CfbError("msi: FAT sector out of range");
            }
            for (std::size_t i = 0; i < sector_size_; i += 4) {
                fat_.push_back(le32(sect_bytes.data() + i));
            }
        }

        // ---- Directory chain.
        const std::vector<std::uint8_t> dir_bytes = read_chain(dir_start, "directory");
        if (dir_bytes.empty() || dir_bytes.size() % kDirEntrySize != 0) {
            throw CfbError("msi: directory stream is not a whole number of entries");
        }
        entries.resize(dir_bytes.size() / kDirEntrySize);
        for (std::size_t i = 0; i < entries.size(); ++i) {
            parse_dir_entry(dir_bytes.data() + i * kDirEntrySize, entries[i]);
        }
        if (entries.empty() || entries[0].type != 5) {
            throw CfbError("msi: root entry missing");
        }

        // ---- Mini FAT and the mini stream (root entry's ordinary chain).
        const std::vector<std::uint8_t> minifat_bytes = read_chain(minifat_start, "mini FAT");
        for (std::size_t i = 0; i + 4 <= minifat_bytes.size(); i += 4) {
            minifat_.push_back(le32(minifat_bytes.data() + i));
        }
        mini_stream_ = read_chain(entries[0].start, "mini stream");
        if (entries[0].size > mini_stream_.size()) {
            throw CfbError("msi: mini stream shorter than the root entry declares");
        }
        mini_stream_.resize(static_cast<std::size_t>(entries[0].size));
    }

    /// @brief Sector bytes of a stream chain, size-clamped to the entry declaration.
    [[nodiscard]] auto read_stream(const DirEntry &entry) const -> std::vector<std::uint8_t> {
        if (entry.size < kMiniStreamCutoff) {
            // Mini chain: walk mini FAT inside the cached mini stream.
            std::vector<std::uint8_t> out;
            out.reserve(static_cast<std::size_t>(entry.size));
            std::uint32_t cursor = entry.start;
            std::unordered_set<std::uint32_t> visited;
            while (cursor < kReservedLow) {
                if (!visited.insert(cursor).second) {
                    throw CfbError("msi: cyclic mini-FAT chain");
                }
                if (cursor >= minifat_.size()) {
                    throw CfbError("msi: mini-FAT entry out of range");
                }
                const std::size_t off = static_cast<std::size_t>(cursor) * mini_size_;
                if (off + mini_size_ > mini_stream_.size()) {
                    throw CfbError("msi: mini sector runs past the mini stream");
                }
                const std::size_t want = static_cast<std::size_t>(
                    std::min<std::uint64_t>(mini_size_, entry.size - out.size()));
                out.insert(out.end(), mini_stream_.begin() + static_cast<std::ptrdiff_t>(off),
                           mini_stream_.begin() + static_cast<std::ptrdiff_t>(off + want));
                if (out.size() >= entry.size) {
                    break;
                }
                cursor = minifat_[cursor];
            }
            if (out.size() != entry.size) {
                throw CfbError("msi: mini stream shorter than the entry declares");
            }
            return out;
        }
        return read_chain(entry.start, "stream");
    }

    [[nodiscard]] auto chain_sectors(std::uint32_t start) const -> std::vector<std::uint64_t> {
        std::vector<std::uint64_t> out;
        std::uint32_t cursor = start;
        std::unordered_set<std::uint32_t> visited;
        while (cursor < kReservedLow) {
            if (!visited.insert(cursor).second) {
                throw CfbError("msi: cyclic sector chain");
            }
            if (cursor >= fat_.size()) {
                throw CfbError("msi: FAT entry out of range");
            }
            out.push_back(cursor);
            cursor = fat_[cursor];
        }
        return out;
    }

    /// @brief Sector size (512 for CFB v3, 4096 for v4).
    [[nodiscard]] auto sector_size() const noexcept -> std::size_t { return sector_size_; }

  private:
    [[nodiscard]] auto sector_pos(std::uint32_t sect) const -> std::uint64_t {
        const std::uint64_t pos = (static_cast<std::uint64_t>(sect) + 1) * sector_size_;
        if (pos + sector_size_ > total_bytes_ && pos > total_bytes_) {
            throw CfbError("msi: sector past end of file");
        }
        return pos;
    }

    /// @brief Walk a FAT chain and concatenate its sector bytes, clamped to `limit`.
    [[nodiscard]] auto read_chain(std::uint32_t start, const char *what) const -> std::vector<std::uint8_t> {
        std::vector<std::uint8_t> out;
        if (start >= kReservedLow) {
            return out;  // empty chain (no mini FAT is legal)
        }
        for (const std::uint64_t sect : chain_sectors(start)) {
            const std::uint64_t pos = sector_pos(sect);
            const std::size_t base = out.size();
            out.resize(base + sector_size_);
            if (!read_at(file_, pos, out.data() + base, sector_size_)) {
                throw CfbError(std::string("msi: ") + what + " sector out of range");
            }
        }
        return out;
    }

    void parse_dir_entry(const std::uint8_t *raw, DirEntry &entry) const {
        const std::uint16_t name_bytes = le16(raw + 0x40);
        const std::uint8_t type = raw[0x42];
        entry.type = type;
        entry.left = le32(raw + 0x44);
        entry.right = le32(raw + 0x48);
        entry.child = le32(raw + 0x4C);
        entry.start = le32(raw + 0x74);
        entry.size = le64(raw + 0x78);
        entry.mtime = filetime_to_unix(le64(raw + 0x6C));
        if (type == 0) {
            return;  // unused slot: the tree walk never reaches it
        }
        if (name_bytes < 2 || name_bytes > 64 || (name_bytes % 2) != 0) {
            throw CfbError("msi: directory entry name length invalid");
        }
        entry.name = utf16le_to_utf8(raw, (name_bytes - 2) / 2);
        // CFB forbids '/' and '\\' inside a name; refuse instead of mangling.
        if (entry.name.find('/') != std::string::npos) {
            throw CfbError("msi: directory entry name contains a separator");
        }
    }

    std::FILE *file_ = nullptr;
    std::uint64_t total_bytes_ = 0;
    std::size_t sector_size_ = 512;
    std::size_t mini_size_ = 64;
    std::vector<std::uint32_t> fat_;
    std::vector<std::uint32_t> minifat_;
    std::vector<std::uint8_t> mini_stream_;
};

/// @brief Stored bytes of one stream: plain sector chain, re-seeked per segment.
class ChainSink final : public DecompressSink {
  public:
    ChainSink(std::FILE *file, std::size_t sector_size, const std::vector<std::uint64_t> &sectors,
              std::uint64_t size)
        : file_(file), sector_size_(sector_size), sectors_(sectors), size_(size) {}

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        got = 0;
        while (got < want && done_ < size_) {
            if (seg_pos_ >= sectors_.size() * sector_size_) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "msi: stream runs past its chain"));
            }
            const std::size_t sector_index = static_cast<std::size_t>(seg_pos_ / sector_size_);
            const std::size_t in_sector = static_cast<std::size_t>(seg_pos_ % sector_size_);
            const std::uint64_t file_pos = (sectors_[sector_index] + 1) * sector_size_ + in_sector;
            const std::size_t in_sector_left = sector_size_ - in_sector;
            const std::uint64_t stream_left = size_ - done_;
            std::size_t chunk = want - got;
            chunk = std::min<std::size_t>(chunk, in_sector_left);
            chunk = static_cast<std::size_t>(std::min<std::uint64_t>(chunk, stream_left));
            if (seek_to(file_, file_pos) != 0 ||
                std::fread(out + got, 1, chunk, file_) != chunk) {
                return Result<void>::failure(make_error(
                    AzErrorCode::FormatCorrupt,
                    "msi: stream sector read failed at file offset " + std::to_string(file_pos)));
            }
            got += chunk;
            done_ += chunk;
            seg_pos_ += chunk;
        }
        return Result<void>::success();
    }

    auto finish() -> Result<void> override {
        if (done_ != size_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "msi: stream shorter than declared"));
        }
        return Result<void>::success();
    }

    [[nodiscard]] auto bytes_done() const noexcept -> std::uint64_t override { return done_; }

  private:
    std::FILE *file_;
    std::size_t sector_size_;
    std::vector<std::uint64_t> sectors_;
    std::uint64_t size_;
    std::uint64_t done_ = 0;
    std::uint64_t seg_pos_ = 0;
};

/// @brief Mini-stream bytes of one small stream, served from the cached mini stream.
class MiniSink final : public DecompressSink {
  public:
    MiniSink(std::vector<std::uint8_t> bytes) : bytes_(std::move(bytes)) {}

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        const std::uint64_t left = bytes_.size() - done_;
        got = static_cast<std::size_t>(want < left ? want : left);
        std::memcpy(out, bytes_.data() + done_, got);
        done_ += got;
        return Result<void>::success();
    }

    auto finish() -> Result<void> override { return Result<void>::success(); }

    [[nodiscard]] auto bytes_done() const noexcept -> std::uint64_t override { return done_; }

  private:
    std::vector<std::uint8_t> bytes_;
    std::uint64_t done_ = 0;
};

class MsiReader final : public IArchiveReader {
  public:
    explicit MsiReader(std::string path) : path_(std::move(path)) {}

    ~MsiReader() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    MsiReader(const MsiReader &) = delete;
    auto operator=(const MsiReader &) -> MsiReader & = delete;
    MsiReader(MsiReader &&) = delete;
    auto operator=(MsiReader &&) -> MsiReader & = delete;

    auto open() -> Result<void> {
        file_ = open_read_only(path_);
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "cannot open archive: " + path_, "check the path and read permission"));
        }
        try {
            cfb_.parse(file_);
        } catch (const CfbError &err) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, err.message()));
        }
        walk_tree(cfb_.entries[0].child, "");
        log::debug(log::Channel::Format, "msi opened streams=" + std::to_string(streams_.size()), 0);
        ready_ = true;
        return Result<void>::success();
    }

    auto list() -> Result<std::vector<EntryInfo>> override {
        if (!ready_) {
            return Result<std::vector<EntryInfo>>::failure(make_error(AzErrorCode::FormatCorrupt, "msi: archive not opened"));
        }
        std::vector<EntryInfo> out;
        out.reserve(streams_.size());
        for (const DirEntry &entry : streams_) {
            EntryInfo info;
            info.path = entry.name;
            info.name_utf8 = true;
            info.kind = entry.type == 1 ? EntryKind::Directory : EntryKind::File;
            info.size = entry.type == 1 ? 0 : static_cast<std::int64_t>(entry.size);
            info.packed_size = info.size;
            info.mtime = entry.mtime;
            out.push_back(std::move(info));
        }
        return Result<std::vector<EntryInfo>>::success(std::move(out));
    }

    auto open_entry(std::size_t idx, const PasswordRef &password) -> Result<std::unique_ptr<DecompressSink>> override {
        static_cast<void>(password);  // CFB carries no payload encryption
        if (!ready_) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "msi: archive not opened"));
        }
        if (idx >= streams_.size()) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "msi: entry index out of range"));
        }
        const DirEntry &entry = streams_[idx];
        if (entry.type != 2) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatUnsupported, "msi: storage carries no payload",
                           "directories are created from the listing, not decoded"));
        }
        if (entry.size == 0) {
            return Result<std::unique_ptr<DecompressSink>>::success(std::make_unique<MiniSink>(std::vector<std::uint8_t>{}));
        }
        try {
            if (entry.size < kMiniStreamCutoff) {
                return Result<std::unique_ptr<DecompressSink>>::success(
                    std::make_unique<MiniSink>(cfb_.read_stream(entry)));
            }
            const std::vector<std::uint64_t> sectors = cfb_.chain_sectors(entry.start);
            return Result<std::unique_ptr<DecompressSink>>::success(
                std::make_unique<ChainSink>(file_, cfb_.sector_size(), sectors, entry.size));
        } catch (const CfbError &err) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatCorrupt, err.message()));
        }
    }

    [[nodiscard]] auto meta() const -> Result<ArchiveMeta> override {
        if (!ready_) {
            return Result<ArchiveMeta>::failure(make_error(AzErrorCode::FormatCorrupt, "msi: archive not opened"));
        }
        ArchiveMeta meta;
        meta.format = Format::Msi;
        meta.entry_count = streams_.size();
        std::uint64_t total = 0;
        for (const DirEntry &entry : streams_) {
            if (entry.type == 2) {
                total += entry.size;
            }
        }
        meta.total_size = static_cast<std::int64_t>(total);
        meta.packed_size = meta.total_size;
        return Result<ArchiveMeta>::success(meta);
    }

  private:
    /// @brief Depth-first walk of the red-black tree; `prefix` is the storage path.
    void walk_tree(std::uint32_t id, const std::string &prefix) {
        if (id >= kReservedLow) {
            return;
        }
        if (id >= cfb_.entries.size()) {
            throw CfbError("msi: directory entry id out of range");
        }
        if (!visited_.insert(id).second) {
            throw CfbError("msi: cyclic directory tree");
        }
        if (++depth_ > kMaxTreeDepth) {
            throw CfbError("msi: directory tree too deep");
        }
        const DirEntry &entry = cfb_.entries[id];
        if (entry.type == 1 || entry.type == 2 || entry.type == 5) {
            std::string full = prefix.empty() ? entry.name : prefix + "/" + entry.name;
            DirEntry copy = entry;
            copy.name = full;
            if (entry.type == 2) {
                streams_.push_back(std::move(copy));
            } else if (entry.type == 1) {
                walk_tree(entry.child, full);
            } else {
                walk_tree(entry.child, "");  // root: children live at top level
            }
        }
        walk_tree(entry.left, prefix);
        walk_tree(entry.right, prefix);
        --depth_;
    }

    std::string path_;
    std::FILE *file_ = nullptr;
    CfbFile cfb_;
    std::vector<DirEntry> streams_;  // listing order: pre-order over the directory tree
    std::unordered_set<std::uint32_t> visited_;
    std::size_t depth_ = 0;
    bool ready_ = false;
};

auto open_msi(const OpenOptions &options) -> Result<std::unique_ptr<IArchiveReader>> {
    auto reader = std::make_unique<MsiReader>(options.path);
    if (auto opened = reader->open(); !opened) {
        return Result<std::unique_ptr<IArchiveReader>>::failure(opened.error());
    }
    return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
}

}  // namespace

void register_container() {
    if (auto reg = FormatRegistry::instance().register_reader(Format::Msi, open_msi); !reg) {
        log::error(log::Channel::Format, "msi reader registration rejected: " + reg.error().message);
    }
}

}  // namespace az::format::msi
