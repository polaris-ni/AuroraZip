/// @file src/core/format/chm.cpp
/// @brief Microsoft compiled HTML Help (ITSS/ITSF) reader (TASK.md T1.6, FR-FMT-05).
///
/// The container structure is product code: the ITSF header, the ITSP directory header,
/// the PMGL/PMGI directory chunks and the ITSS content units are parsed here. Only the
/// payload bytes go through a decoder: MSCompressed content is one LZX stream
/// (src/core/format/lzx_decoder) cut into 32 KiB frames, and the LZXC control data
/// declares how often the stream restarts (the "reset interval").
///
/// What this reader supports, and what it refuses honestly:
///  - ITSF v2 and v3 headers; both carry the same directory/data split we need;
///  - uncompressed entries (space 0) read straight out of the data section;
///  - MSCompressed entries (space 1) through LZX, window 2^15..2^21, with LZXC v1/v2
///    control data and the reset table driving frame boundaries;
///  - a CHM with no LZXC units at all (uncompressed-only help files) lists and extracts
///    its space-0 entries; a space-1 entry then reports format-unsupported;
///  - anything else (LZX DELTA windows, a reset table whose block size is not 32 KiB, a
///    damaged directory) is refused with a specific error rather than guessed at.
///
/// What is deliberately not exposed: the `::DataSpace/...` namespace holds ITSS internals
/// (the content stream, its control data and reset table), not user files, so those
/// entries are filtered out of `list()`. Everything else the directory names is listed
/// with its leading '/' removed, because the engine path model is relative (I-5).
///
/// E8 (x86 CALL) reversal: CHM's LZX stream is restarted at every reset point, so the
/// reader builds a fresh decoder per segment and hands it the absolute output offset;
/// `lzx::Decoder`'s `output_base` exists for exactly this.

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "az/format/registry.h"
#include "az/io/path.h"
#include "az/logger.h"

#include "lzx_decoder.h"

