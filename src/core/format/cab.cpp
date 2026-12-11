/// @file src/core/format/cab.cpp
/// @brief Microsoft Cabinet reader (TASK.md T1.6, FR-FMT-05).
///
/// The container structure is product code: CFHEADER, the CFFOLDER table, the CFFILE
/// records and the CFDATA blocks are parsed here. Only the payload bytes go through a
/// decoder: MSZIP is raw deflate, one stream per CFDATA block, with the previous 32 KiB
/// of plaintext as an optional preset dictionary (that is what `Decoder::set_dictionary`
/// exists for); LZX is one continuous stream per folder (src/core/format/lzx_decoder).
///
/// What this reader supports, and what it refuses honestly:
///  - compression 0 (stored), 1 (MSZIP) and 3 (LZX, window 2^15..2^21);
///  - Quantum (2) is refused at `open_entry` with format-unsupported: the listing stays
///    truthful even though the payload cannot be decoded;
///  - a cabinet set (prev/next flags, non-zero cabinet index) is a volume set, which is
///    T1.13's business, so the whole archive is refused;
///  - per-block reserves (signed cabinets) are refused; a header reserve is skipped.
///
/// Entry sizes come from CFFILE; per-entry packed sizes are not recorded by CAB, so
/// `packed_size` stays -1. Entries sharing one folder are decoded from the folder start
/// and skipped to their offset -- simple and bounded in memory, at the cost of decoding a
/// folder once per entry.

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "az/codec/codec.h"
#include "az/format/registry.h"
#include "az/io/path.h"
#include "az/logger.h"

#include "lzx_decoder.h"

#ifdef AZ_HAVE_ZLIB

