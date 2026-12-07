/// @file src/core/format/rpm.cpp
/// @brief RPM package reader: lead, headers and the cpio payload (TASK.md T1.6).
///
/// An RPM is a lead (96 bytes), a signature header, the main header and then the payload:
/// a `newc` cpio archive compressed with gzip, xz, zstd, bzip2 or not at all. The listing
/// this reader produces is the *payload's* listing -- the files the package installs --
/// which is what libarchive and 7-Zip show for an `.rpm`, not the wrapper as one blob.
///
/// Header values are big-endian on disk (RPM keeps its header in network byte order),
/// which is why every field read here goes through a be32 helper. The main header is
/// searched for `PAYLOADCOMPRESSOR`; when the tag is absent the payload magic decides.
///
/// Cost model: the cpio listing requires one full decompression pass at `open()`. Payload
/// offsets are recorded in plaintext coordinates, so `open_entry` decodes the payload
/// again from the start and skips to the entry -- memory stays bounded, time is two passes.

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

#include "az/codec/codec.h"
#include "az/format/registry.h"
#include "az/io/path.h"
#include "az/logger.h"

#ifdef AZ_HAVE_LZMA_XZ
#include <lzma.h>
#endif

namespace az::format::rpm {
namespace {

constexpr std::size_t AURORA_K_LEAD_BYTES = 96;
constexpr std::size_t AURORA_K_HEADER_INTRO_BYTES = 16;
constexpr std::size_t AURORA_K_INDEX_BYTES = 16;
constexpr std::size_t AURORA_K_CPIO_HEADER_BYTES = 110;
constexpr std::size_t AURORA_K_CHUNK_BYTES = std::size_t{64} * 1024;
constexpr std::size_t AURORA_K_MAX_NAME_BYTES = 65536;
constexpr std::size_t AURORA_K_CPIO_NAME_BYTES = 4096;
constexpr std::uint64_t AURORA_K_CHUNK_OUTPUT_CEILING = 128ULL * 1024 * 1024;

constexpr std::uint32_t AURORA_K_TAG_PAYLOAD_COMPRESSOR = 1125;
constexpr std::uint32_t AURORA_K_TYPE_STRING = 6;

constexpr std::uint32_t AURORA_K_MODE_TYPE_MASK = 0xF000U;
constexpr std::uint32_t AURORA_K_MODE_DIRECTORY = 0x4000U;
constexpr std::uint32_t AURORA_K_MODE_REGULAR = 0x8000U;
constexpr std::uint32_t AURORA_K_MODE_SYMLINK = 0xA000U;

constexpr std::array<std::uint8_t, 4> AURORA_K_LEAD_MAGIC = {0xED, 0xAB, 0xEE, 0xDB};
constexpr std::array<std::uint8_t, 4> AURORA_K_HEADER_MAGIC = {0x8E, 0xAD, 0xE8, 0x01};

std::uint32_t read_be32(const std::uint8_t *p) {
    const std::span<const std::uint8_t> bytes(p, 4);
    return (static_cast<std::uint32_t>(bytes[0]) << 24) | (static_cast<std::uint32_t>(bytes[1]) << 16) |
           (static_cast<std::uint32_t>(bytes[2]) << 8) | static_cast<std::uint32_t>(bytes[3]);
}

std::uint32_t read_le32(const std::uint8_t *p) {
    const std::span<const std::uint8_t> bytes(p, 4);
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
           (static_cast<std::uint32_t>(bytes[2]) << 16) | (static_cast<std::uint32_t>(bytes[3]) << 24);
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

/// @brief Patch and alignment helper: header lengths are padded to an 8-byte boundary.
auto align8(std::uint64_t value) -> std::uint64_t { return (value + 7) & ~std::uint64_t{7}; }

/// @brief Payload compression as declared or sniffed from the first bytes.
enum class PayloadCompression : std::uint8_t {
    Raw = 0,
    Gzip,
    Bzip2,
    Zstd,
    Xz,
};

/// @brief Streaming plaintext over the compressed payload region.
///
/// Raw payloads are copied; gzip is a raw-deflate stream framed by RFC 1952 (header parsed
/// once, trailer verified at the end); bzip2/zstd go straight through the codec registry;
/// xz uses liblzma because the registry has no xz container codec.
class PayloadStream {
  public:
    PayloadStream(std::FILE *file, std::uint64_t region_offset, std::uint64_t region_bytes,
                  PayloadCompression compression)
        : file_(file),
          region_offset_(region_offset),
          region_bytes_(region_bytes),
          kind_(compression) {}

    ~PayloadStream() = default;
    PayloadStream(const PayloadStream &) = delete;
    auto operator=(const PayloadStream &) -> PayloadStream & = delete;
    PayloadStream(PayloadStream &&) = delete;
    auto operator=(PayloadStream &&) -> PayloadStream & = delete;

    /// @brief Prepare headers/decoders; must be called before `read`.
    auto init() -> Result<void> {
        switch (kind_) {
            case PayloadCompression::Raw:
                return Result<void>::success();
            case PayloadCompression::Gzip:
                return init_gzip();
            case PayloadCompression::Bzip2:
                return init_codec(codec::Algorithm::BZip2);
            case PayloadCompression::Zstd:
                return init_codec(codec::Algorithm::Zstd);
            case PayloadCompression::Xz:
                return init_xz();
        }
        return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "rpm: unknown payload compression"));
    }

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> {
        got = 0;
        const std::span<std::uint8_t> target(out, want);
        while (got < want) {
            if (plain_pos_ == plain_.size()) {
                if (finished_) {
                    break;
                }
                auto step = pump();
                if (!step) {
                    return Result<void>::failure(step.error());
                }
                if (plain_.empty()) {
                    continue;  // decoder produced nothing yet
                }
            }
            const std::span<const std::uint8_t> plain(plain_);
            const std::size_t take = std::min(want - got, plain.size() - plain_pos_);
            std::copy_n(plain.subspan(plain_pos_, take).begin(), take,
                        target.begin() + static_cast<std::ptrdiff_t>(got));
            plain_pos_ += take;
            got += take;
        }
        return Result<void>::success();
    }

