/// @file src/core/format/single_stream.cpp
/// @brief Single-stream container readers: gz/bz2/xz/zst (TASK.md T1.5, FR-FMT-01/08).
///
/// Each format is one header + one member + one trailer, so the container code here
/// only parses framing; the member bytes go through the codec registry backends
/// (zlib deflate raw / bzip2 / zstd) or liblzma for the xz stream. Everything is
/// decoded on open_entry into one buffer -- the streaming pipeline (T1.8) will
/// replace that with bounded reads; sizes stay honest (-1) where the container
/// does not declare them.
///
/// Entry naming: the gzip FNAME field when present, otherwise the archive path with
/// its known suffix stripped ("foo.txt.gz" -> "foo.txt", unknown suffix -> name.out).

#include <algorithm>
#include <array>
#include <cstdio>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "az/codec/codec.h"
#include "az/format/registry.h"
#include "az/logger.h"

#if defined(AZ_HAVE_ZLIB) || defined(AZ_HAVE_BZIP2) || defined(AZ_HAVE_ZSTD) || defined(AZ_HAVE_LZMA_XZ)

#if defined(AZ_HAVE_LZMA_XZ)
#include <lzma.h>
#endif

namespace az::format {
namespace {

constexpr size_t kChunkSize = 1u << 16;

int seek_to(std::FILE *file, uint64_t pos) {
#if defined(_WIN32)
    return _fseeki64(file, static_cast<int64_t>(pos), SEEK_SET);
#else
    return fseeko(file, static_cast<off_t>(pos), SEEK_SET);
#endif
}

bool seek64_failed(std::FILE *file, uint64_t pos) { return seek_to(file, pos) != 0; }

int seek_absolute_end(std::FILE *file) {
#if defined(_WIN32)
    return _fseeki64(file, 0, SEEK_END);
#else
    return fseeko(file, 0, SEEK_END);
#endif
}

uint64_t current_position(std::FILE *file) {
#if defined(_WIN32)
    return static_cast<uint64_t>(_ftelli64(file));
#else
    return static_cast<uint64_t>(ftello(file));
#endif
}

bool read_exact(std::FILE *file, void *out, size_t bytes) { return std::fread(out, 1, bytes, file) == bytes; }

uint16_t read_u16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

uint32_t read_u32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool starts_with(const uint8_t *data, size_t size, std::initializer_list<uint8_t> magic) {
    if (size < magic.size()) {
        return false;
    }
    size_t i = 0;
    for (uint8_t byte : magic) {
        if (data[i++] != byte) {
            return false;
        }
    }
    return true;
}

/// @brief "foo.txt.gz" -> "foo.txt"; no known suffix -> "foo.out" (01 §2 naming).
auto member_name(const std::string &archive_path, const std::vector<std::string> &suffixes) -> std::string {
    const size_t slash = archive_path.find_last_of("/\\");
    std::string base = slash == std::string::npos ? archive_path : archive_path.substr(slash + 1);
    for (const std::string &suffix : suffixes) {
        if (base.size() > suffix.size()) {
            const std::string tail = base.substr(base.size() - suffix.size());
            bool match = true;
            for (size_t i = 0; i < suffix.size(); ++i) {
                const char a = static_cast<char>(std::tolower(static_cast<unsigned char>(tail[i])));
                const char b = static_cast<char>(std::tolower(static_cast<unsigned char>(suffix[i])));
                if (a != b) {
                    match = false;
                    break;
                }
            }
            if (match) {
                return base.substr(0, base.size() - suffix.size());
            }
        }
    }
    return base + ".out";
}

/// @brief One member decoded in memory; CRC verified in finish() when available.
class BufferSink final : public DecompressSink {
  public:
    BufferSink(std::vector<uint8_t> data, uint32_t crc, bool has_crc)
        : data_(std::move(data)), crc_(crc), has_crc_(has_crc) {}

    auto read(uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        const std::size_t left = data_.size() - pos_;
        got = want < left ? want : left;
        if (got != 0) {
            std::memcpy(out, data_.data() + pos_, got);
        }
        pos_ += got;
        return Result<void>::success();
    }

    auto finish() -> Result<void> override {
        if (!has_crc_ || az::codec::crc32(data_.data(), data_.size()) == crc_) {
            return Result<void>::success();
        }
        return Result<void>::failure(
            make_error(AzErrorCode::FormatCorrupt, "member CRC mismatch", "the payload does not match its stored checksum"));
    }

    [[nodiscard]] auto bytes_done() const noexcept -> uint64_t override { return pos_; }