namespace az::format::chm {
namespace {

constexpr std::size_t K_ITSF_V2_BYTES = 0x58;
constexpr std::size_t K_ITSF_V3_BYTES = 0x60;
constexpr std::size_t K_ITSP_BYTES = 0x54;
constexpr std::size_t K_PMGL_HEADER_BYTES = 0x14;
constexpr std::size_t K_LZXC_MIN_BYTES = 0x18;
constexpr std::size_t K_LZXC_V2_BYTES = 0x1C;
constexpr std::size_t K_RESET_TABLE_BYTES = 0x28;
constexpr std::uint64_t K_FRAME_BYTES = 32768;
constexpr std::size_t K_MAX_NAME_BYTES = 4096;
constexpr std::size_t K_REFILL_BYTES = 65536;

constexpr std::uint32_t K_SPACE_UNCOMPRESSED = 0;
constexpr std::uint32_t K_SPACE_COMPRESSED = 1;

constexpr std::array<std::uint8_t, 4> K_ITSF_SIGNATURE = {'I', 'T', 'S', 'F'};
constexpr std::array<std::uint8_t, 4> K_ITSP_SIGNATURE = {'I', 'T', 'S', 'P'};
constexpr std::array<std::uint8_t, 4> K_PMGL_SIGNATURE = {'P', 'M', 'G', 'L'};
constexpr std::array<std::uint8_t, 4> K_LZXC_SIGNATURE = {'L', 'Z', 'X', 'C'};

/// ITSS names for the three units the MSCompressed transform reads.
constexpr const char K_UNIT_CONTENT[] = "::DataSpace/Storage/MSCompressed/Content";
constexpr const char K_UNIT_CONTROL[] = "::DataSpace/Storage/MSCompressed/ControlData";
constexpr const char K_UNIT_RESET[] =
    "::DataSpace/Storage/MSCompressed/Transform/{7FC28940-9D31-11D0-9B27-00A0C91E9C7C}/InstanceData/ResetTable";

std::uint16_t read_u16(const std::uint8_t *p) {
    const std::span<const std::uint8_t> bytes(p, 2);
    return static_cast<std::uint16_t>(bytes[0] | (bytes[1] << 8));
}

std::uint32_t read_u32(const std::uint8_t *p) {
    const std::span<const std::uint8_t> bytes(p, 4);
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
           (static_cast<std::uint32_t>(bytes[2]) << 16) | (static_cast<std::uint32_t>(bytes[3]) << 24);
}

std::uint64_t read_u64(const std::uint8_t *p) {
    return static_cast<std::uint64_t>(read_u32(p)) | (static_cast<std::uint64_t>(read_u32(p + 4)) << 32);
}

int seek_to(std::FILE *file, std::uint64_t pos) {
#ifdef _WIN32
    return _fseeki64(file, static_cast<std::int64_t>(pos), SEEK_SET);
#else
    return fseeko(file, static_cast<off_t>(pos), SEEK_SET);
#endif
}

auto seek_or_fail(std::FILE *file, std::uint64_t pos) -> bool { return seek_to(file, pos) == 0; }

int seek_end(std::FILE *file) {
#ifdef _WIN32
    return _fseeki64(file, 0, SEEK_END);
#else
    return fseeko(file, 0, SEEK_END);
#endif
}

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

auto equals_ignore_case(const std::string &left, const std::string &right) -> bool {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t i = 0; i < left.size(); ++i) {
        const auto a = static_cast<unsigned char>(left[i]);
        const auto b = static_cast<unsigned char>(right[i]);
        if (std::tolower(a) != std::tolower(b)) {
            return false;
        }
    }
    return true;
}

/// @brief log2 of a power of two, or -1 when `value` is not one.
auto exact_log2(std::uint64_t value) noexcept -> int {
    if (value == 0) {
        return -1;
    }
    int bits = 0;
    while (value > 1) {
        if ((value & 1U) != 0) {
            return -1;
        }
        value >>= 1;
        ++bits;
    }
    return bits;
}

/// @brief One directory record as stored in PMGL.
struct RawEntry {
    std::string name;
    std::uint32_t space = 0;
    std::uint64_t start = 0;
    std::uint64_t length = 0;
};

/// @brief One entry `list()` will expose.
struct Member {
    std::string path;
    std::uint32_t space = 0;
    std::uint64_t start = 0;
    std::uint64_t length = 0;
    EntryKind kind = EntryKind::File;
};

/// @brief Random-access view of the decoded MSCompressed content stream.
///
/// LZX restarts at every reset point, so a read at frame N is answered by starting a
/// decoder at the beginning of N's reset segment and decoding forward. Sequential access
/// (the normal extraction pattern) keeps the live decoder and only advances one frame.
class Content {
  public:
    Content(std::FILE *file, std::uint64_t stream_start, std::uint64_t compressed_len, std::vector<std::uint64_t> frame_offsets,
            std::uint64_t uncompressed_len, int window_bits, std::uint32_t reset_frames)
        : file_(file),
          stream_start_(stream_start),
          compressed_len_(compressed_len),
          frame_offsets_(std::move(frame_offsets)),
          uncompressed_len_(uncompressed_len),
          window_bits_(window_bits),
          reset_frames_(reset_frames == 0 ? 1 : reset_frames) {}