  private:
    auto init_codec(codec::Algorithm algorithm) -> Result<void> {
        const codec::Backend *backend = codec::Registry::instance().find(algorithm);
        if (backend == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatUnsupported, "rpm: payload codec backend not linked"));
        }
        auto decoder = backend->create_decoder();
        if (!decoder) {
            return Result<void>::failure(decoder.error());
        }
        decoder_ = std::move(decoder.value());
        return Result<void>::success();
    }

    auto init_gzip() -> Result<void> {
        std::array<std::uint8_t, 10> header{};
        if (region_bytes_ < header.size() + 8 || !seek_or_fail(file_, region_offset_) ||
            !read_exact(file_, header.data(), header.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: gzip header unreadable"));
        }
        const std::span<const std::uint8_t> view(header);
        if (view[0] != 0x1F || view[1] != 0x8B || view[2] != 0x08) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: payload is not gzip"));
        }
        const std::uint8_t flags = view[3];
        std::uint64_t used = header.size();
        if ((flags & 0x04U) != 0) {  // FEXTRA
            std::array<std::uint8_t, 2> length{};
            if (!read_exact(file_, length.data(), length.size())) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: gzip FEXTRA unreadable"));
            }
            const std::span<const std::uint8_t> span_length(length);
            const auto extra = static_cast<std::uint16_t>(span_length[0] | (span_length[1] << 8));
            if (!seek_or_fail(file_, region_offset_ + used + extra)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: gzip FEXTRA out of range"));
            }
            used += 2 + extra;
        }
        if ((flags & 0x08U) != 0) {  // FNAME
            auto skipped = skip_zero_terminated(region_offset_ + used);
            if (!skipped) {
                return Result<void>::failure(skipped.error());
            }
            used = skipped.value();
        }
        if ((flags & 0x10U) != 0) {  // FCOMMENT
            auto skipped = skip_zero_terminated(region_offset_ + used);
            if (!skipped) {
                return Result<void>::failure(skipped.error());
            }
            used = skipped.value();
        }
        if ((flags & 0x02U) != 0) {  // FHCRC
            used += 2;
        }
        if (used + 8 > region_bytes_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: gzip framing out of range"));
        }
        compressed_cursor_ = used;
        compressed_limit_ = region_bytes_ - 8;  // deflate ends before the gzip trailer
        auto opened = init_codec(codec::Algorithm::Deflate);
        if (!opened) {
            return opened;
        }
        return Result<void>::success();
    }

    /// @brief Offset just past a NUL-terminated gzip string, relative to the region.
    auto skip_zero_terminated(std::uint64_t at) -> Result<std::uint64_t> {
        if (at >= region_bytes_) {
            return Result<std::uint64_t>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: gzip name out of range"));
        }
        if (!seek_or_fail(file_, region_offset_ + at)) {
            return Result<std::uint64_t>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: gzip name unreadable"));
        }
        for (;;) {
            const int character = std::fgetc(file_);
            if (character == EOF) {
                return Result<std::uint64_t>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: gzip name truncated"));
            }
            ++at;
            if (character == 0) {
                return Result<std::uint64_t>::success(at);
            }
        }
    }

    auto init_xz() -> Result<void> {
#ifdef AZ_HAVE_LZMA_XZ
        lzma_ = LZMA_STREAM_INIT;
        if (lzma_stream_decoder(&lzma_, UINT64_MAX, LZMA_CONCATENATED) != LZMA_OK) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "rpm: xz decoder init failed"));
        }
        lzma_ready_ = true;
        return Result<void>::success();