namespace az::format::cab {
namespace {

constexpr std::size_t AURORA_K_HEADER_BYTES = 36;
constexpr std::size_t AURORA_K_FOLDER_BYTES = 8;
constexpr std::size_t AURORA_K_FILE_FIXED_BYTES = 16;
constexpr std::size_t AURORA_K_DATA_HEADER_BYTES = 8;
constexpr std::size_t AURORA_K_HISTORY_BYTES = 32768;
constexpr std::size_t AURORA_K_CHUNK_BYTES = std::size_t{1} << 16;
constexpr std::size_t AURORA_K_MAX_NAME_BYTES = 4096;

constexpr std::uint16_t AURORA_K_FLAG_PREV_CABINET = 0x0001;
constexpr std::uint16_t AURORA_K_FLAG_NEXT_CABINET = 0x0002;
constexpr std::uint16_t AURORA_K_FLAG_RESERVE = 0x0004;

constexpr std::uint16_t AURORA_K_COMPRESSION_NONE = 0;
constexpr std::uint16_t AURORA_K_COMPRESSION_MSZIP = 1;
constexpr std::uint16_t AURORA_K_COMPRESSION_QUANTUM = 2;
constexpr std::uint16_t AURORA_K_COMPRESSION_LZX = 3;
constexpr std::uint16_t AURORA_K_COMPRESSION_TYPE_MASK = 0x000F;
constexpr std::uint16_t AURORA_K_FOLDER_CONTINUED = 0xFFFD;

constexpr std::uint16_t AURORA_K_ATTRIBUTE_DIRECTORY = 0x0010;
constexpr std::uint16_t AURORA_K_ATTRIBUTE_NAME_UTF8 = 0x0080;

constexpr std::array<std::uint8_t, 4> AURORA_K_SIGNATURE = {'M', 'S', 'C', 'F'};

std::uint16_t read_u16(const std::uint8_t *p) {
    const std::span<const std::uint8_t> bytes(p, 2);
    return static_cast<std::uint16_t>(bytes[0] | (bytes[1] << 8));
}

std::uint32_t read_u32(const std::uint8_t *p) {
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

/// @brief MS-DOS packed date/time to Unix seconds, UTC (same mapping as zip/tar).
auto dos_to_unix(std::uint16_t time, std::uint16_t date) -> std::uint32_t {
    if (date == 0) {
        return 0;
    }
    const std::uint32_t year = 1980 + ((date >> 9) & 0x7FU);
    const std::uint32_t month = (date >> 5) & 0x0FU;
    const std::uint32_t day = date & 0x1FU;
    const std::uint32_t hour = (time >> 11) & 0x1FU;
    const std::uint32_t minute = (time >> 5) & 0x3FU;
    const std::uint32_t second = (time & 0x1FU) * 2;
    const auto y = static_cast<std::int64_t>(month <= 2 ? (year - 1) : year);
    const std::uint32_t m = month > 2 ? (month - 3) : (month + 9);
    const std::int64_t era = (y >= 0 ? y : (y - 399)) / 400;
    const auto yoe = static_cast<std::uint32_t>(y - (era * 400));
    const std::uint32_t doy = (((153U * m) + 2U) / 5U) + day - 1U;
    const std::uint32_t doe = (yoe * 365U) + (yoe / 4U) - (yoe / 100U) + doy;
    const std::int64_t days = (era * 146097) + static_cast<std::int64_t>(doe) - 719468;
    const auto seconds_of_day = (static_cast<std::int64_t>(hour) * 3600) +
                                (static_cast<std::int64_t>(minute) * 60) + static_cast<std::int64_t>(second);
    return static_cast<std::uint32_t>((days * 86400) + seconds_of_day);
}

/// @brief One CFFOLDER record.
struct Folder {
    std::uint64_t data_offset = 0;  ///< absolute offset of its first CFDATA
    std::uint16_t blocks = 0;       ///< CFDATA count
    std::uint16_t compression = 0;  ///< 0 stored, 1 MSZIP, 2 Quantum, 3 LZX
    int window_bits = 0;            ///< LZX window size, high byte of typeCompress
};

/// @brief One CFFILE record, ready for `list()`.
struct Member {
    std::size_t folder = 0;
    std::uint64_t offset = 0;  ///< offset of the payload inside the folder's stream
    std::uint64_t size = 0;
    std::uint16_t attributes = 0;
    std::uint64_t mtime = 0;
    EntryKind kind = EntryKind::File;
    std::string path;
};

/// @brief Decodes one member out of one folder, block by block.
class BlockSink final : public DecompressSink {
  public:
    BlockSink(std::FILE *file, std::uint64_t total_bytes, Folder folder, const Member &member)
        : file_(file),
          total_bytes_(total_bytes),
          folder_(folder),
          start_(member.offset),
          size_(member.size),
          data_cursor_(folder.data_offset),
          blocks_left_(folder.blocks) {}

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        got = 0;
        const std::span<std::uint8_t> target(out, want);
        while (got < want && delivered_ < size_) {
            if (pending_pos_ == pending_.size()) {
                if (blocks_left_ == 0) {
                    return Result<void>::failure(
                        make_error(AzErrorCode::FormatCorrupt, "cab: folder data ended before the entry did"));
                }
                auto step = load_block();
                if (!step) {
                    return Result<void>::failure(step.error());
                }
                if (pending_.empty()) {
                    continue;  // zero-length CFDATA block
                }
            }
            const std::span<const std::uint8_t> pending(pending_);
            const std::size_t available = pending.size() - pending_pos_;
            if (consumed_ < start_) {
                const auto skip = static_cast<std::size_t>(std::min<std::uint64_t>(start_ - consumed_, available));
                pending_pos_ += skip;
                consumed_ += skip;
                continue;
            }
            const std::uint64_t room = size_ - delivered_;
            const std::size_t take = static_cast<std::size_t>(
                std::min<std::uint64_t>({static_cast<std::uint64_t>(want - got), static_cast<std::uint64_t>(available), room}));
            const auto source = pending.subspan(pending_pos_, take);
            std::copy_n(source.begin(), take, target.begin() + static_cast<std::ptrdiff_t>(got));
            pending_pos_ += take;
            consumed_ += take;
            delivered_ += take;
            got += take;
        }
        return Result<void>::success();
    }

    auto finish() -> Result<void> override {
        if (delivered_ != size_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: entry shorter than declared",
                                                     "declared " + std::to_string(size_) + ", got " +
                                                         std::to_string(delivered_)));
        }
        return Result<void>::success();
    }