  private:
    std::vector<uint8_t> data_;
    uint32_t crc_ = 0;
    bool has_crc_ = false;
    std::size_t pos_ = 0;
};

/// @brief Decode one member through a codec registry backend.
auto decode_via_codec(std::FILE *file, uint64_t offset, uint64_t length, codec::Algorithm algorithm, uint64_t crc_limit)
    -> Result<std::vector<uint8_t>> {
    const codec::Backend *backend = codec::Registry::instance().find(algorithm);
    if (backend == nullptr) {
        return Result<std::vector<uint8_t>>::failure(
            make_error(AzErrorCode::FormatUnsupported, "codec backend not linked", "this build lacks the requested codec"));
    }
    auto decoder = backend->create_decoder();
    if (!decoder) {
        return Result<std::vector<uint8_t>>::failure(decoder.error());
    }
    if (seek64_failed(file, offset)) {
        return Result<std::vector<uint8_t>>::failure(make_error(AzErrorCode::FormatCorrupt, "cannot seek to the member"));
    }
    std::vector<uint8_t> out;
    std::array<uint8_t, kChunkSize> in{};
    uint64_t left = length;
    while (left != 0) {
        const size_t take = static_cast<size_t>(left < kChunkSize ? left : kChunkSize);
        if (!read_exact(file, in.data(), take)) {
            return Result<std::vector<uint8_t>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "member data truncated"));
        }
        auto pushed = decoder.value()->push(in.data(), take, out, crc_limit);
        if (!pushed) {
            return Result<std::vector<uint8_t>>::failure(pushed.error());
        }
        left -= take;
    }
    auto done = decoder.value()->finish(out);
    if (!done) {
        return Result<std::vector<uint8_t>>::failure(done.error());
    }
    return Result<std::vector<uint8_t>>::success(std::move(out));
}

/// @brief Common scaffolding: one file, one member, a known entry name.
class SingleStreamReaderBase : public IArchiveReader {
  public:
    explicit SingleStreamReaderBase(std::string path, std::vector<std::string> suffixes)
        : path_(std::move(path)), suffixes_(std::move(suffixes)) {}

    ~SingleStreamReaderBase() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    SingleStreamReaderBase(const SingleStreamReaderBase &) = delete;
    auto operator=(const SingleStreamReaderBase &) -> SingleStreamReaderBase & = delete;

    auto open() -> Result<void> {
#if defined(_WIN32)
        fopen_s(&file_, path_.c_str(), "rb");
#else
        file_ = std::fopen(path_.c_str(), "rb");
#endif
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "cannot open archive: " + path_, "check the path and read permission"));
        }
        if (seek_absolute_end(file_) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "not a seekable file"));
        }
        total_bytes_ = current_position(file_);
        if (seek_to(file_, 0) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cannot rewind the file"));
        }
        std::vector<uint8_t> head(16);
        if (!read_exact(file_, head.data(), head.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "file shorter than a container header"));
        }
        const auto parsed = parse_head(head);
        if (!parsed) {
            return Result<void>::failure(parsed.error());
        }
        // gzip's FNAME field, when present, is the member's real name; otherwise the
        // archive path minus its known suffix is the convention (01 §2).
        member_.name = head_name_.empty() ? member_name(path_, suffixes_) : head_name_;
        member_.mtime = head_mtime_;
        member_.size = head_size_;
        member_.crc = head_crc_;
        member_.has_crc = head_has_crc_;
        header_ok_ = true;
        return Result<void>::success();
    }

    auto list() -> Result<std::vector<EntryInfo>> override {
        if (!header_ok_) {
            return Result<std::vector<EntryInfo>>::failure(make_error(AzErrorCode::FormatCorrupt, "archive not opened"));
        }
        return Result<std::vector<EntryInfo>>::success({member_.info()});
    }

    auto open_entry(std::size_t idx, const PasswordRef &password)
        -> Result<std::unique_ptr<DecompressSink>> override {
        if (!header_ok_) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "archive not opened"));
        }
        if (idx != 0) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "single-stream containers hold one member"));
        }
        if (password != nullptr) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::CryptoHeadEncrypted, "this container has no encryption layer",
                           "plain members extract without a password"));
        }
        const auto decoded = decode_member();
        if (!decoded) {
            return Result<std::unique_ptr<DecompressSink>>::failure(decoded.error());
        }
        // The declared size (when the container carries one) is the decode contract.
        if (member_.size >= 0 && static_cast<uint64_t>(member_.size) != decoded.value().size()) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "decoded size differs from the declared size"));
        }
        return Result<std::unique_ptr<DecompressSink>>::success(
            std::make_unique<BufferSink>(std::move(decoded.value()), member_.crc, member_.has_crc));
    }

    [[nodiscard]] auto meta() const -> Result<ArchiveMeta> override {
        if (!header_ok_) {
            return Result<ArchiveMeta>::failure(make_error(AzErrorCode::FormatCorrupt, "archive not opened"));
        }
        ArchiveMeta m;
        m.format = format_;
        m.entry_count = 1;
        m.total_size = member_.size;
        m.packed_size = static_cast<int64_t>(total_bytes_);
        return Result<ArchiveMeta>::success(m);
    }

    [[nodiscard]] auto supports_repair() const -> bool override { return false; }

  protected:
    struct Member {
        std::string name;
        int64_t size = -1;
        uint64_t mtime = 0;
        uint32_t crc = 0;
        bool has_crc = false;

        [[nodiscard]] auto info() const -> EntryInfo {
            EntryInfo e;
            e.path = name;
            e.kind = EntryKind::File;
            e.size = size;
            e.packed_size = -1;
            e.crc32 = crc;
            e.has_crc = has_crc;
            e.mtime = mtime;
            return e;
        }
    };

    Member member_;
    Format format_ = Format::Unknown;
    uint64_t total_bytes_ = 0;
    uint64_t head_mtime_ = 0;
    std::string head_name_;
    int64_t head_size_ = -1;
    uint32_t head_crc_ = 0;
    bool head_has_crc_ = false;

    /// @brief Parse the format header; set size/crc facts the trailer carries.
    virtual auto parse_head(const std::vector<uint8_t> &head) -> Result<void> = 0;

    /// @brief Decode the whole member into memory.
    virtual auto decode_member() -> Result<std::vector<uint8_t>> = 0;

    std::string path_;
    std::vector<std::string> suffixes_;
    std::FILE *file_ = nullptr;
    bool header_ok_ = false;
};