    auto read(std::uint64_t offset, std::span<std::uint8_t> out) -> Result<void> {
        if (offset > uncompressed_len_ || out.size() > uncompressed_len_ - offset) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt, "chm: entry runs past the decompressed content"));
        }
        std::size_t done = 0;
        while (done < out.size()) {
            const std::uint64_t absolute = offset + done;
            const auto frame = static_cast<std::uint32_t>(absolute / K_FRAME_BYTES);
            auto ready = ensure_frame(frame);
            if (!ready) {
                return ready;
            }
            const auto in_frame = static_cast<std::size_t>(absolute % K_FRAME_BYTES);
            const std::size_t take = std::min(out.size() - done, frame_.size() - in_frame);
            std::memcpy(out.data() + done, frame_.data() + in_frame, take);
            done += take;
        }
        return Result<void>::success();
    }

    /// @brief Decoded bytes in this stream.
    [[nodiscard]] auto uncompressed_bytes() const noexcept -> std::uint64_t { return uncompressed_len_; }

  private:
    /// @brief Size of frame `index`; only the last frame may be short.
    [[nodiscard]] auto frame_bytes(std::uint32_t index) const -> std::size_t {
        const std::uint64_t start = static_cast<std::uint64_t>(index) * K_FRAME_BYTES;
        const std::uint64_t left = uncompressed_len_ - start;
        return static_cast<std::size_t>(std::min<std::uint64_t>(K_FRAME_BYTES, left));
    }

    /// @brief Have frame `index` decoded in `frame_`.
    auto ensure_frame(std::uint32_t index) -> Result<void> {
        if (have_frame_ && current_ == index) {
            return Result<void>::success();
        }
        if (index >= frame_offsets_.size()) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: frame index past the reset table"));
        }
        // Reuse the live decoder only while the next frame it would produce is inside
        // the same reset run; a reset point starts a fresh LZX stream header, so the
        // decoder must be rebuilt there.
        const bool at_reset = (next_frame_ % reset_frames_) == 0;
        if (index < next_frame_ || (at_reset && decoder_frame_ != next_frame_)) {
            auto started = start_segment(index - (index % reset_frames_));
            if (!started) {
                return started;
            }
        }
        while (next_frame_ <= index) {
            const std::uint32_t frame = next_frame_;
            if ((frame % reset_frames_) == 0 && (!decoder_ || decoder_frame_ != frame)) {
                auto started = start_segment(frame);
                if (!started) {
                    return started;
                }
            }
            const std::size_t bytes = frame_bytes(next_frame_);
            frame_.assign(bytes, 0);
            auto decoded = decoder_->decode_frame(frame_);
            if (!decoded) {
                return decoded;
            }
            ++next_frame_;
        }
        current_ = index;
        have_frame_ = true;
        return Result<void>::success();
    }

    /// @brief Point a fresh decoder at `segment` (a frame index, first frame of a reset run).
    auto start_segment(std::uint32_t segment) -> Result<void> {
        feed_pos_ = frame_offsets_[segment];
        feed_end_ = compressed_len_;
        decoder_ = std::make_unique<lzx::Decoder>(
            window_bits_, [this] { return refill(); }, static_cast<std::uint64_t>(segment) * K_FRAME_BYTES);
        decoder_frame_ = segment;
        next_frame_ = segment;
        current_ = segment;
        have_frame_ = false;
        return Result<void>::success();
    }

    /// @brief Hand the decoder the next slice of the compressed stream.
    auto refill() -> Result<void> {
        if (feed_pos_ >= feed_end_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: LZX stream ended early"));
        }
        const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(K_REFILL_BYTES, feed_end_ - feed_pos_));
        buffer_.resize(want);
        if (!seek_or_fail(file_, stream_start_ + feed_pos_) || !read_exact(file_, buffer_.data(), want)) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: content stream unreadable"));
        }
        feed_pos_ += want;
        decoder_->feed(buffer_.data(), want);
        return Result<void>::success();
    }

    std::FILE *file_;
    std::uint64_t stream_start_;      ///< absolute file offset of compressed byte 0
    std::uint64_t compressed_len_;    ///< stored bytes in the content unit
    std::vector<std::uint64_t> frame_offsets_;  ///< per-frame start, plus end-of-stream
    std::uint64_t uncompressed_len_;  ///< decoded bytes
    int window_bits_;
    std::uint32_t reset_frames_;      ///< frames between decoder restarts (LZXC)

    std::unique_ptr<lzx::Decoder> decoder_;
    std::uint32_t decoder_frame_ = 0;  ///< first frame `decoder_` produces (its reset segment)
    std::uint32_t next_frame_ = 0;    ///< frame `decoder_` will produce next
    std::uint32_t current_ = 0;       ///< frame currently in `frame_`
    bool have_frame_ = false;
    std::vector<std::uint8_t> frame_;
    std::uint64_t feed_pos_ = 0;
    std::uint64_t feed_end_ = 0;
    std::vector<std::uint8_t> buffer_;
};

/// @brief Delivers one entry, either from the data section or the LZX content stream.
class ChmSink final : public DecompressSink {
  public:
    ChmSink(std::FILE *file, std::uint64_t data_offset, std::shared_ptr<Content> content, std::uint32_t space,
            std::uint64_t start, std::uint64_t length)
        : file_(file), data_offset_(data_offset), content_(std::move(content)), space_(space), start_(start), length_(length) {}

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        got = 0;
        if (delivered_ >= length_) {
            return Result<void>::success();
        }
        const std::size_t take = static_cast<std::size_t>(
            std::min<std::uint64_t>(static_cast<std::uint64_t>(want), length_ - delivered_));
        const std::span<std::uint8_t> target(out, take);
        if (space_ == K_SPACE_COMPRESSED) {
            auto read = content_->read(start_ + delivered_, target);
            if (!read) {
                return read;
            }
        } else {
            if (!seek_or_fail(file_, data_offset_ + start_ + delivered_) || !read_exact(file_, target.data(), take)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: entry payload unreadable"));
            }
        }
        delivered_ += take;
        got = take;
        return Result<void>::success();
    }

    auto finish() -> Result<void> override {
        if (delivered_ != length_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: entry shorter than declared",
                                                     "declared " + std::to_string(length_) + ", got " +
                                                         std::to_string(delivered_)));
        }
        return Result<void>::success();
    }

    [[nodiscard]] auto bytes_done() const noexcept -> std::uint64_t override { return delivered_; }

  private:
    std::FILE *file_;
    std::uint64_t data_offset_;
    std::shared_ptr<Content> content_;
    std::uint32_t space_;
    std::uint64_t start_;
    std::uint64_t length_;
    std::uint64_t delivered_ = 0;
};

