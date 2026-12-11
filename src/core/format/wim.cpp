/// @file src/core/format/wim.cpp
/// @brief Windows Imaging Format reader (TASK.md T1.6, FR-FMT-05).
///
/// The container structure is product code: the 208-byte WIM header, the blob table, the
/// metadata resource of each image (security data plus the dentry tree) and the chunk
/// table that fronts a compressed resource are all parsed here. Only the payload bytes go
/// through a decoder: XPRESS chunks (src/core/format/xpress_decoder) or nothing at all.
///
/// What this reader supports, and what it refuses honestly:
///  - standalone WIMs (`part 1/1`); split sets are refused with the part number named;
///  - uncompressed resources and XPRESS-compressed ones, at whatever chunk size the header
///    declares (32 KiB is what WIMGAPI writes);
///  - every image in the file: a single-image WIM lists its tree flat, a multi-image WIM
///    prefixes each tree with the 1-based image index (the layout 7-Zip shows), because a
///    bare merge of two images would collide on every shared path;
///  - LZX, LZMS, solid resources and pipable (WLPWM) files are refused with a specific
///    hint instead of guessed at.
///
/// Blob payloads are single-instanced by SHA-1, so a member names the blob it points at and
/// every stream verifies its own digest while it is read (when the build links the SHA-1
/// core); a truncated or damaged resource therefore fails as `FormatCorrupt` rather than
/// handing out wrong bytes. Named data streams and reparse-point fixups are not modelled: a
/// reparse point is listed as a file whose bytes are the reparse buffer, and a named stream
/// is not a separate member.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "az/crypto/cipher.h"
#include "az/format/registry.h"
#include "az/io/path.h"
#include "az/logger.h"

#include "xpress_decoder.h"