#if defined(AZ_HAVE_ZLIB)

/// @brief gzip (RFC 1952): 10-byte header + optional fields + deflate + CRC32/ISIZE.
class GzipReader final : public SingleStreamReaderBase {
  public:
    explicit GzipReader(std::string path) : SingleStreamReaderBase(std::move(path), {".gz", ".gzip"}) {
        format_ = Format::Gzip;
    }

  protected:
    auto parse_head(const std::vector<uint8_t> &head) -> Result<void> override {
        if (!starts_with(head.data(), head.size(), {0x1F, 0x8B}) || head[2] != 8) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "not a gzip member"));
        }
        const uint8_t flags = head[3];
        head_mtime_ = read_u32(head.data() + 4);
        // Skip fixed header + optional fields; the member data starts after them.
        data_offset_ = 10;
        size_t extra = 0;
        if (flags & 0x04u) {  // FEXTRA
            uint8_t len[2] = {};
            if (!seek64_failed(file_, data_offset_) && read_exact(file_, len, 2)) {
                extra = read_u16(len);
            }
        }
        data_offset_ += extra;
        auto skip_cstr = [&](uint64_t &pos, std::string *capture) -> bool {
            uint8_t byte = 0;
            for (;;) {
                if (seek64_failed(file_, pos) || !read_exact(file_, &byte, 1)) {
                    return false;
                }
                ++pos;
                if (byte == 0) {
                    return true;
                }
                if (capture != nullptr) {
                    capture->push_back(static_cast<char>(byte));
                }
                if (pos > total_bytes_) {
                    return false;
                }
            }
        };
        if (flags & 0x08u) {  // FNAME
            if (!skip_cstr(data_offset_, &head_name_)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "gzip: unterminated file name"));
            }
        }
        if (flags & 0x10u) {  // FCOMMENT
            if (!skip_cstr(data_offset_, nullptr)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "gzip: unterminated comment"));
            }
        }
        if (flags & 0x02u) {  // FHCRC
            data_offset_ += 2;
        }
        if (data_offset_ + 8 >= total_bytes_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "gzip: member data missing"));
        }
        uint8_t trailer[8];
        if (seek64_failed(file_, total_bytes_ - 8) || !read_exact(file_, trailer, 8)) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "gzip: trailer unreadable"));
        }
        head_crc_ = read_u32(trailer);
        head_has_crc_ = true;
        const uint64_t isize = read_u32(trailer + 4);  // mod 2^32 by RFC 1952
        head_size_ = isize < 0xFFFFFFFFull ? static_cast<int64_t>(isize) : -1;
        return Result<void>::success();
    }

    auto decode_member() -> Result<std::vector<uint8_t>> override {
        const uint64_t length = total_bytes_ - 8 - data_offset_;
        auto decoded = decode_via_codec(file_, data_offset_, length, codec::Algorithm::Deflate,
                                        head_size_ >= 0 ? static_cast<uint64_t>(head_size_) : SIZE_MAX);
        if (!decoded) {
            return decoded;
        }
        if (head_size_ >= 0 && static_cast<uint64_t>(head_size_) != decoded.value().size()) {
            return Result<std::vector<uint8_t>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "gzip: ISIZE disagrees with the decoded member"));
        }
        return decoded;
    }

  private:
    uint64_t data_offset_ = 0;
};