#else
        return Result<void>::failure(
            make_error(AzErrorCode::FormatUnsupported, "rpm: xz payload needs liblzma, which is not linked"));
#endif
    }

    auto pump() -> Result<void> {
        plain_.clear();
        plain_pos_ = 0;
        switch (kind_) {
            case PayloadCompression::Raw:
                return pump_raw();
            case PayloadCompression::Gzip:
            case PayloadCompression::Bzip2:
            case PayloadCompression::Zstd:
                return pump_codec();
            case PayloadCompression::Xz:
                return pump_xz();
        }
        return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "rpm: unknown payload compression"));
    }

    auto pump_raw() -> Result<void> {
        const std::uint64_t left = region_bytes_ - compressed_cursor_;
        if (left == 0) {
            finished_ = true;
            return Result<void>::success();
        }
        const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(left, AURORA_K_CHUNK_BYTES));
        plain_.resize(want);
        if (!seek_or_fail(file_, region_offset_ + compressed_cursor_) || !read_exact(file_, plain_.data(), want)) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: payload read failed"));
        }
        compressed_cursor_ += want;
        produced_ += want;
        return Result<void>::success();
    }

    auto pump_codec() -> Result<void> {
        if (input_done_) {
            const std::size_t before = plain_.size();
            auto finished = decoder_->finish(plain_);
            if (!finished) {
                return Result<void>::failure(finished.error());
            }
            if (kind_ == PayloadCompression::Gzip && plain_.size() > before) {
                crc_ = codec::crc32_continue(crc_, plain_.data(), plain_.size());
                produced_ += plain_.size();
            }
            finished_ = true;
            return verify_trailer();
        }
        const std::uint64_t limit = kind_ == PayloadCompression::Gzip ? compressed_limit_ : region_bytes_;
        const std::uint64_t left = limit - compressed_cursor_;
        if (left == 0) {
            input_done_ = true;
            return Result<void>::success();
        }
        const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(left, AURORA_K_CHUNK_BYTES));
        std::array<std::uint8_t, AURORA_K_CHUNK_BYTES> chunk{};
        if (!seek_or_fail(file_, region_offset_ + compressed_cursor_) || !read_exact(file_, chunk.data(), want)) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: compressed payload read failed"));
        }
        compressed_cursor_ += want;
        const std::span<const std::uint8_t> view(chunk.data(), want);
        auto pushed = decoder_->push(view.data(), view.size(), plain_, plain_.size() + AURORA_K_CHUNK_OUTPUT_CEILING);
        if (!pushed) {
            return Result<void>::failure(pushed.error());
        }
        produced_ += plain_.size();
        if (kind_ == PayloadCompression::Gzip && !plain_.empty()) {
            crc_ = codec::crc32_continue(crc_, plain_.data(), plain_.size());
        }
        return Result<void>::success();
    }

    /// @brief gzip trailer: CRC32 and ISIZE of the plaintext (RFC 1952 §2.3.1).
    auto verify_trailer() -> Result<void> {
        if (kind_ != PayloadCompression::Gzip) {
            return Result<void>::success();
        }
        std::array<std::uint8_t, 8> trailer{};
        if (!seek_or_fail(file_, region_offset_ + region_bytes_ - trailer.size()) ||
            !read_exact(file_, trailer.data(), trailer.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: gzip trailer unreadable"));
        }
        const std::span<const std::uint8_t> view(trailer);
        const std::uint32_t expected_crc = read_le32(view.data());
        const std::uint32_t expected_size = read_le32(view.subspan(4).data());
        if (crc_ != expected_crc || static_cast<std::uint32_t>(produced_) != expected_size) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: gzip trailer mismatch",
                                                     "the payload does not match its checksum"));
        }
        return Result<void>::success();
    }

    auto pump_xz() -> Result<void> {
#ifdef AZ_HAVE_LZMA_XZ
        if (!lzma_ready_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "rpm: xz decoder not available"));
        }
        std::array<std::uint8_t, AURORA_K_CHUNK_BYTES> output{};
        lzma_.next_out = output.data();
        lzma_.avail_out = output.size();
        if (lzma_.avail_in == 0 && !input_done_) {
            const std::uint64_t left = region_bytes_ - compressed_cursor_;
            if (left == 0) {
                input_done_ = true;
            } else {
                const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(left, AURORA_K_CHUNK_BYTES));
                if (!seek_or_fail(file_, region_offset_ + compressed_cursor_) ||
                    !read_exact(file_, xz_input_.data(), want)) {
                    return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: xz payload read failed"));
                }
                compressed_cursor_ += want;
                lzma_.next_in = xz_input_.data();
                lzma_.avail_in = want;
            }
        }
        const lzma_ret result = lzma_code(&lzma_, input_done_ ? LZMA_FINISH : LZMA_RUN);
        const std::size_t produced_now = output.size() - lzma_.avail_out;
        if (produced_now != 0) {
            plain_.assign(output.begin(), output.begin() + static_cast<std::ptrdiff_t>(produced_now));
            produced_ += produced_now;
        }
        if (result == LZMA_STREAM_END) {
            finished_ = true;
            return Result<void>::success();
        }
        if (result != LZMA_OK) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: xz payload is corrupt"));
        }
        return Result<void>::success();