namespace az::format::wim {
namespace {

constexpr std::size_t K_HEADER_BYTES = 208;
constexpr std::size_t K_RESHDR_BYTES = 24;
constexpr std::size_t K_BLOB_ENTRY_BYTES = 50;   ///< resource header + part + refcount + SHA-1
constexpr std::size_t K_DENTRY_BYTES = 102;
constexpr std::size_t K_SHA1_BYTES = 20;

constexpr std::uint32_t K_HDR_COMPRESSION = 0x00000002;
constexpr std::uint32_t K_HDR_SPANNED = 0x00000008;
constexpr std::uint32_t K_HDR_COMPRESS_XPRESS = 0x00020000;
constexpr std::uint32_t K_HDR_COMPRESS_LZX = 0x00040000;
constexpr std::uint32_t K_HDR_COMPRESS_LZMS = 0x00080000;
constexpr std::uint32_t K_HDR_COMPRESS_XPRESS2 = 0x00200000;

constexpr std::uint8_t K_RESHDR_METADATA = 0x02;
constexpr std::uint8_t K_RESHDR_COMPRESSED = 0x04;
constexpr std::uint8_t K_RESHDR_SOLID = 0x10;

constexpr std::uint32_t K_ATTR_DIRECTORY = 0x00000010;

constexpr std::array<std::uint8_t, 8> K_MAGIC = {'M', 'S', 'W', 'I', 'M', 0, 0, 0};
constexpr std::array<std::uint8_t, 8> K_MAGIC_PIPABLE = {'W', 'L', 'P', 'W', 'M', 0, 0, 0};

std::uint16_t read_u16(const std::uint8_t *p) { return static_cast<std::uint16_t>(p[0] | (p[1] << 8)); }

std::uint32_t read_u32(const std::uint8_t *p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t read_u64(const std::uint8_t *p) {
    std::uint64_t value = 0;
    for (int i = 7; i >= 0; --i) {
        value = (value << 8) | p[i];
    }
    return value;
}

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

auto tell(std::FILE *file) -> std::uint64_t {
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

/// @brief One on-disk resource header: 7-byte size, 1-byte flags, offset, plain size.
struct ResHdr {
    std::uint64_t size = 0;   ///< stored bytes in the file
    std::uint8_t flags = 0;
    std::uint64_t offset = 0;
    std::uint64_t usize = 0;  ///< uncompressed bytes

    [[nodiscard]] auto compressed() const noexcept -> bool { return (flags & K_RESHDR_COMPRESSED) != 0; }
    [[nodiscard]] auto metadata() const noexcept -> bool { return (flags & K_RESHDR_METADATA) != 0; }
};

auto parse_reshdr(const std::uint8_t *p) -> ResHdr {
    ResHdr hdr;
    for (int i = 6; i >= 0; --i) {
        hdr.size = (hdr.size << 8) | p[i];
    }
    hdr.flags = p[7];
    hdr.offset = read_u64(p + 8);
    hdr.usize = read_u64(p + 16);
    return hdr;
}

/// @brief One blob table entry.
struct Blob {
    ResHdr hdr;
    std::uint16_t part = 1;
    std::uint32_t refcount = 0;
    std::array<std::uint8_t, K_SHA1_BYTES> sha1{};

    [[nodiscard]] auto empty_hash() const noexcept -> bool {
        return std::all_of(sha1.begin(), sha1.end(), [](std::uint8_t byte) { return byte == 0; });
    }
};

/// @brief One entry `list()` will expose.
struct Member {
    std::string path;
    EntryKind kind = EntryKind::File;
    std::int64_t size = 0;
    std::uint64_t mtime = 0;
    std::size_t blob = 0;   ///< index into the reader's blob table
    bool has_blob = false;
};

/// @brief One compressed or stored resource, decoded chunk by chunk on demand.
class Resource {
  public:
    Resource(std::FILE *file, ResHdr hdr, std::uint32_t chunk_size) : file_(file), hdr_(hdr), chunk_size_(chunk_size) {}

    [[nodiscard]] auto hdr() const noexcept -> const ResHdr & { return hdr_; }

    /// @brief Uncompressed bytes the chunk `index` carries.
    [[nodiscard]] auto chunk_bytes(std::uint32_t index) const -> std::size_t {
        const std::uint64_t start = static_cast<std::uint64_t>(index) * chunk_size_;
        const std::uint64_t left = hdr_.usize - start;
        return static_cast<std::size_t>(std::min<std::uint64_t>(chunk_size_, left));
    }

    /// @brief Number of output chunks; 1 for an empty resource.
    [[nodiscard]] auto chunk_count() const -> std::uint32_t {
        if (hdr_.usize == 0) {
            return 0;
        }
        const std::uint64_t count = (hdr_.usize + chunk_size_ - 1) / chunk_size_;
        return static_cast<std::uint32_t>(std::min<std::uint64_t>(count, 0x7FFFFFFF));
    }

    /// @brief Read the whole resource into `out` (`usize` bytes).
    auto read_all(std::vector<std::uint8_t> &out) -> Result<void> {
        out.assign(static_cast<std::size_t>(hdr_.usize), 0);
        if (!hdr_.compressed()) {
            return read_range(0, out);
        }
        std::size_t produced = 0;
        const std::uint32_t chunks = chunk_count();
        for (std::uint32_t chunk = 0; chunk < chunks; ++chunk) {
            auto decoded = decode_chunk(chunk, std::span<std::uint8_t>(out).subspan(produced));
            if (!decoded) {
                return decoded;
            }
            produced += chunk_bytes(chunk);
        }
        if (produced != out.size()) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: resource decoded shorter than declared"));
        }
        return Result<void>::success();
    }

    /// @brief Decode chunk `index` into `out`, which must hold at least `chunk_bytes(index)`.
    auto decode_chunk(std::uint32_t index, std::span<std::uint8_t> out) -> Result<void> {
        auto table = load_chunk_table();
        if (!table) {
            return table;
        }
        const std::size_t usize = chunk_bytes(index);
        if (out.size() < usize) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: chunk destination is too small"));
        }
        const std::uint64_t start = table_[index];
        const std::uint64_t end = (index + 1 < chunk_count()) ? table_[index + 1] : hdr_.size - table_bytes();
        if (end < start || end > hdr_.size - table_bytes()) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: chunk offsets are not monotonic"));
        }
        const auto csize = static_cast<std::size_t>(end - start);
        compressed_.resize(csize);
        if (csize != 0) {
            auto read = read_range(table_bytes() + start, std::span<std::uint8_t>(compressed_.data(), csize));
            if (!read) {
                return read;
            }
        }
        if (csize == usize) {
            std::memcpy(out.data(), compressed_.data(), usize);  // stored uncompressed inside the resource
            return Result<void>::success();
        }
        return xpress::decompress(std::span<const std::uint8_t>(compressed_.data(), csize),
                                  std::span<std::uint8_t>(out.data(), usize));
    }

    /// @brief Read stored bytes of this resource; `offset` counts from the resource start.
    auto read_range(std::uint64_t offset, std::span<std::uint8_t> out) -> Result<void> {
        if (offset > hdr_.size || out.size() > hdr_.size - offset) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: resource read is outside the file"));
        }
        if (out.empty()) {
            return Result<void>::success();
        }
        if (seek_to(file_, hdr_.offset + offset) != 0 || !read_exact(file_, out.data(), out.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: resource unreadable"));
        }
        return Result<void>::success();
    }

    /// @brief Chunk size this resource decodes with.
    [[nodiscard]] auto chunk_size() const noexcept -> std::uint32_t { return chunk_size_; }