#endif  // AZ_HAVE_ZLIB

#if defined(AZ_HAVE_BZIP2)

/// @brief bzip2 (BZh<level> + pi magic); no declared size, no per-member CRC.
class BZip2Reader final : public SingleStreamReaderBase {
  public:
    explicit BZip2Reader(std::string path) : SingleStreamReaderBase(std::move(path), {".bz2", ".tbz2"}) {
        format_ = Format::BZip2;
    }

  protected:
    auto parse_head(const std::vector<uint8_t> &head) -> Result<void> override {
        // "BZh" + block-size digit '1'..'9' + the 6-byte pi magic at offset 4.
        if (head.size() < 10 || head[0] != 'B' || head[1] != 'Z' || head[2] != 'h' || head[3] < '1' || head[3] > '9' ||
            !starts_with(head.data() + 4, head.size() - 4, {0x31, 0x41, 0x59, 0x26, 0x53, 0x59})) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "not a bzip2 member"));
        }
        return Result<void>::success();
    }

    auto decode_member() -> Result<std::vector<uint8_t>> override {
        return decode_via_codec(file_, 0, total_bytes_, codec::Algorithm::BZip2, SIZE_MAX);
    }
};

#endif  // AZ_HAVE_BZIP2

#if defined(AZ_HAVE_ZSTD)

/// @brief zstd frame (magic 28 B5 2F FD); no declared size in the frame itself.
class ZstdReader final : public SingleStreamReaderBase {
  public:
    explicit ZstdReader(std::string path) : SingleStreamReaderBase(std::move(path), {".zst", ".zstd"}) {
        format_ = Format::Zstd;
    }

  protected:
    auto parse_head(const std::vector<uint8_t> &head) -> Result<void> override {
        if (!starts_with(head.data(), head.size(), {0x28, 0xB5, 0x2F, 0xFD})) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "not a zstd frame"));
        }
        return Result<void>::success();
    }

    auto decode_member() -> Result<std::vector<uint8_t>> override {
        return decode_via_codec(file_, 0, total_bytes_, codec::Algorithm::Zstd, SIZE_MAX);
    }
};

#endif  // AZ_HAVE_ZSTD

#if defined(AZ_HAVE_LZMA_XZ)

/// @brief xz stream (FD 37 7A 58 5A 00), decoded through liblzma.
class XzReader final : public SingleStreamReaderBase {
  public:
    explicit XzReader(std::string path) : SingleStreamReaderBase(std::move(path), {".xz", ".txz"}) {
        format_ = Format::Xz;
    }