#else
        return Result<void>::failure(
            make_error(AzErrorCode::FormatUnsupported, "rpm: xz payload needs liblzma, which is not linked"));
#endif
    }

    std::FILE *file_;
    std::uint64_t region_offset_;
    std::uint64_t region_bytes_;
    PayloadCompression kind_;
    std::uint64_t compressed_cursor_ = 0;   ///< bytes consumed from the region
    std::uint64_t compressed_limit_ = 0;    ///< region bytes that hold compressed data (gzip drops the trailer)
    std::uint64_t produced_ = 0;           ///< plaintext bytes produced so far
    std::uint32_t crc_ = 0;                ///< running CRC32 for gzip trailer checks
    bool input_done_ = false;
    bool finished_ = false;
    std::unique_ptr<codec::Decoder> decoder_;
    std::vector<std::uint8_t> plain_;
    std::size_t plain_pos_ = 0;
#ifdef AZ_HAVE_LZMA_XZ
    lzma_stream lzma_ = LZMA_STREAM_INIT;
    bool lzma_ready_ = false;
    std::array<std::uint8_t, AURORA_K_CHUNK_BYTES> xz_input_{};
#endif
};

/// @brief One cpio entry from the RPM payload.
struct Member {
    std::uint64_t offset = 0;  ///< plaintext offset of the payload
    std::uint64_t size = 0;
    std::uint64_t mtime = 0;
    std::uint32_t mode = 0;
    EntryKind kind = EntryKind::File;
    std::string name;
    std::string target;  ///< symlink target
};

/// @brief Reads exactly `bytes` from the stream, or reports truncation.
auto read_stream(PayloadStream &stream, std::uint8_t *out, std::size_t bytes) -> Result<void> {
    const std::span<std::uint8_t> target(out, bytes);
    std::size_t done = 0;
    while (done < bytes) {
        std::size_t got = 0;
        auto step = stream.read(target.subspan(done).data(), bytes - done, got);
        if (!step) {
            return step;
        }
        if (got == 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: payload ended early"));
        }
        done += got;
    }
    return Result<void>::success();
}

/// @brief Skip `bytes` of plaintext.
auto skip_stream(PayloadStream &stream, std::uint64_t bytes) -> Result<void> {
    std::array<std::uint8_t, AURORA_K_CHUNK_BYTES> scratch{};
    std::uint64_t left = bytes;
    while (left != 0) {
        const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(left, scratch.size()));
        std::size_t got = 0;
        auto step = stream.read(scratch.data(), want, got);
        if (!step) {
            return step;
        }
        if (got == 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: payload ended early"));
        }
        left -= got;
    }
    return Result<void>::success();
}