    [[nodiscard]] auto bytes_done() const noexcept -> std::uint64_t override { return delivered_; }

  private:
    /// @brief Read and decode the next CFDATA block into `pending_`.
    auto load_block() -> Result<void> {
        std::array<std::uint8_t, AURORA_K_DATA_HEADER_BYTES> header{};
        if (data_cursor_ + AURORA_K_DATA_HEADER_BYTES > total_bytes_ || !seek_or_fail(file_, data_cursor_) ||
            !read_exact(file_, header.data(), header.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: CFDATA header unreadable"));
        }
        const std::span<const std::uint8_t> view(header);
        // cbData counts the compressed bytes only; the 8-byte CFDATA header is separate.
        const std::uint16_t cb_data = read_u16(view.subspan(4).data());
        const std::uint16_t cb_uncomp = read_u16(view.subspan(6).data());
        if (cb_data == 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: empty CFDATA block"));
        }
        const std::size_t payload_bytes = cb_data;
        if (data_cursor_ + AURORA_K_DATA_HEADER_BYTES + cb_data > total_bytes_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: CFDATA block runs past the file"));
        }
        std::vector<std::uint8_t> payload(payload_bytes);
        if (payload_bytes != 0 && !read_exact(file_, payload.data(), payload.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: CFDATA payload unreadable"));
        }
        data_cursor_ += AURORA_K_DATA_HEADER_BYTES + cb_data;
        --blocks_left_;

        if (folder_.compression == AURORA_K_COMPRESSION_NONE) {
            if (payload.size() != cb_uncomp) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: stored block size mismatch"));
            }
            pending_ = std::move(payload);
        } else {
            const std::span<const std::uint8_t> body(payload);
            if (body.size() < 2 || body[0] != 'C' || body[1] != 'K') {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: MSZIP block lacks its CK signature"));
            }
            const codec::Backend *backend = codec::Registry::instance().find(codec::Algorithm::Deflate);
            if (backend == nullptr) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatUnsupported, "cab: deflate backend not linked"));
            }
            auto decoder = backend->create_decoder();
            if (!decoder) {
                return Result<void>::failure(decoder.error());
            }
            if (!history_.empty()) {
                auto preset = decoder.value()->set_dictionary(history_.data(), history_.size());
                if (!preset) {
                    return Result<void>::failure(preset.error());
                }
            }
            std::vector<std::uint8_t> plain;
            plain.reserve(cb_uncomp);
            const auto compressed = body.subspan(2);
            auto pushed = decoder.value()->push(compressed.data(), compressed.size(), plain, cb_uncomp);
            if (!pushed) {
                return Result<void>::failure(pushed.error());
            }
            auto finished = decoder.value()->finish(plain);
            if (!finished) {
                return Result<void>::failure(finished.error());
            }
            if (plain.size() != cb_uncomp) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: MSZIP block size mismatch"));
            }
            pending_ = std::move(plain);
        }
        pending_pos_ = 0;
        remember_history();
        return Result<void>::success();
    }

    /// @brief Keep the last 32 KiB of plaintext as the next block's preset dictionary.
    void remember_history() {
        const std::span<const std::uint8_t> block(pending_);
        if (block.size() >= AURORA_K_HISTORY_BYTES) {
            const auto tail = block.last(AURORA_K_HISTORY_BYTES);
            history_.assign(tail.begin(), tail.end());
            return;
        }
        std::vector<std::uint8_t> merged;
        merged.reserve(history_.size() + block.size());
        merged.insert(merged.end(), history_.begin(), history_.end());
        merged.insert(merged.end(), block.begin(), block.end());
        if (merged.size() > AURORA_K_HISTORY_BYTES) {
            const auto extra = static_cast<std::ptrdiff_t>(merged.size() - AURORA_K_HISTORY_BYTES);
            merged.erase(merged.begin(), std::next(merged.begin(), extra));
        }
        history_ = std::move(merged);
    }

    std::FILE *file_;
    std::uint64_t total_bytes_;
    Folder folder_;
    std::uint64_t start_;
    std::uint64_t size_;
    std::uint64_t data_cursor_;
    std::uint16_t blocks_left_;
    std::uint64_t consumed_ = 0;   ///< plaintext consumed from the folder (skipped + delivered)
    std::uint64_t delivered_ = 0;  ///< plaintext handed to the caller
    std::vector<std::uint8_t> pending_;
    std::size_t pending_pos_ = 0;
    std::vector<std::uint8_t> history_;
};