  protected:
    auto parse_head(const std::vector<uint8_t> &head) -> Result<void> override {
        if (!starts_with(head.data(), head.size(), {0xFD, 0x37, 0x7A, 0x58, 0x5A, 0x00})) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "not an xz stream"));
        }
        return Result<void>::success();
    }

    auto decode_member() -> Result<std::vector<uint8_t>> override {
        if (seek64_failed(file_, 0)) {
            return Result<std::vector<uint8_t>>::failure(make_error(AzErrorCode::FormatCorrupt, "cannot rewind the file"));
        }
        lzma_stream strm = LZMA_STREAM_INIT;
        // UINT64_MAX: accept any dictionary the member was created with; product
        // memory budgets belong to the pipeline (FR-CMP-02), not the container layer.
        if (lzma_stream_decoder(&strm, UINT64_MAX, 0) != LZMA_OK) {
            return Result<std::vector<uint8_t>>::failure(make_error(AzErrorCode::OutOfMemory, "xz: decoder init failed"));
        }
        std::vector<uint8_t> out;
        std::array<uint8_t, kChunkSize> in{};
        std::array<uint8_t, kChunkSize> out_buf{};
        bool end_reached = false;
        lzma_ret ret = LZMA_OK;
        while (!end_reached) {
            if (strm.avail_in == 0) {
                const uint64_t left = total_bytes_ - consumed_;
                const size_t take = static_cast<size_t>(left < kChunkSize ? left : kChunkSize);
                if (take != 0 && !read_exact(file_, in.data(), take)) {
                    lzma_end(&strm);
                    return Result<std::vector<uint8_t>>::failure(
                        make_error(AzErrorCode::FormatCorrupt, "xz: member data truncated"));
                }
                strm.next_in = in.data();
                strm.avail_in = take;
                consumed_ += take;
            }
            strm.next_out = out_buf.data();
            strm.avail_out = out_buf.size();
            ret = lzma_code(&strm, consumed_ == total_bytes_ ? LZMA_FINISH : LZMA_RUN);
            if (ret != LZMA_OK && ret != LZMA_STREAM_END) {
                lzma_end(&strm);
                const auto code = ret == LZMA_MEM_ERROR ? AzErrorCode::OutOfMemory : AzErrorCode::FormatCorrupt;
                return Result<std::vector<uint8_t>>::failure(
                    make_error(code, "xz: decode failed (liblzma error " + std::to_string(static_cast<int>(ret)) + ")"));
            }
            out.insert(out.end(), out_buf.data(), out_buf.data() + (out_buf.size() - strm.avail_out));
            if (ret == LZMA_STREAM_END) {
                end_reached = true;
            }
            if (consumed_ == total_bytes_ && strm.avail_in == 0 && ret != LZMA_STREAM_END && strm.avail_out == 0) {
                continue;  // output buffer full; drain before finishing
            }
        }
        lzma_end(&strm);
        return Result<std::vector<uint8_t>>::success(std::move(out));
    }

  private:
    uint64_t consumed_ = 0;
};

#endif  // AZ_HAVE_LZMA_XZ

}  // namespace

#if defined(AZ_HAVE_ZLIB)
namespace gzip {
void register_container() {
    auto opener = [](const OpenOptions &options) -> Result<std::unique_ptr<IArchiveReader>> {
        auto reader = std::make_unique<GzipReader>(options.path);
        if (auto started = reader->open(); !started) {
            return Result<std::unique_ptr<IArchiveReader>>::failure(started.error());
        }
        return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
    };
    if (auto reg = FormatRegistry::instance().register_reader(Format::Gzip, opener); !reg) {
        log::error(log::Channel::Format, "gz reader registration rejected: " + reg.error().message);
    }
}
}  // namespace gzip
#endif

#if defined(AZ_HAVE_BZIP2)
namespace bzip2 {
void register_container() {
    auto opener = [](const OpenOptions &options) -> Result<std::unique_ptr<IArchiveReader>> {
        auto reader = std::make_unique<BZip2Reader>(options.path);
        if (auto started = reader->open(); !started) {
            return Result<std::unique_ptr<IArchiveReader>>::failure(started.error());
        }
        return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
    };
    if (auto reg = FormatRegistry::instance().register_reader(Format::BZip2, opener); !reg) {
        log::error(log::Channel::Format, "bz2 reader registration rejected: " + reg.error().message);
    }
}
}  // namespace bzip2
#endif

#if defined(AZ_HAVE_ZSTD)
namespace zstd {
void register_container() {
    auto opener = [](const OpenOptions &options) -> Result<std::unique_ptr<IArchiveReader>> {
        auto reader = std::make_unique<ZstdReader>(options.path);
        if (auto started = reader->open(); !started) {
            return Result<std::unique_ptr<IArchiveReader>>::failure(started.error());
        }
        return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
    };
    if (auto reg = FormatRegistry::instance().register_reader(Format::Zstd, opener); !reg) {
        log::error(log::Channel::Format, "zst reader registration rejected: " + reg.error().message);
    }
}
}  // namespace zstd
#endif

#if defined(AZ_HAVE_LZMA_XZ)
namespace xz {
void register_container() {
    auto opener = [](const OpenOptions &options) -> Result<std::unique_ptr<IArchiveReader>> {
        auto reader = std::make_unique<XzReader>(options.path);
        if (auto started = reader->open(); !started) {
            return Result<std::unique_ptr<IArchiveReader>>::failure(started.error());
        }
        return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
    };
    if (auto reg = FormatRegistry::instance().register_reader(Format::Xz, opener); !reg) {
        log::error(log::Channel::Format, "xz reader registration rejected: " + reg.error().message);
    }
}
}  // namespace xz
#endif

}  // namespace az::format

#else  // no single-stream backends linked

namespace az::format {
namespace gzip {
void register_container() {}
}  // namespace gzip
namespace bzip2 {
void register_container() {}
}  // namespace bzip2
namespace zstd {
void register_container() {}
}  // namespace zstd
namespace xz {
void register_container() {}
}  // namespace xz
}  // namespace az::format

#endif