auto parse_hex8(std::span<const std::uint8_t> field, std::uint64_t &value) -> bool {
    value = 0;
    for (const std::uint8_t byte : field) {
        std::uint32_t digit = 0;
        if (byte >= '0' && byte <= '9') {
            digit = byte - '0';
        } else if (byte >= 'a' && byte <= 'f') {
            digit = byte - 'a' + 10;
        } else if (byte >= 'A' && byte <= 'F') {
            digit = byte - 'A' + 10;
        } else {
            return false;
        }
        value = (value << 4) | digit;
    }
    return true;
}

/// @brief Stored bytes of one cpio entry, decoded on demand.
class EntrySink final : public DecompressSink {
  public:
    EntrySink(std::FILE *file, std::uint64_t region_offset, std::uint64_t region_bytes,
              PayloadCompression compression, const Member &member)
        : stream_(file, region_offset, region_bytes, compression), size_(member.size), skip_(member.offset) {}

    auto init() -> Result<void> { return stream_.init(); }

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        got = 0;
        if (skip_ != 0) {
            auto skipped = skip_stream(stream_, skip_);
            if (!skipped) {
                return Result<void>::failure(skipped.error());
            }
            skip_ = 0;
        }
        if (delivered_ >= size_) {
            return Result<void>::success();
        }
        const std::uint64_t room = size_ - delivered_;
        const auto want_here = static_cast<std::size_t>(std::min<std::uint64_t>(want, room));
        auto step = stream_.read(out, want_here, got);
        if (!step) {
            return step;
        }
        delivered_ += got;
        return Result<void>::success();
    }

    auto finish() -> Result<void> override {
        if (delivered_ != size_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: entry shorter than declared"));
        }
        return Result<void>::success();
    }

    [[nodiscard]] auto bytes_done() const noexcept -> std::uint64_t override { return delivered_; }

  private:
    PayloadStream stream_;
    std::uint64_t size_;
    std::uint64_t skip_;
    std::uint64_t delivered_ = 0;
};

class RpmReader final : public IArchiveReader {
  public:
    explicit RpmReader(std::string path) : path_(std::move(path)) {}

    ~RpmReader() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    RpmReader(const RpmReader &) = delete;
    auto operator=(const RpmReader &) -> RpmReader & = delete;
    RpmReader(RpmReader &&) = delete;
    auto operator=(RpmReader &&) -> RpmReader & = delete;