  private:
    /// @brief Table entry width: 32-bit below 4 GiB, 64-bit above.
    [[nodiscard]] auto entry_bytes() const noexcept -> std::size_t {
        return hdr_.usize < (std::uint64_t{1} << 32) ? 4 : 8;
    }

    [[nodiscard]] auto table_bytes() const -> std::uint64_t {
        const std::uint32_t chunks = chunk_count();
        if (chunks < 2) {
            return 0;
        }
        return static_cast<std::uint64_t>(chunks - 1) * entry_bytes();
    }

    auto load_chunk_table() -> Result<void> {
        if (table_loaded_) {
            return Result<void>::success();
        }
        table_loaded_ = true;
        if (!hdr_.compressed() || hdr_.usize == 0) {
            return Result<void>::success();
        }
        const std::uint32_t chunks = chunk_count();
        const std::uint64_t bytes = table_bytes();
        if (bytes > hdr_.size) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt, "wim: chunk table is larger than its resource"));
        }
        std::vector<std::uint8_t> raw(static_cast<std::size_t>(bytes), 0);
        auto read = read_range(0, std::span<std::uint8_t>(raw.data(), raw.size()));
        if (!read) {
            return read;
        }
        table_.assign(chunks, 0);
        for (std::uint32_t i = 1; i < chunks; ++i) {
            const std::size_t at = static_cast<std::size_t>(i - 1) * entry_bytes();
            const std::uint64_t value = entry_bytes() == 4 ? read_u32(raw.data() + at) : read_u64(raw.data() + at);
            if (value < table_[i - 1] || value > hdr_.size - bytes) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatCorrupt, "wim: chunk table offsets are not monotonic"));
            }
            table_[i] = value;
        }
        return Result<void>::success();
    }

    std::FILE *file_;
    ResHdr hdr_;
    std::uint32_t chunk_size_;
    bool table_loaded_ = false;
    std::vector<std::uint64_t> table_;   ///< per-chunk start, relative to the end of the table
    std::vector<std::uint8_t> compressed_;  ///< scratch for one chunk
};

/// @brief Sequential reader over one resource, decoding at most one chunk at a time.
class ResourceStream {
  public:
    ResourceStream(std::FILE *file, ResHdr hdr, std::uint32_t chunk_size) : res_(file, hdr, chunk_size) {}

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> {
        got = 0;
        const std::uint64_t total = res_.hdr().usize;
        if (delivered_ >= total) {
            return Result<void>::success();
        }
        if (!res_.hdr().compressed()) {
            const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(want, total - delivered_));
            auto read = res_.read_range(delivered_, std::span<std::uint8_t>(out, take));
            if (!read) {
                return read;
            }
            delivered_ += take;
            got = take;
            return Result<void>::success();
        }
        if (chunk_.size() != res_.chunk_size()) {
            chunk_.resize(res_.chunk_size());
        }
        std::size_t done = 0;
        while (done < want && delivered_ < total) {
            const auto chunk = static_cast<std::uint32_t>(delivered_ / res_.chunk_size());
            if (!have_chunk_ || current_ != chunk) {
                auto decoded = res_.decode_chunk(chunk, std::span<std::uint8_t>(chunk_.data(), chunk_.size()));
                if (!decoded) {
                    return decoded;
                }
                current_ = chunk;
                have_chunk_ = true;
            }
            const std::size_t in_chunk = static_cast<std::size_t>(delivered_ % res_.chunk_size());
            const std::size_t take = std::min(want - done, res_.chunk_bytes(chunk) - in_chunk);
            std::memcpy(out + done, chunk_.data() + in_chunk, take);
            delivered_ += take;
            done += take;
        }
        got = done;
        return Result<void>::success();
    }

    [[nodiscard]] auto size() const noexcept -> std::uint64_t { return res_.hdr().usize; }

  private:
    Resource res_;
    std::vector<std::uint8_t> chunk_;
    std::uint32_t current_ = 0;
    bool have_chunk_ = false;
    std::uint64_t delivered_ = 0;
};