class ChmReader final : public IArchiveReader {
  public:
    explicit ChmReader(std::string path) : path_(std::move(path)) {}

    ~ChmReader() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    ChmReader(const ChmReader &) = delete;
    auto operator=(const ChmReader &) -> ChmReader & = delete;
    ChmReader(ChmReader &&) = delete;
    auto operator=(ChmReader &&) -> ChmReader & = delete;

    auto open() -> Result<void> {
        file_ = open_read_only(path_);
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "cannot open archive: " + path_, "check the path and read permission"));
        }
        if (seek_end(file_) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: cannot size the file"));
        }
        total_bytes_ = file_size(file_);
        if (total_bytes_ < K_ITSF_V2_BYTES) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: file shorter than its header"));
        }
        auto header = parse_itsf();
        if (!header) {
            return Result<void>::failure(header.error());
        }
        auto directory = parse_directory();
        if (!directory) {
            return Result<void>::failure(directory.error());
        }
        auto transform = parse_transform();
        if (!transform) {
            return Result<void>::failure(transform.error());
        }
        build_members();
        ready_ = true;
        log::debug(log::Channel::Format,
                   "chm opened entries=" + std::to_string(members_.size()) +
                       (content_ ? " compressed" : " stored-only"),
                   0);
        return Result<void>::success();
    }

    auto list() -> Result<std::vector<EntryInfo>> override {
        if (!ready_) {
            return Result<std::vector<EntryInfo>>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: archive not opened"));
        }
        std::vector<EntryInfo> out;
        out.reserve(members_.size());
        for (const Member &member : members_) {
            EntryInfo info;
            info.path = member.path;
            info.kind = member.kind;
            info.size = member.kind == EntryKind::Directory ? 0 : static_cast<std::int64_t>(member.length);
            info.packed_size = -1;  // CHM packs the whole content stream, not per entry
            info.name_utf8 = true;  // ITSS stores directory names as UTF-8
            out.push_back(std::move(info));
        }
        return Result<std::vector<EntryInfo>>::success(std::move(out));
    }

    auto open_entry(std::size_t idx, const PasswordRef &password) -> Result<std::unique_ptr<DecompressSink>> override {
        static_cast<void>(password);  // CHM has no content encryption
        if (!ready_) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "chm: archive not opened"));
        }
        if (idx >= members_.size()) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "chm: entry index out of range"));
        }
        const Member &member = members_[idx];
        if (member.space == K_SPACE_COMPRESSED && !content_) {
            return Result<std::unique_ptr<DecompressSink>>::failure(make_error(
                AzErrorCode::FormatUnsupported, "chm: entry lives in the compressed section but this file has no LZXC units",
                "uncompressed-only help files can still list and extract their stored entries"));
        }
        return Result<std::unique_ptr<DecompressSink>>::success(
            std::make_unique<ChmSink>(file_, data_offset_, content_, member.space, member.start, member.length));
    }

    [[nodiscard]] auto meta() const -> Result<ArchiveMeta> override {
        if (!ready_) {
            return Result<ArchiveMeta>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: archive not opened"));
        }
        ArchiveMeta meta;
        meta.format = Format::Chm;
        meta.entry_count = members_.size();
        std::uint64_t total = 0;
        for (const Member &member : members_) {
            total += member.length;
        }
        meta.total_size = static_cast<std::int64_t>(total);
        meta.packed_size = static_cast<std::int64_t>(total_bytes_);
        return Result<ArchiveMeta>::success(meta);
    }

  private:
    /// @brief ITSF header: directory and data section split.
    auto parse_itsf() -> Result<void> {
        std::array<std::uint8_t, K_ITSF_V3_BYTES> buffer{};
        if (!seek_or_fail(file_, 0) || !read_exact(file_, buffer.data(), buffer.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: header unreadable"));
        }
        const std::span<const std::uint8_t> view(buffer);
        if (std::memcmp(view.data(), K_ITSF_SIGNATURE.data(), K_ITSF_SIGNATURE.size()) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: ITSF signature missing"));
        }
        version_ = read_u32(view.subspan(4).data());
        const std::uint32_t header_len = read_u32(view.subspan(8).data());
        if (version_ != 2 && version_ != 3) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                     "chm: unknown ITSF version " + std::to_string(version_),
                                                     "version 2 and 3 are the ITSS layouts this reader knows"));
        }
        const std::size_t needed = version_ == 2 ? K_ITSF_V2_BYTES : K_ITSF_V3_BYTES;
        if (header_len < needed) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: declared ITSF header is too short"));
        }
        dir_offset_ = read_u64(view.subspan(0x48).data());
        dir_len_ = read_u64(view.subspan(0x50).data());
        data_offset_ = version_ == 3 ? read_u64(view.subspan(0x58).data()) : dir_offset_ + dir_len_;
        if (dir_offset_ < header_len || dir_offset_ > total_bytes_ || dir_len_ > total_bytes_ - dir_offset_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: directory section is out of range"));
        }
        if (data_offset_ > total_bytes_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: data section starts past the file"));
        }
        return Result<void>::success();
    }

    /// @brief ITSP header plus the PMGL chunk chain.
    auto parse_directory() -> Result<void> {
        std::array<std::uint8_t, K_ITSP_BYTES> buffer{};
        if (!seek_or_fail(file_, dir_offset_) || !read_exact(file_, buffer.data(), buffer.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: directory header unreadable"));
        }
        const std::span<const std::uint8_t> view(buffer);
        if (std::memcmp(view.data(), K_ITSP_SIGNATURE.data(), K_ITSP_SIGNATURE.size()) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: ITSP signature missing"));
        }
        if (read_u32(view.subspan(4).data()) != 1) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "chm: unknown ITSP version"));
        }
        const std::uint32_t header_len = read_u32(view.subspan(8).data());
        if (header_len != K_ITSP_BYTES) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: declared ITSP header is not 0x54 bytes"));
        }
        block_len_ = read_u32(view.subspan(0x10).data());
        index_root_ = static_cast<std::int32_t>(read_u32(view.subspan(0x1C).data()));
        index_head_ = static_cast<std::int32_t>(read_u32(view.subspan(0x20).data()));
        if (block_len_ < K_PMGL_HEADER_BYTES || block_len_ > (std::size_t{1} << 20) || (block_len_ % 512) != 0) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt, "chm: unsupported directory block size " + std::to_string(block_len_)));
        }
        if (dir_len_ < header_len) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: directory section shorter than its header"));
        }
        chunks_base_ = dir_offset_ + header_len;
        chunks_len_ = dir_len_ - header_len;
        chunk_count_ = static_cast<std::int32_t>(chunks_len_ / block_len_);
        if (chunk_count_ <= 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: directory has no chunks"));
        }
        if (index_head_ < 0 || index_head_ >= chunk_count_) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt,
                           "chm: directory head " + std::to_string(index_head_) + " is outside the " +
                               std::to_string(chunk_count_) + " chunks"));
        }
        if (index_root_ >= chunk_count_) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt,
                           "chm: directory root " + std::to_string(index_root_) + " is outside the " +
                               std::to_string(chunk_count_) + " chunks"));
        }
        std::int32_t cursor = index_head_;
        std::int32_t visited = 0;
        while (cursor >= 0) {
            if (cursor >= chunk_count_ || visited > chunk_count_) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: directory chunk chain loops"));
            }
            auto parsed = parse_pmgl(cursor);
            if (!parsed) {
                return parsed;
            }
            const std::uint64_t at = chunks_base_ + (static_cast<std::uint64_t>(cursor) * block_len_) + 0x10;
            std::array<std::uint8_t, 4> next{};
            if (!seek_or_fail(file_, at) || !read_exact(file_, next.data(), next.size())) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: directory link unreadable"));
            }
            cursor = static_cast<std::int32_t>(read_u32(next.data()));
            ++visited;
        }
        if (raw_entries_.empty()) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: directory holds no entries"));
        }
        return Result<void>::success();
    }

    /// @brief Read one PMGL leaf chunk and append its entries.
    auto parse_pmgl(std::int32_t index) -> Result<void> {
        const std::uint64_t at = chunks_base_ + (static_cast<std::uint64_t>(index) * block_len_);
        if (at + block_len_ > chunks_base_ + chunks_len_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: directory chunk runs past the section"));
        }
        std::vector<std::uint8_t> chunk(block_len_);
        if (!seek_or_fail(file_, at) || !read_exact(file_, chunk.data(), chunk.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: directory chunk unreadable"));
        }
        const std::span<const std::uint8_t> view(chunk);
        if (std::memcmp(view.data(), K_PMGL_SIGNATURE.data(), K_PMGL_SIGNATURE.size()) == 0) {
            const std::uint32_t free_space = read_u32(view.subspan(4).data());
            if (free_space > block_len_ - K_PMGL_HEADER_BYTES) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: directory chunk claims too much free space"));
            }
            const std::size_t end = block_len_ - free_space;
            std::size_t pos = K_PMGL_HEADER_BYTES;
            while (pos < end) {
                auto entry = parse_pmgl_entry(view, pos, end);
                if (!entry) {
                    return Result<void>::failure(entry.error());
                }
                pos = entry.value();
            }
            return Result<void>::success();
        }
        // PMGI branch chunks only matter for point lookups; listing walks the leaves.
        if (std::memcmp(view.data(), "PMGI", 4) == 0) {
            return Result<void>::success();
        }
        return Result<void>::failure(
            make_error(AzErrorCode::FormatCorrupt, "chm: directory chunk " + std::to_string(index) + " has no PMGL signature"));
    }

    /// @brief Parse one PMGL entry at `pos`; returns the position after it.
    auto parse_pmgl_entry(std::span<const std::uint8_t> chunk, std::size_t pos, std::size_t end)
        -> Result<std::size_t> {
        auto name_field = read_cword(chunk, pos, end);
        if (!name_field) {
            return Result<std::size_t>::failure(name_field.error());
        }
        const std::uint64_t name_len = name_field.value().first;
        pos = name_field.value().second;
        if (name_len > K_MAX_NAME_BYTES || pos + name_len > end) {
            return Result<std::size_t>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: directory name runs past its chunk"));
        }
        RawEntry entry;
        entry.name.assign(reinterpret_cast<const char *>(chunk.data() + pos), static_cast<std::size_t>(name_len));
        pos += static_cast<std::size_t>(name_len);
        auto space = read_cword(chunk, pos, end);
        if (!space) {
            return Result<std::size_t>::failure(space.error());
        }
        pos = space.value().second;
        if (space.value().first > K_SPACE_COMPRESSED) {
            return Result<std::size_t>::failure(make_error(
                AzErrorCode::FormatCorrupt, "chm: directory entry names an unknown space " + std::to_string(space.value().first)));
        }
        entry.space = static_cast<std::uint32_t>(space.value().first);
        auto start = read_cword(chunk, pos, end);
        if (!start) {
            return Result<std::size_t>::failure(start.error());
        }
        pos = start.value().second;
        entry.start = start.value().first;
        auto length = read_cword(chunk, pos, end);
        if (!length) {
            return Result<std::size_t>::failure(length.error());
        }
        pos = length.value().second;
        entry.length = length.value().first;
        raw_entries_.push_back(std::move(entry));
        return Result<std::size_t>::success(pos);
    }

    /// @brief Compressed dword used by the directory: 7-bit groups, high bit continues.
    static auto read_cword(std::span<const std::uint8_t> chunk, std::size_t pos, std::size_t end)
        -> Result<std::pair<std::uint64_t, std::size_t>> {
        std::uint64_t accum = 0;
        while (true) {
            if (pos >= end) {
                return Result<std::pair<std::uint64_t, std::size_t>>::failure(
                    make_error(AzErrorCode::FormatCorrupt, "chm: directory dword runs past its chunk"));
            }
            const std::uint8_t byte = chunk[pos++];
            if (byte < 0x80) {
                return Result<std::pair<std::uint64_t, std::size_t>>::success({(accum << 7) + byte, pos});
            }
            accum = (accum << 7) + (byte & 0x7F);
            if (accum > (std::uint64_t{1} << 56)) {
                return Result<std::pair<std::uint64_t, std::size_t>>::failure(
                    make_error(AzErrorCode::FormatCorrupt, "chm: directory dword is absurdly long"));
            }
        }
    }

    /// @brief Find one unit by its ITSS name (case-insensitive, like the reference reader).
    [[nodiscard]] auto find_unit(const char *name) const -> const RawEntry * {
        const std::string wanted(name);
        for (const RawEntry &entry : raw_entries_) {
            if (entry.space == K_SPACE_UNCOMPRESSED && equals_ignore_case(entry.name, wanted)) {
                return &entry;
            }
        }
        return nullptr;
    }

    /// @brief Read `bytes` from the uncompressed data section.
    auto read_data(std::uint64_t start, std::span<std::uint8_t> out) -> Result<void> {
        if (start > total_bytes_ - data_offset_ || out.size() > total_bytes_ - data_offset_ - start) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: data section read is out of range"));
        }
        if (!seek_or_fail(file_, data_offset_ + start) || !read_exact(file_, out.data(), out.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: data section unreadable"));
        }
        return Result<void>::success();
    }

    /// @brief LZXC control data + reset table → Content, when the file is compressed.
    auto parse_transform() -> Result<void> {
        const RawEntry *content_unit = find_unit(K_UNIT_CONTENT);
        const RawEntry *control_unit = find_unit(K_UNIT_CONTROL);
        const RawEntry *reset_unit = find_unit(K_UNIT_RESET);
        if (content_unit == nullptr || control_unit == nullptr || reset_unit == nullptr) {
            // Uncompressed-only help file: legal, and the stored entries still read.
            return Result<void>::success();
        }
        if (control_unit->length < K_LZXC_MIN_BYTES) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: LZXC control data is truncated"));
        }
        std::array<std::uint8_t, K_LZXC_V2_BYTES> control{};
        const std::size_t control_bytes =
            static_cast<std::size_t>(std::min<std::uint64_t>(control_unit->length, control.size()));
        auto got_control = read_data(control_unit->start, std::span<std::uint8_t>(control.data(), control_bytes));
        if (!got_control) {
            return got_control;
        }
        const std::span<const std::uint8_t> control_view(control.data(), control_bytes);
        if (std::memcmp(control_view.data() + 4, K_LZXC_SIGNATURE.data(), K_LZXC_SIGNATURE.size()) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: LZXC signature missing"));
        }
        const std::uint32_t control_version = read_u32(control_view.subspan(8).data());
        std::uint64_t reset_bytes = read_u32(control_view.subspan(0x0C).data());
        std::uint64_t window_bytes = read_u32(control_view.subspan(0x10).data());
        const std::uint32_t windows_per_reset = read_u32(control_view.subspan(0x14).data());
        if (control_version == 2) {
            reset_bytes *= 0x8000;
            window_bytes *= 0x8000;
        } else if (control_version != 1) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                     "chm: unknown LZXC control data version " + std::to_string(control_version),
                                                     "versions 1 and 2 are the only ones the LZXC transform defines"));
        }
        if (window_bytes == 0 || reset_bytes == 0 || (window_bytes % 2) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: LZXC window or reset interval is zero"));
        }
        if ((reset_bytes % (window_bytes / 2)) != 0) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt, "chm: reset interval is not a multiple of half the window"));
        }
        const std::uint64_t half_window = window_bytes / 2;
        const std::uint64_t reset_frames = (reset_bytes / half_window) * std::max<std::uint32_t>(windows_per_reset, 1);
        if (reset_frames == 0 || reset_frames > 0x100000) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt, "chm: reset interval of " + std::to_string(reset_frames) + " frames is unusable"));
        }
        int window_bits = exact_log2(window_bytes);
        if (window_bits < 15 || window_bits > 21) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                     "chm: LZX window of " + std::to_string(window_bytes) + " bytes is not supported",
                                                     "LZX windows run from 2^15 to 2^21"));
        }

        if (reset_unit->length < K_RESET_TABLE_BYTES) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: reset table is truncated"));
        }
        std::array<std::uint8_t, K_RESET_TABLE_BYTES> table{};
        auto got_table = read_data(reset_unit->start, table);
        if (!got_table) {
            return got_table;
        }
        const std::span<const std::uint8_t> table_view(table);
        if (read_u32(table_view.subspan(0).data()) != 2) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "chm: unknown reset table version",
                                                     "only version 2 reset tables are defined"));
        }
        const std::uint32_t block_count = read_u32(table_view.subspan(4).data());
        const std::uint32_t table_offset = read_u32(table_view.subspan(0x0C).data());
        const std::uint64_t uncompressed_len = read_u64(table_view.subspan(0x10).data());
        const std::uint64_t compressed_len = read_u64(table_view.subspan(0x18).data());
        const std::uint64_t block_len = read_u64(table_view.subspan(0x20).data());
        if (block_count == 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: reset table lists no frames"));
        }
        if (block_len != K_FRAME_BYTES) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                     "chm: reset table frame size " + std::to_string(block_len) + " is not 32 KiB",
                                                     "LZX output frames are 32 KiB"));
        }
        if (compressed_len > content_unit->length) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: reset table claims more bytes than the content unit holds"));
        }
        if (uncompressed_len > static_cast<std::uint64_t>(block_count) * K_FRAME_BYTES ||
            uncompressed_len <= static_cast<std::uint64_t>(block_count - 1) * K_FRAME_BYTES) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: reset table frame count does not match its length"));
        }
        std::vector<std::uint8_t> raw_offsets(static_cast<std::size_t>(block_count) * 8);
        auto got_offsets = read_data(reset_unit->start + table_offset, raw_offsets);
        if (!got_offsets) {
            return got_offsets;
        }
        std::vector<std::uint64_t> offsets;
        offsets.reserve(static_cast<std::size_t>(block_count) + 1);
        for (std::uint32_t i = 0; i < block_count; ++i) {
            const std::uint64_t value = read_u64(raw_offsets.data() + (static_cast<std::size_t>(i) * 8));
            if (value > compressed_len || (!offsets.empty() && value < offsets.back())) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "chm: reset table offsets are not monotonic"));
            }
            offsets.push_back(value);
        }
        offsets.push_back(compressed_len);
        content_ = std::make_shared<Content>(file_, data_offset_ + content_unit->start, compressed_len, std::move(offsets),
                                             uncompressed_len, window_bits, static_cast<std::uint32_t>(reset_frames));
        return Result<void>::success();
    }

    /// @brief Turn directory records into the entries `list()` reports.
    void build_members() {
        members_.reserve(raw_entries_.size());
        for (const RawEntry &entry : raw_entries_) {
            if (entry.name.size() >= 2 && entry.name[0] == ':' && entry.name[1] == ':') {
                continue;  // ITSS internal namespace: content, control data, reset table, ...
            }
            if (entry.name == "/") {
                continue;  // directory root, not a member
            }
            Member member;
            std::size_t begin = 0;
            while (begin < entry.name.size() && entry.name[begin] == '/') {
                ++begin;
            }
            member.path = entry.name.substr(begin);
            // ITSS marks directories with a trailing slash ("html/", "$WWAssociativeLinks/");
            // they carry no payload, and treating them as files blocks the tree beneath them.
            while (member.path.size() > 1 && member.path.back() == '/') {
                member.path.pop_back();
                member.kind = EntryKind::Directory;
            }
            if (member.path.empty()) {
                continue;
            }
            member.space = entry.space;
            member.start = entry.start;
            member.length = member.kind == EntryKind::Directory ? 0 : entry.length;
            if (member.space == K_SPACE_COMPRESSED) {
                if (content_ != nullptr && (member.start > content_->uncompressed_bytes() ||
                                            member.length > content_->uncompressed_bytes() - member.start)) {
                    log::warn(log::Channel::Format,
                              "chm: entry \"" + member.path + "\" runs past the decompressed content; leaving it to open_entry", 0);
                }
            } else if (member.start > total_bytes_ - data_offset_ ||
                       member.length > total_bytes_ - data_offset_ - member.start) {
                log::warn(log::Channel::Format,
                          "chm: entry \"" + member.path + "\" runs past the data section; leaving it to open_entry", 0);
            }
            members_.push_back(std::move(member));
        }
    }

    std::string path_;
    std::FILE *file_ = nullptr;
    std::uint64_t total_bytes_ = 0;
    std::uint32_t version_ = 0;
    std::uint64_t dir_offset_ = 0;
    std::uint64_t dir_len_ = 0;
    std::uint64_t data_offset_ = 0;
    std::uint64_t chunks_base_ = 0;
    std::uint64_t chunks_len_ = 0;
    std::uint32_t block_len_ = 0;
    std::int32_t index_root_ = -1;
    std::int32_t index_head_ = 0;
    std::int32_t chunk_count_ = 0;
    std::vector<RawEntry> raw_entries_;
    std::vector<Member> members_;
    std::shared_ptr<Content> content_;
    bool ready_ = false;
};

auto open_chm(const OpenOptions &options) -> Result<std::unique_ptr<IArchiveReader>> {
    auto reader = std::make_unique<ChmReader>(options.path);
    if (auto opened = reader->open(); !opened) {
        return Result<std::unique_ptr<IArchiveReader>>::failure(opened.error());
    }
    return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
}

}  // namespace

void register_container() {
    if (auto reg = FormatRegistry::instance().register_reader(Format::Chm, open_chm); !reg) {
        log::error(log::Channel::Format, "chm reader registration rejected: " + reg.error().message);
    }
}

}  // namespace az::format::chm