    auto open() -> Result<void> {
        file_ = open_read_only(path_);
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "cannot open archive: " + path_, "check the path and read permission"));
        }
        if (seek_end(file_) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: cannot size the file"));
        }
        total_bytes_ = file_size(file_);
        if (total_bytes_ < AURORA_K_LEAD_BYTES + AURORA_K_HEADER_INTRO_BYTES) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: file too short"));
        }
        auto lead = read_lead();
        if (!lead) {
            return Result<void>::failure(lead.error());
        }
        const auto signature = read_header(AURORA_K_LEAD_BYTES, false);
        if (!signature) {
            return Result<void>::failure(signature.error());
        }
        const auto main = read_header(signature.value(), true);
        if (!main) {
            return Result<void>::failure(main.error());
        }
        payload_offset_ = main.value();
        if (payload_offset_ > total_bytes_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: payload offset out of range"));
        }
        payload_bytes_ = total_bytes_ - payload_offset_;
        compression_ = resolve_compression();
        if (compression_ == PayloadCompression::Xz && !has_xz()) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatUnsupported, "rpm: xz payload needs liblzma, which is not linked"));
        }
        PayloadStream stream(file_, payload_offset_, payload_bytes_, compression_);
        auto ready = stream.init();
        if (!ready) {
            return ready;
        }
        auto parsed = parse_cpio(stream);
        if (!parsed) {
            return Result<void>::failure(parsed.error());
        }
        ready_ = true;
        log::debug(log::Channel::Format, "rpm opened entries=" + std::to_string(members_.size()), 0);
        return Result<void>::success();
    }

    auto list() -> Result<std::vector<EntryInfo>> override {
        if (!ready_) {
            return Result<std::vector<EntryInfo>>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: archive not opened"));
        }
        std::vector<EntryInfo> out;
        out.reserve(members_.size());
        for (const Member &member : members_) {
            EntryInfo info;
            info.path = member.name;
            info.kind = member.kind;
            info.size = member.kind == EntryKind::Symlink ? 0 : static_cast<std::int64_t>(member.size);
            info.packed_size = -1;  // one compressed stream carries every member
            info.mtime = member.mtime;
            info.mode = member.mode & 0xFFFU;
            info.link_target = member.target;
            out.push_back(std::move(info));
        }
        return Result<std::vector<EntryInfo>>::success(std::move(out));
    }

    auto open_entry(std::size_t idx, const PasswordRef &password) -> Result<std::unique_ptr<DecompressSink>> override {
        static_cast<void>(password);  // RPM has no content encryption
        if (!ready_) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "rpm: archive not opened"));
        }
        if (idx >= members_.size()) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "rpm: entry index out of range"));
        }
        auto sink = std::make_unique<EntrySink>(file_, payload_offset_, payload_bytes_, compression_, members_[idx]);
        if (auto started = sink->init(); !started) {
            return Result<std::unique_ptr<DecompressSink>>::failure(started.error());
        }
        return Result<std::unique_ptr<DecompressSink>>::success(std::move(sink));
    }

    [[nodiscard]] auto meta() const -> Result<ArchiveMeta> override {
        if (!ready_) {
            return Result<ArchiveMeta>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: archive not opened"));
        }
        ArchiveMeta meta;
        meta.format = Format::Rpm;
        meta.entry_count = members_.size();
        std::uint64_t total = 0;
        for (const Member &member : members_) {
            if (member.kind == EntryKind::File) {
                total += member.size;  // links and directories carry no payload in the listing
            }
        }
        meta.total_size = static_cast<std::int64_t>(total);
        meta.packed_size = static_cast<std::int64_t>(payload_bytes_);
        return Result<ArchiveMeta>::success(meta);
    }

  private:
    auto read_lead() -> Result<void> {
        std::array<std::uint8_t, AURORA_K_LEAD_BYTES> lead{};
        if (!seek_or_fail(file_, 0) || !read_exact(file_, lead.data(), lead.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: lead unreadable"));
        }
        const std::span<const std::uint8_t> view(lead);
        if (std::memcmp(view.data(), AURORA_K_LEAD_MAGIC.data(), AURORA_K_LEAD_MAGIC.size()) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: lead magic missing"));
        }
        if (view[4] != 3 && view[4] != 4) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: unsupported lead version"));
        }
        const auto signature_type = static_cast<std::uint16_t>(view[78] | (view[79] << 8));
        if (signature_type == 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: lead carries no signature header"));
        }
        return Result<void>::success();
    }

    /// @brief Read one RPM header at `at`; optionally keep its tags.
    /// @return Offset just past the header, aligned to 8.
    auto read_header(std::uint64_t at, bool keep_tags) -> Result<std::uint64_t> {
        std::array<std::uint8_t, AURORA_K_HEADER_INTRO_BYTES> intro{};
        if (!seek_or_fail(file_, at) || !read_exact(file_, intro.data(), intro.size())) {
            return Result<std::uint64_t>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: header intro unreadable"));
        }
        const std::span<const std::uint8_t> view(intro);
        if (std::memcmp(view.data(), AURORA_K_HEADER_MAGIC.data(), AURORA_K_HEADER_MAGIC.size()) != 0) {
            return Result<std::uint64_t>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: header magic missing"));
        }
        const std::uint64_t index_count = read_be32(view.subspan(8).data());
        const std::uint64_t data_bytes = read_be32(view.subspan(12).data());
        const std::uint64_t indexes_at = at + AURORA_K_HEADER_INTRO_BYTES;
        const std::uint64_t data_at = indexes_at + (index_count * AURORA_K_INDEX_BYTES);
        const std::uint64_t end = data_at + data_bytes;
        if (data_at > total_bytes_ || end > total_bytes_) {
            return Result<std::uint64_t>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: header runs past the file"));
        }
        std::vector<std::uint8_t> indexes(static_cast<std::size_t>(index_count * AURORA_K_INDEX_BYTES));
        if (!indexes.empty() && (!seek_or_fail(file_, indexes_at) || !read_exact(file_, indexes.data(), indexes.size()))) {
            return Result<std::uint64_t>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: header index unreadable"));
        }
        std::vector<std::uint8_t> data(static_cast<std::size_t>(data_bytes));
        if (!data.empty() && (!seek_or_fail(file_, data_at) || !read_exact(file_, data.data(), data.size()))) {
            return Result<std::uint64_t>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: header data unreadable"));
        }
        if (keep_tags) {
            header_data_ = std::move(data);
            header_tags_.clear();
            const std::span<const std::uint8_t> index_view(indexes);
            for (std::uint64_t i = 0; i < index_count; ++i) {
                const auto base = static_cast<std::size_t>(i * AURORA_K_INDEX_BYTES);
                TagRef ref;
                ref.tag = read_be32(index_view.subspan(base).data());
                ref.type = read_be32(index_view.subspan(base + 4).data());
                ref.offset = read_be32(index_view.subspan(base + 8).data());
                ref.count = read_be32(index_view.subspan(base + 12).data());
                header_tags_.push_back(ref);
            }
        }
        return Result<std::uint64_t>::success(align8(end));
    }

    /// @brief String tag value, empty when absent.
    [[nodiscard]] auto tag_string(std::uint32_t tag) const -> std::string {
        for (const TagRef &ref : header_tags_) {
            if (ref.tag != tag) {
                continue;
            }
            if (ref.type != AURORA_K_TYPE_STRING || ref.offset >= header_data_.size()) {
                return {};
            }
            const std::span<const std::uint8_t> data(header_data_);
            const auto tail = data.subspan(ref.offset);
            const auto end = std::find(tail.begin(), tail.end(), static_cast<std::uint8_t>(0));
            std::string value(tail.begin(), end);
            return value;
        }
        return {};
    }

    auto resolve_compression() -> PayloadCompression {
        const std::string declared = tag_string(AURORA_K_TAG_PAYLOAD_COMPRESSOR);
        if (declared == "gzip" || declared == "gz") {
            return PayloadCompression::Gzip;
        }
        if (declared == "bzip2" || declared == "bz2") {
            return PayloadCompression::Bzip2;
        }
        if (declared == "zstd") {
            return PayloadCompression::Zstd;
        }
        if (declared == "xz") {
            return PayloadCompression::Xz;
        }
        if (declared.empty() || declared == "uncompressed" || declared == "none") {
            // Old packages (or a hand-built header) may leave the tag out: sniff instead.
            std::array<std::uint8_t, 6> magic{};
            const auto want = static_cast<std::size_t>(
                std::min<std::uint64_t>(magic.size(), payload_bytes_));
            if (want != 0 && (!seek_or_fail(file_, payload_offset_) || !read_exact(file_, magic.data(), want))) {
                return PayloadCompression::Raw;
            }
            const std::span<const std::uint8_t> view(magic.data(), want);
            if (view.size() >= 2 && view[0] == 0x1F && view[1] == 0x8B) {
                return PayloadCompression::Gzip;
            }
            if (view.size() >= 6 && view[0] == 0xFD && view[1] == 0x37 && view[2] == 0x7A) {
                return PayloadCompression::Xz;
            }
            if (view.size() >= 4 && view[0] == 0x28 && view[1] == 0xB5 && view[2] == 0x2F && view[3] == 0xFD) {
                return PayloadCompression::Zstd;
            }
            if (view.size() >= 3 && view[0] == 'B' && view[1] == 'Z' && view[2] == 'h') {
                return PayloadCompression::Bzip2;
            }
            return PayloadCompression::Raw;
        }
        return PayloadCompression::Raw;  // unknown slug: cpio parse will reject the bytes
    }

    static auto has_xz() -> bool {
#ifdef AZ_HAVE_LZMA_XZ
        return true;
#else
        return false;
#endif
    }

    auto parse_cpio(PayloadStream &stream) -> Result<void> {
        std::uint64_t position = 0;
        for (;;) {
            std::array<std::uint8_t, AURORA_K_CPIO_HEADER_BYTES> header{};
            auto header_step = read_stream(stream, header.data(), header.size());
            if (!header_step) {
                return header_step;
            }
            position += header.size();
            const std::span<const std::uint8_t> view(header);
            if (std::memcmp(view.data(), "070701", 6) != 0 && std::memcmp(view.data(), "070702", 6) != 0) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: cpio magic missing"));
            }
            std::array<std::uint64_t, 13> fields{};
            const std::span<std::uint64_t> field_view(fields);
            for (std::size_t i = 0; i < fields.size(); ++i) {
                if (!parse_hex8(view.subspan((i * 8) + 6, 8), field_view[i])) {
                    return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: cpio field is not hexadecimal"));
                }
            }
            const std::uint64_t mode = fields[1];
            const std::uint64_t mtime = fields[5];
            const std::uint64_t size = fields[6];
            const std::uint64_t name_bytes = fields[11];
            if (name_bytes == 0 || name_bytes > AURORA_K_MAX_NAME_BYTES) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "rpm: cpio name length out of range"));
            }
            std::vector<std::uint8_t> raw_name(static_cast<std::size_t>(name_bytes));
            auto name_step = read_stream(stream, raw_name.data(), raw_name.size());
            if (!name_step) {
                return name_step;
            }
            position += raw_name.size();
            const std::uint64_t name_padding = (4 - (position % 4)) % 4;
            if (name_padding != 0) {
                auto skipped = skip_stream(stream, name_padding);
                if (!skipped) {
                    return skipped;
                }
                position += name_padding;
            }
            const std::span<const std::uint8_t> name_view(raw_name);
            const auto nul = std::find(name_view.begin(), name_view.end(), static_cast<std::uint8_t>(0));
            std::string name(name_view.begin(), nul);
            if (name == "TRAILER!!!") {
                break;
            }
            Member member;
            member.offset = position;
            member.size = size;
            member.mtime = mtime;
            member.mode = static_cast<std::uint32_t>(mode);
            switch (static_cast<std::uint32_t>(mode) & AURORA_K_MODE_TYPE_MASK) {
                case AURORA_K_MODE_DIRECTORY:
                    member.kind = EntryKind::Directory;
                    break;
                case AURORA_K_MODE_SYMLINK:
                    member.kind = EntryKind::Symlink;
                    break;
                case AURORA_K_MODE_REGULAR:
                    member.kind = EntryKind::File;
                    break;
                default:
                    member.kind = EntryKind::Other;
                    break;
            }
            if (member.kind == EntryKind::Symlink && size <= AURORA_K_CPIO_NAME_BYTES) {
                std::vector<std::uint8_t> target(static_cast<std::size_t>(size));
                auto target_step = read_stream(stream, target.data(), target.size());
                if (!target_step) {
                    return target_step;
                }
                const std::span<const std::uint8_t> target_view(target);
                // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): 链接目标是原样字节，按 char 视图交给 std::string
                member.target.assign(reinterpret_cast<const char *>(target_view.data()), target_view.size());
                position += size;
            } else {
                auto skipped = skip_stream(stream, size);
                if (!skipped) {
                    return skipped;
                }
                position += size;
            }
            const std::uint64_t data_padding = (4 - (size % 4)) % 4;
            if (data_padding != 0) {
                auto skipped = skip_stream(stream, data_padding);
                if (!skipped) {
                    return skipped;
                }
                position += data_padding;
            }
            member.name = normalize_name(name);
            if (member.name.empty()) {
                continue;  // the "." root entry is not a member users extract
            }
            members_.push_back(std::move(member));
        }
        return Result<void>::success();
    }

    static auto normalize_name(const std::string &name) -> std::string {
        std::string out = name;
        while (out.starts_with("./")) {
            out.erase(0, 2);
        }
        while (out.size() > 1 && out.ends_with('/')) {
            out.pop_back();
        }
        if (out == ".") {
            return {};
        }
        return out;
    }

    struct TagRef {
        std::uint32_t tag = 0;
        std::uint32_t type = 0;
        std::uint32_t offset = 0;
        std::uint32_t count = 0;
    };

    std::string path_;
    std::FILE *file_ = nullptr;
    std::uint64_t total_bytes_ = 0;
    std::uint64_t payload_offset_ = 0;
    std::uint64_t payload_bytes_ = 0;
    PayloadCompression compression_ = PayloadCompression::Raw;
    std::vector<TagRef> header_tags_;
    std::vector<std::uint8_t> header_data_;
    std::vector<Member> members_;
    bool ready_ = false;
};

auto open_rpm(const OpenOptions &options) -> Result<std::unique_ptr<IArchiveReader>> {
    auto reader = std::make_unique<RpmReader>(options.path);
    if (auto opened = reader->open(); !opened) {
        return Result<std::unique_ptr<IArchiveReader>>::failure(opened.error());
    }
    return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
}

}  // namespace

void register_container() {
    if (auto reg = FormatRegistry::instance().register_reader(Format::Rpm, open_rpm); !reg) {
        log::error(log::Channel::Format, "rpm reader registration rejected: " + reg.error().message);
    }
}

}  // namespace az::format::rpm