/// @brief Delivers one blob, verifying its SHA-1 as it goes.
class WimSink final : public DecompressSink {
  public:
    WimSink(std::FILE *file, ResHdr hdr, std::uint32_t chunk_size, std::array<std::uint8_t, K_SHA1_BYTES> sha1)
        : stream_(file, hdr, chunk_size), sha1_(sha1) {}

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        got = 0;
        auto read = stream_.read(out, want, got);
        if (!read) {
            return read;
        }
        if (got != 0 && digest_.ready()) {
            digest_.update(out, got);
        }
        delivered_ += got;
        return Result<void>::success();
    }

    auto finish() -> Result<void> override {
        if (delivered_ != stream_.size()) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: entry shorter than declared",
                                                    "declared " + std::to_string(stream_.size()) + ", got " +
                                                        std::to_string(delivered_)));
        }
        const bool all_zero = std::all_of(sha1_.begin(), sha1_.end(), [](std::uint8_t byte) { return byte == 0; });
        if (digest_.ready() && !all_zero) {
            auto actual = digest_.finish();
            if (!actual) {
                return Result<void>::failure(actual.error());
            }
            if (actual.value() != sha1_) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt,
                                                        "wim: entry payload does not match its SHA-1",
                                                        "the resource is damaged; copy the image again"));
            }
        }
        return Result<void>::success();
    }

    [[nodiscard]] auto bytes_done() const noexcept -> std::uint64_t override { return delivered_; }

  private:
    ResourceStream stream_;
    std::array<std::uint8_t, K_SHA1_BYTES> sha1_;
    crypto::Sha1 digest_;
    std::uint64_t delivered_ = 0;
};

class WimReader final : public IArchiveReader {
  public:
    explicit WimReader(std::string path) : path_(std::move(path)) {}

    ~WimReader() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    WimReader(const WimReader &) = delete;
    auto operator=(const WimReader &) -> WimReader & = delete;
    WimReader(WimReader &&) = delete;
    auto operator=(WimReader &&) -> WimReader & = delete;