/// @brief Decodes one member of one LZX folder.
///
/// CAB hands LZX a single continuous stream per folder; CFDATA blocks only chop that
/// stream into frames for the E8 reversal. The decoder therefore pulls blocks itself
/// through its refill callback, and this sink only remembers each block's uncompressed
/// size so it can hand the decoder exact 32 KiB frames.
class LzxSink final : public DecompressSink {
  public:
    LzxSink(std::FILE *file, std::uint64_t total_bytes, Folder folder, const Member &member)
        : file_(file),
          total_bytes_(total_bytes),
          folder_(folder),
          start_(member.offset),
          size_(member.size),
          data_cursor_(folder.data_offset),
          blocks_left_(folder.blocks),
          decoder_(std::make_unique<lzx::Decoder>(folder.window_bits, [this] { return load_block(); })) {}

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        got = 0;
        const std::span<std::uint8_t> target(out, want);
        while (got < want && delivered_ < size_) {
            if (pending_pos_ == pending_.size()) {
                auto frame = next_frame();
                if (!frame) {
                    return Result<void>::failure(frame.error());
                }
            }
            const std::span<const std::uint8_t> pending(pending_);
            const std::size_t available = pending.size() - pending_pos_;
            if (consumed_ < start_) {
                const auto skip = static_cast<std::size_t>(std::min<std::uint64_t>(start_ - consumed_, available));
                pending_pos_ += skip;
                consumed_ += skip;
                continue;
            }
            const std::uint64_t room = size_ - delivered_;
            const std::size_t take = static_cast<std::size_t>(
                std::min<std::uint64_t>({static_cast<std::uint64_t>(want - got), static_cast<std::uint64_t>(available), room}));
            std::copy_n(pending.begin() + static_cast<std::ptrdiff_t>(pending_pos_), take,
                        target.begin() + static_cast<std::ptrdiff_t>(got));
            pending_pos_ += take;
            consumed_ += take;
            delivered_ += take;
            got += take;
        }
        return Result<void>::success();
    }

    auto finish() -> Result<void> override {
        if (delivered_ != size_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: entry shorter than declared",
                                                     "declared " + std::to_string(size_) + ", got " +
                                                         std::to_string(delivered_)));
        }
        return Result<void>::success();
    }

    [[nodiscard]] auto bytes_done() const noexcept -> std::uint64_t override { return delivered_; }

  private:
    /// @brief Decode the folder's next frame into `pending_`.
    auto next_frame() -> Result<void> {
        if (frame_sizes_.empty()) {
            if (blocks_left_ == 0) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatCorrupt, "cab: LZX folder ended before the entry did"));
            }
            auto loaded = load_block();
            if (!loaded) {
                return loaded;
            }
        }
        const std::uint32_t frame_size = frame_sizes_.front();
        frame_sizes_.pop_front();
        if (frame_size == 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: empty LZX frame"));
        }
        pending_.assign(frame_size, 0);
        auto decoded = decoder_->decode_frame(pending_);
        if (!decoded) {
            return decoded;
        }
        pending_pos_ = 0;
        return Result<void>::success();
    }

    /// @brief Read the next CFDATA block and hand its payload to the decoder.
    auto load_block() -> Result<void> {
        if (blocks_left_ == 0) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt, "cab: LZX stream needs a block the folder does not have"));
        }
        std::array<std::uint8_t, AURORA_K_DATA_HEADER_BYTES> header{};
        if (data_cursor_ + AURORA_K_DATA_HEADER_BYTES > total_bytes_ || !seek_or_fail(file_, data_cursor_) ||
            !read_exact(file_, header.data(), header.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: CFDATA header unreadable"));
        }
        const std::span<const std::uint8_t> view(header);
        const std::uint16_t cb_data = read_u16(view.subspan(4).data());
        const std::uint16_t cb_uncomp = read_u16(view.subspan(6).data());
        if (cb_data == 0 || cb_uncomp == 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: empty LZX data block"));
        }
        if (data_cursor_ + AURORA_K_DATA_HEADER_BYTES + cb_data > total_bytes_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: CFDATA block runs past the file"));
        }
        std::vector<std::uint8_t> payload(cb_data);
        if (!read_exact(file_, payload.data(), payload.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: CFDATA payload unreadable"));
        }
        data_cursor_ += AURORA_K_DATA_HEADER_BYTES + cb_data;
        --blocks_left_;
        decoder_->feed(payload.data(), payload.size());
        frame_sizes_.push_back(cb_uncomp);
        return Result<void>::success();
    }

    std::FILE *file_;
    std::uint64_t total_bytes_;
    Folder folder_;
    std::uint64_t start_;
    std::uint64_t size_;
    std::uint64_t data_cursor_;
    std::uint16_t blocks_left_;
    std::unique_ptr<lzx::Decoder> decoder_;
    std::deque<std::uint32_t> frame_sizes_;  ///< uncompressed size of each unconsumed CFDATA
    std::vector<std::uint8_t> pending_;
    std::size_t pending_pos_ = 0;
    std::uint64_t consumed_ = 0;
    std::uint64_t delivered_ = 0;
};