    auto open() -> Result<void> {
        file_ = open_read_only(path_);
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "cannot open archive: " + path_, "check the path and read permission"));
        }
        if (seek_end(file_) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: cannot size the file"));
        }
        total_bytes_ = tell(file_);
        if (total_bytes_ < K_HEADER_BYTES) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: file shorter than its header"));
        }
        auto header = parse_header();
        if (!header) {
            return Result<void>::failure(header.error());
        }
        auto table = read_blob_table();
        if (!table) {
            return Result<void>::failure(table.error());
        }
        auto images = read_images();
        if (!images) {
            return Result<void>::failure(images.error());
        }
        ready_ = true;
        log::debug(log::Channel::Format,
                   "wim opened images=" + std::to_string(image_count_) + " members=" + std::to_string(members_.size()) +
                       " codec=" + (compression_ == K_HDR_COMPRESS_XPRESS ? "xpress" : "stored"),
                   0);
        return Result<void>::success();
    }

    auto list() -> Result<std::vector<EntryInfo>> override {
        if (!ready_) {
            return Result<std::vector<EntryInfo>>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: archive not opened"));
        }
        std::vector<EntryInfo> out;
        out.reserve(members_.size());
        for (const Member &member : members_) {
            EntryInfo info;
            info.path = member.path;
            info.kind = member.kind;
            info.size = member.kind == EntryKind::Directory ? 0 : member.size;
            info.packed_size = -1;  // blobs are single-instanced, so a per-entry packed size is not a fact
            info.name_utf8 = true;  // dentry names are UTF-16LE, converted here
            info.mtime = member.mtime;
            out.push_back(std::move(info));
        }
        return Result<std::vector<EntryInfo>>::success(std::move(out));
    }

    auto open_entry(std::size_t idx, const PasswordRef &password) -> Result<std::unique_ptr<DecompressSink>> override {
        static_cast<void>(password);  // WIM has no content encryption
        if (!ready_) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "wim: archive not opened"));
        }
        if (idx >= members_.size()) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "wim: entry index out of range"));
        }
        const Member &member = members_[idx];
        if (member.kind == EntryKind::Directory) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "wim: directory entries carry no payload"));
        }
        if (!member.has_blob) {
            return Result<std::unique_ptr<DecompressSink>>::success(std::make_unique<EmptySink>());
        }
        const Blob &blob = blobs_[member.blob];
        if ((blob.hdr.flags & K_RESHDR_SOLID) != 0) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatUnsupported, "wim: blob lives in a solid resource",
                           "solid resources need LZMS; re-create the image with /Compress:fast"));
        }
        return Result<std::unique_ptr<DecompressSink>>::success(
            std::make_unique<WimSink>(file_, blob.hdr, chunk_size_, blob.sha1));
    }

    [[nodiscard]] auto meta() const -> Result<ArchiveMeta> override {
        if (!ready_) {
            return Result<ArchiveMeta>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: archive not opened"));
        }
        ArchiveMeta meta;
        meta.format = Format::Wim;
        meta.entry_count = members_.size();
        std::uint64_t total = 0;
        for (const Member &member : members_) {
            if (member.kind == EntryKind::File) {
                total += static_cast<std::uint64_t>(member.size);
            }
        }
        meta.total_size = static_cast<std::int64_t>(total);
        meta.packed_size = static_cast<std::int64_t>(total_bytes_);
        return Result<ArchiveMeta>::success(meta);
    }

  private:
    /// @brief Member with no payload (an empty file: its SHA-1 is all zeroes).
    class EmptySink final : public DecompressSink {
      public:
        auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
            static_cast<void>(out);
            static_cast<void>(want);
            got = 0;
            return Result<void>::success();
        }
        auto finish() -> Result<void> override { return Result<void>::success(); }
        [[nodiscard]] auto bytes_done() const noexcept -> std::uint64_t override { return 0; }
    };

    auto parse_header() -> Result<void> {
        std::array<std::uint8_t, K_HEADER_BYTES> buffer{};
        if (seek_to(file_, 0) != 0 || !read_exact(file_, buffer.data(), buffer.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: header unreadable"));
        }
        if (std::memcmp(buffer.data(), K_MAGIC_PIPABLE.data(), K_MAGIC_PIPABLE.size()) == 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "wim: pipable WIM is not supported",
                                                    "convert it with wimlib-imagex --pipable-to-normal or dism /Export-Image"));
        }
        if (std::memcmp(buffer.data(), K_MAGIC.data(), K_MAGIC.size()) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: MSWIM signature missing"));
        }
        const std::uint32_t header_bytes = read_u32(buffer.data() + 8);
        if (header_bytes != K_HEADER_BYTES) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                    "wim: header size " + std::to_string(header_bytes) + " is not 208"));
        }
        version_ = read_u32(buffer.data() + 0x0C);
        if (version_ != 0x010D00U && version_ != 0x00000E00U) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                    "wim: unsupported format version " + std::to_string(version_)));
        }
        const std::uint32_t flags = read_u32(buffer.data() + 0x10);
        chunk_size_ = read_u32(buffer.data() + 0x14);
        const std::uint16_t part = read_u16(buffer.data() + 0x28);
        const std::uint16_t total_parts = read_u16(buffer.data() + 0x2A);
        image_count_ = read_u32(buffer.data() + 0x2C);
        if ((flags & K_HDR_SPANNED) != 0 || part != 1 || total_parts != 1) {
            return Result<void>::failure(make_error(
                AzErrorCode::FormatUnsupported,
                "wim: split set, part " + std::to_string(part) + " of " + std::to_string(total_parts),
                "join the parts with wimlib-imagex join or dism /Export-Image first"));
        }
        if ((flags & K_HDR_COMPRESSION) == 0) {
            compression_ = 0;
        } else if ((flags & K_HDR_COMPRESS_XPRESS) != 0) {
            compression_ = K_HDR_COMPRESS_XPRESS;
        } else if ((flags & K_HDR_COMPRESS_LZX) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "wim: LZX-compressed WIM is not decoded yet",
                                                    "re-create the image with /Compress:fast (XPRESS) for now"));
        } else if ((flags & K_HDR_COMPRESS_LZMS) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "wim: LZMS-compressed WIM is not decoded yet",
                                                    "LZMS belongs to solid resources; /Compress:fast writes XPRESS"));
        } else if ((flags & K_HDR_COMPRESS_XPRESS2) != 0) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatUnsupported, "wim: XPRESS-Huffman variant is not decoded yet"));
        } else {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "wim: unknown compression flag"));
        }
        if (compression_ != 0 &&
            (chunk_size_ == 0 || (chunk_size_ & (chunk_size_ - 1)) != 0 || chunk_size_ > (std::uint32_t{1} << 20))) {
            return Result<void>::failure(make_error(
                AzErrorCode::FormatCorrupt, "wim: chunk size " + std::to_string(chunk_size_) + " is not a usable power of two"));
        }
        if (compression_ == 0) {
            chunk_size_ = chunk_size_ == 0 ? 32768 : chunk_size_;
        }
        blob_table_ = parse_reshdr(buffer.data() + 0x30);
        xml_ = parse_reshdr(buffer.data() + 0x48);
        boot_metadata_ = parse_reshdr(buffer.data() + 0x60);
        integrity_ = parse_reshdr(buffer.data() + 0x7C);
        if (!valid_range(blob_table_) || !valid_range(xml_)) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: blob table or XML runs past the file"));
        }
        return Result<void>::success();
    }

    [[nodiscard]] auto valid_range(const ResHdr &hdr) const noexcept -> bool {
        return hdr.offset <= total_bytes_ && hdr.size <= total_bytes_ - hdr.offset;
    }

    auto read_resource(const ResHdr &hdr, std::vector<std::uint8_t> &out) -> Result<void> {
        if (!valid_range(hdr)) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: resource runs past the end of the file"));
        }
        Resource resource(file_, hdr, chunk_size_);
        return resource.read_all(out);
    }

    auto read_blob_table() -> Result<void> {
        if (blob_table_.usize == 0 || blob_table_.usize % K_BLOB_ENTRY_BYTES != 0) {
            return Result<void>::failure(make_error(
                AzErrorCode::FormatCorrupt,
                "wim: blob table length " + std::to_string(blob_table_.usize) + " is not a multiple of 50"));
        }
        std::vector<std::uint8_t> raw;
        auto read = read_resource(blob_table_, raw);
        if (!read) {
            return read;
        }
        const std::size_t count = raw.size() / K_BLOB_ENTRY_BYTES;
        blobs_.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint8_t *p = raw.data() + i * K_BLOB_ENTRY_BYTES;
            Blob blob;
            blob.hdr = parse_reshdr(p);
            blob.part = read_u16(p + K_RESHDR_BYTES);
            blob.refcount = read_u32(p + K_RESHDR_BYTES + 2);
            std::memcpy(blob.sha1.data(), p + K_RESHDR_BYTES + 6, K_SHA1_BYTES);
            if (blob.part != 1) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatUnsupported, "wim: blob table names part " + std::to_string(blob.part)));
            }
            if (!valid_range(blob.hdr)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: blob runs past the end of the file"));
            }
            blobs_.push_back(std::move(blob));
        }
        for (std::size_t i = 0; i < blobs_.size(); ++i) {
            if (blobs_[i].empty_hash()) {
                continue;
            }
            by_hash_.try_emplace(hash_key(blobs_[i].sha1), i);
        }
        return Result<void>::success();
    }

    [[nodiscard]] static auto hash_key(const std::array<std::uint8_t, K_SHA1_BYTES> &sha1) -> std::string {
        return std::string(reinterpret_cast<const char *>(sha1.data()), sha1.size());
    }

    /// @brief Metadata resources in image order, dropping the header's own resources.
    [[nodiscard]] auto metadata_blobs() const -> std::vector<std::size_t> {
        std::vector<std::size_t> unique;
        for (std::size_t i = 0; i < blobs_.size(); ++i) {
            const Blob &blob = blobs_[i];
            if (!blob.hdr.metadata()) {
                continue;
            }
            const bool header_resource =
                (blob.hdr.offset == blob_table_.offset && blob.hdr.size == blob_table_.size) ||
                (blob.hdr.offset == xml_.offset && blob.hdr.size == xml_.size) ||
                (blob.hdr.offset == integrity_.offset && blob.hdr.size == integrity_.size);
            if (header_resource) {
                continue;
            }
            // The boot metadata repeats image 1's resource; deduplicate by where it lives.
            const bool seen = std::any_of(unique.begin(), unique.end(), [this, &blob](std::size_t other) {
                return blobs_[other].hdr.offset == blob.hdr.offset;
            });
            if (!seen) {
                unique.push_back(i);
            }
        }
        return unique;
    }

    auto read_images() -> Result<void> {
        const auto metadata = metadata_blobs();
        if (metadata.empty()) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: no image metadata resource"));
        }
        const std::size_t wanted = std::min<std::size_t>(std::max<std::uint32_t>(image_count_, 1), metadata.size());
        if (metadata.size() < image_count_) {
            log::warn(log::Channel::Format,
                      "wim: header declares " + std::to_string(image_count_) + " images but only " +
                          std::to_string(metadata.size()) + " metadata resources are present",
                      0);
        }
        for (std::size_t image = 0; image < wanted; ++image) {
            const Blob &blob = blobs_[metadata[image]];
            if (blob.hdr.usize > max_metadata_bytes()) {
                return Result<void>::failure(make_error(
                    AzErrorCode::FormatCorrupt,
                    "wim: metadata resource is implausibly large (" + std::to_string(blob.hdr.usize) + " bytes)"));
            }
            std::vector<std::uint8_t> raw;
            auto read = read_resource(blob.hdr, raw);
            if (!read) {
                return read;
            }
            if (!verify_digest(blob, raw)) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatCorrupt, "wim: metadata resource does not match its SHA-1"));
            }
            const std::string prefix = wanted > 1 ? std::to_string(image + 1) : std::string{};
            if (!prefix.empty()) {
                Member dir;
                dir.path = prefix;
                dir.kind = EntryKind::Directory;
                members_.push_back(std::move(dir));
            }
            auto parsed = parse_metadata(raw, prefix);
            if (!parsed) {
                return parsed;
            }
        }
        return Result<void>::success();
    }

    [[nodiscard]] auto max_metadata_bytes() const -> std::uint64_t {
        // wimlib's rule: a metadata resource cannot plausibly exceed 512x the file itself.
        return std::max<std::uint64_t>(64ULL << 20, total_bytes_ * 512);
    }

    [[nodiscard]] auto verify_digest(const Blob &blob, const std::vector<std::uint8_t> &bytes) const -> bool {
        crypto::Sha1 digest;
        if (!digest.ready() || blob.empty_hash()) {
            return true;  // no SHA-1 backend in this build, or nothing to compare
        }
        digest.update(bytes.data(), bytes.size());
        auto actual = digest.finish();
        return actual && actual.value() == blob.sha1;
    }

    auto parse_metadata(const std::vector<std::uint8_t> &metadata, const std::string &prefix) -> Result<void> {
        if (metadata.size() < 8) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: metadata resource is truncated"));
        }
        std::uint64_t total_length = read_u32(metadata.data());
        const std::uint32_t security_entries = read_u32(metadata.data() + 4);
        if (total_length == 0) {
            total_length = 8;
        }
        total_length = (total_length + 7) & ~std::uint64_t{7};
        if (total_length > metadata.size()) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: security data runs past its resource"));
        }
        if (security_entries > 0x80000000U) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: absurd security descriptor count"));
        }
        if (8 + static_cast<std::uint64_t>(security_entries) * 8 > total_length) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: security descriptor table overruns"));
        }
        std::unordered_set<std::uint64_t> seen;
        // The root dentry is not part of a child list: it is read once, then its children
        // are read from subdir_offset (dentry.c: read_dentry_tree).
        if (total_length + K_DENTRY_BYTES > metadata.size()) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: root dentry is missing"));
        }
        const std::uint64_t root_length = read_u64(metadata.data() + total_length);
        if (root_length < K_DENTRY_BYTES || total_length + root_length > metadata.size()) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: root dentry length is out of range"));
        }
        const std::uint32_t root_attributes = read_u32(metadata.data() + total_length + 8);
        if ((root_attributes & K_ATTR_DIRECTORY) == 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: the image root is not a directory"));
        }
        const std::uint64_t root_subdir = read_u64(metadata.data() + total_length + 16);
        if (root_subdir == 0) {
            return Result<void>::success();  // an empty image
        }
        seen.insert(root_subdir);
        return walk_directory(metadata, root_subdir, prefix, 0, seen);
    }

    auto walk_directory(const std::vector<std::uint8_t> &metadata, std::uint64_t start, const std::string &prefix,
                        unsigned depth, std::unordered_set<std::uint64_t> &seen) -> Result<void> {
        if (depth > 256) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: directory tree nests too deeply"));
        }
        std::unordered_set<std::uint64_t> siblings;
        std::uint64_t at = start;
        while (true) {
            if (at + 8 > metadata.size()) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatCorrupt, "wim: dentry runs past the metadata resource"));
            }
            const std::uint64_t length = read_u64(metadata.data() + at);
            if (length == 0) {
                return Result<void>::success();  // end of this directory's children
            }
            if (length < K_DENTRY_BYTES || at + length > metadata.size()) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: dentry length is out of range"));
            }
            if (!siblings.insert(at).second) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: dentry list loops"));
            }
            auto parsed = add_dentry(metadata, at, length, prefix, depth, seen);
            if (!parsed) {
                return parsed;
            }
            at += (length + 7) & ~std::uint64_t{7};
        }
    }

    auto add_dentry(const std::vector<std::uint8_t> &metadata, std::uint64_t at, std::uint64_t length,
                    const std::string &prefix, unsigned depth, std::unordered_set<std::uint64_t> &seen) -> Result<void> {
        const std::uint8_t *p = metadata.data() + at;
        const std::uint32_t attributes = read_u32(p + 8);
        const std::uint64_t subdir = read_u64(p + 16);
        const std::uint64_t write_time = read_u64(p + 56);
        const std::uint16_t streams = read_u16(p + 96);
        const std::uint16_t short_name_bytes = read_u16(p + 98);
        const std::uint16_t name_bytes = read_u16(p + 100);
        std::size_t cursor = static_cast<std::size_t>(at) + K_DENTRY_BYTES;
        if (cursor + name_bytes > metadata.size()) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: dentry name runs past its resource"));
        }
        std::string name;
        if (name_bytes != 0) {
            name = utf16le_to_utf8(metadata.data() + cursor, name_bytes);
            if (name.empty()) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: dentry name is not valid UTF-16"));
            }
            cursor += static_cast<std::size_t>(name_bytes) + 2;
        }
        cursor += static_cast<std::size_t>(short_name_bytes) + (short_name_bytes != 0 ? 2 : 0);
        if (cursor > at + length) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: dentry names overrun its length"));
        }
        if ((attributes & K_ATTR_DIRECTORY) != 0) {
            const std::string path = name.empty() ? prefix : join(prefix, name);
            if (!path.empty()) {
                Member member;
                member.path = path;
                member.kind = EntryKind::Directory;
                member.mtime = filetime_to_unix(write_time);
                members_.push_back(std::move(member));
            }
            if (subdir != 0) {
                if (!seen.insert(subdir).second) {
                    return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: subdirectory offset repeats"));
                }
                return walk_directory(metadata, subdir, path, depth + 1, seen);
            }
            return Result<void>::success();
        }
        if (name.empty()) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "wim: file dentry has no name"));
        }
        std::array<std::uint8_t, K_SHA1_BYTES> sha1{};
        std::memcpy(sha1.data(), p + 64, K_SHA1_BYTES);
        Member member;
        member.path = join(prefix, name);
        member.kind = EntryKind::File;
        member.mtime = filetime_to_unix(write_time);
        if (streams != 0) {
            log::debug(log::Channel::Format,
                       "wim: \"" + member.path + "\" carries " + std::to_string(streams) +
                           " extra stream(s); only the unnamed data stream is listed",
                       0);
        }
        if (!std::all_of(sha1.begin(), sha1.end(), [](std::uint8_t byte) { return byte == 0; })) {
            const auto found = by_hash_.find(hash_key(sha1));
            if (found == by_hash_.end()) {
                return Result<void>::failure(make_error(
                    AzErrorCode::FormatCorrupt, "wim: no blob matches the SHA-1 of \"" + member.path + "\""));
            }
            member.blob = found->second;
            member.size = static_cast<std::int64_t>(blobs_[found->second].hdr.usize);
            member.has_blob = true;
        }
        members_.push_back(std::move(member));
        return Result<void>::success();
    }

    [[nodiscard]] static auto join(const std::string &prefix, const std::string &name) -> std::string {
        return prefix.empty() ? name : prefix + "/" + name;
    }

    /// @brief FILETIME (100 ns since 1601-01-01 UTC) to Unix seconds; 0 stays 0.
    [[nodiscard]] static auto filetime_to_unix(std::uint64_t filetime) -> std::uint64_t {
        constexpr std::uint64_t kEpochDelta = 116444736000000000ULL;
        if (filetime <= kEpochDelta) {
            return 0;
        }
        return (filetime - kEpochDelta) / 10000000ULL;
    }

    /// @brief UTF-16LE to UTF-8; empty when a lone surrogate appears.
    [[nodiscard]] static auto utf16le_to_utf8(const std::uint8_t *bytes, std::size_t count) -> std::string {
        std::string out;
        out.reserve(count);
        for (std::size_t i = 0; i + 1 < count; i += 2) {
            std::uint32_t code = read_u16(bytes + i);
            if (code >= 0xD800 && code <= 0xDBFF) {
                if (i + 3 >= count) {
                    return {};
                }
                const std::uint32_t low = read_u16(bytes + i + 2);
                if (low < 0xDC00 || low > 0xDFFF) {
                    return {};
                }
                code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                i += 2;
            } else if (code >= 0xDC00 && code <= 0xDFFF) {
                return {};
            }
            append_utf8(out, code);
        }
        return out;
    }

    static void append_utf8(std::string &out, std::uint32_t code) {
        if (code < 0x80) {
            out.push_back(static_cast<char>(code));
        } else if (code < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (code >> 6)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else if (code < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (code >> 12)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (code >> 18)));
            out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        }
    }

    std::string path_;
    std::FILE *file_ = nullptr;
    std::uint64_t total_bytes_ = 0;
    std::uint32_t version_ = 0;
    std::uint32_t compression_ = 0;
    std::uint32_t chunk_size_ = 0;
    std::uint32_t image_count_ = 0;
    ResHdr blob_table_;
    ResHdr xml_;
    ResHdr boot_metadata_;
    ResHdr integrity_;
    std::vector<Blob> blobs_;
    std::unordered_map<std::string, std::size_t> by_hash_;
    std::vector<Member> members_;
    bool ready_ = false;
};

auto open_wim(const OpenOptions &options) -> Result<std::unique_ptr<IArchiveReader>> {
    auto reader = std::make_unique<WimReader>(options.path);
    if (auto opened = reader->open(); !opened) {
        return Result<std::unique_ptr<IArchiveReader>>::failure(opened.error());
    }
    return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
}

}  // namespace

void register_container() {
    if (auto reg = FormatRegistry::instance().register_reader(Format::Wim, open_wim); !reg) {
        log::error(log::Channel::Format, "wim reader registration rejected: " + reg.error().message);
    }
}

}  // namespace az::format::wim