class CabReader final : public IArchiveReader {
  public:
    explicit CabReader(std::string path) : path_(std::move(path)) {}

    ~CabReader() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    CabReader(const CabReader &) = delete;
    auto operator=(const CabReader &) -> CabReader & = delete;
    CabReader(CabReader &&) = delete;
    auto operator=(CabReader &&) -> CabReader & = delete;

    auto open() -> Result<void> {
        file_ = open_read_only(path_);
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "cannot open archive: " + path_, "check the path and read permission"));
        }
        if (seek_to(file_, 0) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: not a seekable file"));
        }
        if (seek_end(file_) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: cannot size the file"));
        }
        total_bytes_ = file_size(file_);
        if (seek_to(file_, 0) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: cannot rewind the file"));
        }
        if (total_bytes_ < AURORA_K_HEADER_BYTES) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: file shorter than its header"));
        }
        auto header = parse_header();
        if (!header) {
            return Result<void>::failure(header.error());
        }
        auto files = parse_files();
        if (!files) {
            return Result<void>::failure(files.error());
        }
        ready_ = true;
        log::debug(log::Channel::Format, "cab opened entries=" + std::to_string(members_.size()), 0);
        return Result<void>::success();
    }

    auto list() -> Result<std::vector<EntryInfo>> override {
        if (!ready_) {
            return Result<std::vector<EntryInfo>>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: archive not opened"));
        }
        std::vector<EntryInfo> out;
        out.reserve(members_.size());
        for (const Member &member : members_) {
            EntryInfo info;
            info.path = member.path;
            info.kind = member.kind;
            info.size = member.kind == EntryKind::Directory ? 0 : static_cast<std::int64_t>(member.size);
            info.packed_size = -1;  // CAB records sizes per folder, not per member
            info.mtime = member.mtime;
            info.name_utf8 = (member.attributes & AURORA_K_ATTRIBUTE_NAME_UTF8) != 0;
            out.push_back(std::move(info));
        }
        return Result<std::vector<EntryInfo>>::success(std::move(out));
    }

    auto open_entry(std::size_t idx, const PasswordRef &password) -> Result<std::unique_ptr<DecompressSink>> override {
        static_cast<void>(password);  // CAB has no content encryption
        if (!ready_) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "cab: archive not opened"));
        }
        if (idx >= members_.size()) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "cab: entry index out of range"));
        }
        const Member &member = members_[idx];
        if (member.folder >= folders_.size()) {
            return Result<std::unique_ptr<DecompressSink>>::failure(make_error(
                AzErrorCode::FormatCorrupt, "cab: entry points at a missing folder",
                "the folder index " + std::to_string(member.folder) + " is not in this cabinet"));
        }
        const Folder &folder = folders_[member.folder];
        if (folder.blocks == AURORA_K_FOLDER_CONTINUED) {
            return Result<std::unique_ptr<DecompressSink>>::failure(make_error(
                AzErrorCode::FormatUnsupported, "cab: folder continues in another cabinet",
                "split cabinet sets are volumes (TASK.md T1.13)"));
        }
        if (folder.compression == AURORA_K_COMPRESSION_LZX) {
            if (folder.window_bits < 15 || folder.window_bits > 21) {
                return Result<std::unique_ptr<DecompressSink>>::failure(make_error(
                    AzErrorCode::FormatUnsupported,
                    "cab: LZX window of 2^" + std::to_string(folder.window_bits) + " bits is not supported",
                    "LZX windows run from 2^15 to 2^21"));
            }
            return Result<std::unique_ptr<DecompressSink>>::success(
                std::make_unique<LzxSink>(file_, total_bytes_, folder, member));
        }
        if (folder.compression != AURORA_K_COMPRESSION_NONE && folder.compression != AURORA_K_COMPRESSION_MSZIP) {
            return Result<std::unique_ptr<DecompressSink>>::failure(make_error(
                AzErrorCode::FormatUnsupported,
                std::string{"cab: compression "} + (folder.compression == AURORA_K_COMPRESSION_QUANTUM ? "Quantum" : "unknown") +
                    " is not supported",
                "stored, MSZIP and LZX folders decode in this build"));
        }
        return Result<std::unique_ptr<DecompressSink>>::success(
            std::make_unique<BlockSink>(file_, total_bytes_, folder, member));
    }

    [[nodiscard]] auto meta() const -> Result<ArchiveMeta> override {
        if (!ready_) {
            return Result<ArchiveMeta>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: archive not opened"));
        }
        ArchiveMeta meta;
        meta.format = Format::Cab;
        meta.entry_count = members_.size();
        std::uint64_t total = 0;
        for (const Member &member : members_) {
            total += member.size;
        }
        meta.total_size = static_cast<std::int64_t>(total);
        meta.packed_size = static_cast<std::int64_t>(total_bytes_);
        return Result<ArchiveMeta>::success(meta);
    }

  private:
    auto parse_header() -> Result<void> {
        std::array<std::uint8_t, AURORA_K_HEADER_BYTES> header{};
        if (!seek_or_fail(file_, 0) || !read_exact(file_, header.data(), header.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: header unreadable"));
        }
        const std::span<const std::uint8_t> view(header);
        if (std::memcmp(view.data(), AURORA_K_SIGNATURE.data(), AURORA_K_SIGNATURE.size()) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: MSCF signature missing"));
        }
        cabinet_bytes_ = read_u32(view.subspan(8).data());
        const std::uint32_t files_offset = read_u32(view.subspan(16).data());
        const std::uint8_t version_minor = view[24];
        const std::uint8_t version_major = view[25];
        folder_count_ = read_u16(view.subspan(26).data());
        file_count_ = read_u16(view.subspan(28).data());
        const std::uint16_t flags = read_u16(view.subspan(30).data());
        const std::uint16_t cabinet_index = read_u16(view.subspan(34).data());

        if (version_major != 1 || version_minor > 3) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "cab: unknown format version",
                                                     std::to_string(version_major) + "." + std::to_string(version_minor)));
        }
        if ((flags & (AURORA_K_FLAG_PREV_CABINET | AURORA_K_FLAG_NEXT_CABINET)) != 0 || cabinet_index != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "cab: part of a cabinet set",
                                                     "multi-cabinet sets are volumes (TASK.md T1.13)"));
        }
        if (cabinet_bytes_ < AURORA_K_HEADER_BYTES || cabinet_bytes_ > total_bytes_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: declared cabinet size is out of range"));
        }
        std::uint64_t cursor = AURORA_K_HEADER_BYTES;
        if ((flags & AURORA_K_FLAG_RESERVE) != 0) {
            std::array<std::uint8_t, 4> spec{};
            if (!seek_or_fail(file_, cursor) || !read_exact(file_, spec.data(), spec.size())) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: reserve header unreadable"));
            }
            const std::span<const std::uint8_t> reserve(spec);
            const std::uint16_t header_reserve = read_u16(reserve.data());
            per_folder_reserve_ = reserve[2];
            if (reserve[3] != 0) {
                return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                        "cab: per-block reserves are not supported",
                                                        "signed cabinets with CFDATA reserves are refused"));
            }
            cursor = 40 + header_reserve;
        }
        if (files_offset < cursor || files_offset > cabinet_bytes_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: file table offset out of range"));
        }
        files_offset_ = files_offset;
        if (cursor + (static_cast<std::uint64_t>(folder_count_) * (AURORA_K_FOLDER_BYTES + per_folder_reserve_)) >
            cabinet_bytes_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: folder table runs past the cabinet"));
        }
        folders_.reserve(folder_count_);
        for (std::uint16_t i = 0; i < folder_count_; ++i) {
            std::array<std::uint8_t, AURORA_K_FOLDER_BYTES> record{};
            if (!seek_or_fail(file_, cursor) || !read_exact(file_, record.data(), record.size())) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: folder record unreadable"));
            }
            const std::span<const std::uint8_t> folder_view(record);
            Folder folder;
            folder.data_offset = read_u32(folder_view.data());
            folder.blocks = read_u16(folder_view.subspan(4).data());
            const std::uint16_t type_compress = read_u16(folder_view.subspan(6).data());
            folder.compression = static_cast<std::uint16_t>(type_compress & AURORA_K_COMPRESSION_TYPE_MASK);
            folder.window_bits = static_cast<int>(type_compress >> 8);  // LZX window size rides in the high byte
            if (folder.data_offset >= cabinet_bytes_) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: folder data offset out of range"));
            }
            folders_.push_back(folder);
            cursor += AURORA_K_FOLDER_BYTES + per_folder_reserve_;
        }
        return Result<void>::success();
    }

    auto parse_files() -> Result<void> {
        std::uint64_t cursor = files_offset_;
        members_.reserve(file_count_);
        for (std::uint16_t i = 0; i < file_count_; ++i) {
            std::array<std::uint8_t, AURORA_K_FILE_FIXED_BYTES> record{};
            if (cursor + AURORA_K_FILE_FIXED_BYTES > cabinet_bytes_ || !seek_or_fail(file_, cursor) ||
                !read_exact(file_, record.data(), record.size())) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatCorrupt, "cab: file record " + std::to_string(i) + " unreadable"));
            }
            const std::span<const std::uint8_t> view(record);
            Member member;
            member.size = read_u32(view.data());
            member.offset = read_u32(view.subspan(4).data());
            const std::uint16_t folder = read_u16(view.subspan(8).data());
            const std::uint16_t date = read_u16(view.subspan(10).data());
            const std::uint16_t time = read_u16(view.subspan(12).data());
            member.attributes = read_u16(view.subspan(14).data());
            cursor += AURORA_K_FILE_FIXED_BYTES;
            if (folder >= AURORA_K_FOLDER_CONTINUED) {
                return Result<void>::failure(make_error(
                    AzErrorCode::FormatUnsupported, "cab: entry continues in another cabinet",
                    "split cabinet sets are volumes (TASK.md T1.13)"));
            }
            if (folder >= folders_.size()) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatCorrupt, "cab: entry names folder " + std::to_string(folder) +
                                                                  " but only " + std::to_string(folders_.size()) + " exist"));
            }
            member.folder = folder;
            member.mtime = dos_to_unix(time, date);
            auto name = read_name(cursor);
            if (!name) {
                return Result<void>::failure(name.error());
            }
            cursor += name.value().size() + 1;  // the NUL terminator counts too
            member.path = normalize_name(name.value());
            member.kind = ((member.attributes & AURORA_K_ATTRIBUTE_DIRECTORY) != 0 || ends_with_directory_mark(name.value()))
                              ? EntryKind::Directory
                              : EntryKind::File;
            if (member.kind == EntryKind::Directory && member.path.size() > 1 && member.path.ends_with('/')) {
                member.path.pop_back();
            }
            members_.push_back(std::move(member));
        }
        return Result<void>::success();
    }

    /// @brief Read one NUL-terminated entry name starting at `at`.
    auto read_name(std::uint64_t at) -> Result<std::string> {
        std::string name;
        std::array<std::uint8_t, AURORA_K_MAX_NAME_BYTES> buffer{};
        const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), cabinet_bytes_ - at));
        if (want == 0 || !seek_or_fail(file_, at) || !read_exact(file_, buffer.data(), want)) {
            return Result<std::string>::failure(make_error(AzErrorCode::FormatCorrupt, "cab: entry name unreadable"));
        }
        const std::span<const std::uint8_t> view(buffer.data(), want);
        const auto nul = std::find(view.begin(), view.end(), static_cast<std::uint8_t>(0));
        if (nul == view.end()) {
            return Result<std::string>::failure(
                make_error(AzErrorCode::FormatCorrupt, "cab: entry name is not NUL-terminated"));
        }
        name.assign(view.begin(), nul);
        return Result<std::string>::success(std::move(name));
    }

    static auto ends_with_directory_mark(const std::string &name) -> bool {
        return !name.empty() && (name.back() == '\\' || name.back() == '/');
    }

    static auto normalize_name(const std::string &name) -> std::string {
        std::string out = name;
        std::replace(out.begin(), out.end(), '\\', '/');
        return out;
    }

    std::string path_;
    std::FILE *file_ = nullptr;
    std::uint64_t total_bytes_ = 0;
    std::uint64_t cabinet_bytes_ = 0;
    std::uint64_t files_offset_ = 0;
    std::uint16_t folder_count_ = 0;
    std::uint16_t file_count_ = 0;
    std::uint8_t per_folder_reserve_ = 0;
    std::vector<Folder> folders_;
    std::vector<Member> members_;
    bool ready_ = false;
};

auto open_cab(const OpenOptions &options) -> Result<std::unique_ptr<IArchiveReader>> {
    auto reader = std::make_unique<CabReader>(options.path);
    if (auto opened = reader->open(); !opened) {
        return Result<std::unique_ptr<IArchiveReader>>::failure(opened.error());
    }
    return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
}

}  // namespace

void register_container() {
    if (auto reg = FormatRegistry::instance().register_reader(Format::Cab, open_cab); !reg) {
        log::error(log::Channel::Format, "cab reader registration rejected: " + reg.error().message);
    }
}

}  // namespace az::format::cab

#else  // !AZ_HAVE_ZLIB

namespace az::format::cab {
void register_container() {}  // zlib not linked: MSZIP cannot decode, so stay unregistered.
}  // namespace az::format::cab

#endif  // AZ_HAVE_ZLIB
