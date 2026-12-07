/// @file src/core/format/tar.cpp
/// @brief tar container reader, product-owned ustar/PAX parsing (TASK.md T1.5).
///
/// tar has no container library behind it: the 512-byte header format is small and
/// stable enough to own outright (DESIGN.md AZ-DES-03). The reader accepts
///  - classic ustar headers (POSIX magic "ustar\0" and GNU's "ustar  \0", which
///    predates the POSIX spelling and is everywhere in the wild);
///  - PAX 0 extended headers ('x') and PAX global headers ('g'), applying the
///    path/size/mtime/linkpath overrides that 01 §7 mandates for long/UTF-8 names;
///  - GNU long-name headers ('L'), which bsdtar still emits with --format=gnu.
///
/// Payload-bearing kinds: regular files only; directory/symlink/hardlink members
/// carry their facts in the header. Unsupported typeflags (sparse, char/block
/// devices, fifos) surface as EntryKind::Other with honest metadata.

#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "az/format/registry.h"
#include "az/logger.h"

namespace az::format::tar {
namespace {

constexpr size_t kBlockSize = 512;
constexpr size_t kNameLen = 100;
constexpr size_t kPrefixLen = 155;
constexpr size_t kLinkLen = 100;

constexpr char kTypeRegular = '0';
constexpr char kTypeHardLink = '1';
constexpr char kTypeSymlink = '2';
constexpr char kTypeDirectory = '5';
constexpr char kTypePaxExtended = 'x';
constexpr char kTypePaxGlobal = 'g';
constexpr char kTypeGnuLongName = 'L';
constexpr char kTypeGnuLongLink = 'K';

/// @brief 64-bit-safe seek (MSVC long is 32 bits).
int seek_to(std::FILE *file, uint64_t pos) {
#if defined(_WIN32)
    return _fseeki64(file, static_cast<int64_t>(pos), SEEK_SET);
#else
    return fseeko(file, static_cast<off_t>(pos), SEEK_SET);
#endif
}

int seek64_failed(std::FILE *file, uint64_t pos) { return seek_to(file, pos) != 0 ? 1 : 0; }

bool read_exact(std::FILE *file, void *out, size_t bytes) { return std::fread(out, 1, bytes, file) == bytes; }

/// @brief Padded octal field; GNU base-256 (high bit of first byte) for big values.
auto parse_octal(const uint8_t *field, size_t length) -> uint64_t {
    if (length == 0 || field[0] == 0) {
        return 0;
    }
    if (field[0] & 0x80u) {  // base-256: GNU's escape for values octal cannot hold
        uint64_t value = field[0] & 0x7Fu;
        for (size_t i = 1; i < length; ++i) {
            value = (value << 8) | field[i];
        }
        return value;
    }
    uint64_t value = 0;
    for (size_t i = 0; i < length; ++i) {
        const uint8_t c = field[i];
        if (c == 0 || c == ' ') {
            if (value != 0) {
                break;  // terminator after digits
            }
            continue;  // leading padding
        }
        if (c < '0' || c > '7') {
            break;
        }
        value = value * 8 + (c - '0');
    }
    return value;
}

/// @brief Parsed 512-byte header, names already joined with the ustar prefix.
struct TarHeader {
    std::string name;
    std::string linkname;
    uint64_t size = 0;
    uint64_t mtime = 0;
    uint32_t mode = 0;
    char typeflag = '0';
};

/// @brief PAX key=value overrides collected from 'x'/'g' headers (01 §7).
struct PaxOverrides {
    /// PAX `path=` is UTF-8 by POSIX; GNU 'L' carries whatever the writer had, so the two
    /// long-name carriers must not be conflated when the codepage layer asks.
    bool path_utf8 = false;
    std::string path;
    std::string linkpath;
    bool has_size = false;
    uint64_t size = 0;
    bool has_mtime = false;
    uint64_t mtime = 0;
};

/// @brief Parse "<length> key=value\n" records; length counts the record itself.
void apply_pax(const std::vector<uint8_t> &payload, PaxOverrides &out) {
    size_t pos = 0;
    while (pos < payload.size()) {
        size_t space = pos;
        while (space < payload.size() && payload[space] != ' ') {
            ++space;
        }
        if (space >= payload.size()) {
            break;
        }
        uint64_t length = 0;
        bool digits = true;
        for (size_t i = pos; i < space; ++i) {
            if (payload[i] < '0' || payload[i] > '9') {
                digits = false;
                break;
            }
            length = length * 10 + (payload[i] - '0');
        }
        if (!digits || length < space - pos + 1 || pos + length > payload.size()) {
            break;  // malformed record: stop rather than guess
        }
        size_t key_end = space + 1;
        while (key_end < pos + length && payload[key_end] != '=') {
            ++key_end;
        }
        if (key_end >= pos + length) {
            pos += length;
            continue;
        }
        const std::string key(reinterpret_cast<const char *>(payload.data()) + space + 1, key_end - space - 1);
        const std::string value(reinterpret_cast<const char *>(payload.data()) + key_end + 1,
                                pos + length - key_end - 2);  // value excludes '=' and '\n'
        if (key == "path") {
            out.path = value;
            out.path_utf8 = true;
        } else if (key == "linkpath") {
            out.linkpath = value;
        } else if (key == "size") {
            out.has_size = true;
            out.size = std::strtoull(value.c_str(), nullptr, 10);
        } else if (key == "mtime") {
            out.has_mtime = true;
            out.mtime = std::strtoull(value.c_str(), nullptr, 10);  // PAX mtime may be fractional; keep whole seconds
        }
        pos += length;
    }
}

/// @brief Reader over one open tar file.
class TarReader final : public IArchiveReader {
  public:
    explicit TarReader(std::string path) : path_(std::move(path)) {}

    ~TarReader() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    TarReader(const TarReader &) = delete;
    auto operator=(const TarReader &) -> TarReader & = delete;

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
        if (seek64_failed(file_, 0)) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "tar: not a seekable file"));
        }
        const auto scanned = scan_all();
        if (!scanned) {
            return Result<void>::failure(scanned.error());
        }
        header_ok_ = true;
        log::debug(log::Channel::Format, "tar opened entries=" + std::to_string(entries_.size()), 0);
        return Result<void>::success();
    }

    auto list() -> Result<std::vector<EntryInfo>> override {
        if (!header_ok_) {
            return Result<std::vector<EntryInfo>>::failure(make_error(AzErrorCode::FormatCorrupt, "tar: archive not opened"));
        }
        std::vector<EntryInfo> out;
        out.reserve(entries_.size());
        for (const TarEntry &entry : entries_) {
            out.push_back(entry.info);
        }
        return Result<std::vector<EntryInfo>>::success(std::move(out));
    }

    auto open_entry(std::size_t idx, const PasswordRef &password)
        -> Result<std::unique_ptr<DecompressSink>> override {
        if (!header_ok_) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "tar: archive not opened"));
        }
        if (idx >= entries_.size()) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "tar: entry index out of range",
                           "list() returns " + std::to_string(entries_.size()) + " entries"));
        }
        if (password != nullptr) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::CryptoHeadEncrypted, "tar has no encryption layer",
                           "plain tar files extract without a password"));
        }
        const TarEntry &entry = entries_[idx];
        CrcCheck crc;  // tar carries no per-entry checksum; finish() only validates size
        return Result<std::unique_ptr<DecompressSink>>::success(
            std::make_unique<SliceSink>(file_, entry.data_offset, entry.data_size, entry.info.size, crc));
    }

    [[nodiscard]] auto meta() const -> Result<ArchiveMeta> override {
        if (!header_ok_) {
            return Result<ArchiveMeta>::failure(make_error(AzErrorCode::FormatCorrupt, "tar: archive not opened"));
        }
        ArchiveMeta m;
        m.format = Format::Tar;
        m.entry_count = entries_.size();
        uint64_t total = 0;
        for (const TarEntry &entry : entries_) {
            total += static_cast<uint64_t>(entry.info.size);
        }
        m.total_size = static_cast<int64_t>(total);
        m.packed_size = m.total_size;  // tar stores payload verbatim (01 §3.2)
        return Result<ArchiveMeta>::success(m);
    }

    [[nodiscard]] auto supports_repair() const -> bool override { return false; }

  private:
    struct TarEntry {
        EntryInfo info;
        uint64_t data_offset = 0;
        uint64_t data_size = 0;
    };

    struct CrcCheck {
        uint32_t value = 0;
        bool present = false;
    };

    /// @brief Walk the whole file: headers, PAX/long-name carriers, payload padding.
    auto scan_all() -> Result<void> {
        if (seek_absolute_end(file_) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "tar: cannot size the file"));
        }
        total_bytes_ = current_position(file_);
        entries_.clear();
        PaxOverrides pending;
        std::array<uint8_t, kBlockSize> block{};
        bool zero_run = false;
        uint64_t pos = 0;
        while (pos + kBlockSize <= total_bytes_) {
            if (seek64_failed(file_, pos) || !read_exact(file_, block.data(), block.size())) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "tar: truncated header at offset " +
                                                                                          std::to_string(pos)));
            }
            pos += kBlockSize;
            if (is_zero_block(block)) {
                if (zero_run) {
                    break;  // two zero blocks terminate the archive
                }
                zero_run = true;
                continue;
            }
            zero_run = false;
            if (!checksum_ok(block)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt,
                                                         "tar: header checksum mismatch at offset " +
                                                             std::to_string(pos - kBlockSize)));
            }
            TarHeader header;
            const auto parsed = parse_header(block, header);
            if (!parsed) {
                return Result<void>::failure(parsed.error());
            }
            const uint64_t content = header.size;
            const uint64_t padded = (content + kBlockSize - 1) / kBlockSize * kBlockSize;

            auto consume_payload = [&](std::vector<uint8_t> &out) -> Result<void> {
                out.resize(static_cast<size_t>(content));
                if (content != 0 &&
                    (seek64_failed(file_, pos) || !read_exact(file_, out.data(), out.size()))) {
                    return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "tar: truncated payload"));
                }
                pos += padded;
                return Result<void>::success();
            };

            if (header.typeflag == kTypePaxExtended || header.typeflag == kTypePaxGlobal) {
                std::vector<uint8_t> payload;
                auto consumed = consume_payload(payload);
                if (!consumed) {
                    return Result<void>::failure(consumed.error());
                }
                if (header.typeflag == kTypePaxExtended) {
                    apply_pax(payload, pending);
                }
                continue;
            }
            if (header.typeflag == kTypeGnuLongName || header.typeflag == kTypeGnuLongLink) {
                std::vector<uint8_t> payload;
                auto consumed = consume_payload(payload);
                if (!consumed) {
                    return Result<void>::failure(consumed.error());
                }
                // GNU carriers store the next entry's name/link verbatim, NUL-trimmed.
                while (!payload.empty() && payload.back() == 0) {
                    payload.pop_back();
                }
                if (header.typeflag == kTypeGnuLongName) {
                    pending.path.assign(reinterpret_cast<const char *>(payload.data()), payload.size());
                } else {
                    pending.linkpath.assign(reinterpret_cast<const char *>(payload.data()), payload.size());
                }
                continue;
            }

            TarEntry entry;
            if (!pending.path.empty()) {
                header.name = pending.path;
            }
            if (!pending.linkpath.empty()) {
                header.linkname = pending.linkpath;
            }
            if (pending.has_size) {
                header.size = pending.size;
            }
            if (pending.has_mtime) {
                header.mtime = pending.mtime;
            }
            const bool pax_path_utf8 = pending.path_utf8;
            pending = {};
            const uint64_t real_padded = (header.size + kBlockSize - 1) / kBlockSize * kBlockSize;
            entry.data_offset = pos;
            entry.data_size = header.size;
            pos += real_padded;
            if (entry.data_offset + real_padded > total_bytes_) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatCorruptPartial, "tar: payload runs past the file end",
                               "entry \"" + header.name + "\" is truncated; repair is T1.15"));
            }

            entry.info.path = std::move(header.name);
            entry.info.name_utf8 = pax_path_utf8;
            entry.info.kind = EntryKind::File;
            switch (header.typeflag) {
            case kTypeDirectory:
                entry.info.kind = EntryKind::Directory;
                break;
            case kTypeSymlink:
            case kTypeHardLink:
                entry.info.kind = header.typeflag == kTypeSymlink ? EntryKind::Symlink : EntryKind::Other;
                entry.info.link_target = header.linkname;
                entry.info.size = 0;
                break;
            case kTypeRegular:
                entry.info.size = static_cast<int64_t>(header.size);
                break;
            default:
                entry.info.kind = EntryKind::Other;
                entry.info.size = static_cast<int64_t>(header.size);
                break;
            }
            if (entry.info.kind == EntryKind::Directory && entry.info.path.size() > 1 &&
                entry.info.path.ends_with('/')) {
                entry.info.path.pop_back();  // engine paths carry no trailing slash (01 §7)
            }
            entry.info.mtime = header.mtime;
            entry.info.mode = header.mode;
            entries_.push_back(std::move(entry));
        }
        if (entries_.empty()) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "tar: no entries found"));
        }
        return Result<void>::success();
    }

    static bool is_zero_block(const std::array<uint8_t, kBlockSize> &block) {
        for (uint8_t byte : block) {
            if (byte != 0) {
                return false;
            }
        }
        return true;
    }

    /// @brief Unsigned checksum per POSIX: sum of header bytes with chksum read as spaces.
    static bool checksum_ok(const std::array<uint8_t, kBlockSize> &block) {
        unsigned stored = 0;
        bool started = false;
        for (size_t i = 148; i < 156; ++i) {
            const uint8_t c = block[i];
            if (c >= '0' && c <= '7') {
                stored = stored * 8 + (c - '0');
                started = true;
            } else if (started) {
                break;  // NUL/space terminators follow the digits; a stray digit is damage
            }
        }
        unsigned computed = 0;
        for (size_t i = 0; i < kBlockSize; ++i) {
            computed += i >= 148 && i < 156 ? uint32_t{' '} : block[i];
        }
        // GNU also accepts a signed variant; the unsigned one covers bsdtar/GNU writes.
        unsigned signed_sum = 0;
        for (size_t i = 0; i < kBlockSize; ++i) {
            signed_sum += i >= 148 && i < 156 ? uint32_t{' '}
                                              : static_cast<uint32_t>(static_cast<signed char>(block[i]));
        }
        return stored == computed || stored == signed_sum;
    }

    static auto parse_header(const std::array<uint8_t, kBlockSize> &block, TarHeader &out) -> Result<void> {
        std::string name(reinterpret_cast<const char *>(block.data()), kNameLen);
        name.resize(std::strlen(name.c_str()));
        std::string prefix(reinterpret_cast<const char *>(block.data() + 345), kPrefixLen);
        prefix.resize(std::strlen(prefix.c_str()));
        if (!prefix.empty()) {
            name = prefix + "/" + name;  // ustar prefix/split-name form
        }
        out.name = std::move(name);
        std::string link(reinterpret_cast<const char *>(block.data() + 157), kLinkLen);
        link.resize(std::strlen(link.c_str()));
        out.linkname = std::move(link);
        out.size = parse_octal(block.data() + 124, 12);
        out.mtime = parse_octal(block.data() + 136, 12);
        out.mode = static_cast<uint32_t>(parse_octal(block.data() + 100, 8) & 0xFFFFu);
        out.typeflag = static_cast<char>(block[156]);
        return Result<void>::success();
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

    /// @brief Sink over the raw bytes of one entry (tar stores verbatim).
    class SliceSink final : public DecompressSink {
      public:
        SliceSink(std::FILE *file, uint64_t offset, uint64_t size, int64_t declared, CrcCheck crc)
            : file_(file), offset_(offset), size_(size), declared_(declared), crc_(crc) {
            seek_to(file_, offset_);
        }

        auto read(uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
            const uint64_t left = size_ - done_;
            got = static_cast<std::size_t>(want < left ? want : left);
            if (got != 0 && std::fread(out, 1, got, file_) != got) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "tar: entry payload read failed"));
            }
            done_ += got;
            return Result<void>::success();
        }

        auto finish() -> Result<void> override {
            if (done_ != size_) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "tar: entry size mismatch"));
            }
            (void)crc_;  // tar has no entry checksum; size agreement is the only verdict
            if (declared_ >= 0 && static_cast<uint64_t>(declared_) != size_) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "tar: declared size mismatch"));
            }
            return Result<void>::success();
        }

        [[nodiscard]] auto bytes_done() const noexcept -> uint64_t override { return done_; }

      private:
        std::FILE *file_;
        uint64_t offset_;
        uint64_t size_;
        int64_t declared_;
        CrcCheck crc_;
        uint64_t done_ = 0;
    };

    std::string path_;
    std::FILE *file_ = nullptr;
    uint64_t total_bytes_ = 0;
    std::vector<TarEntry> entries_;
    bool header_ok_ = false;
};

/// @brief ReaderFactory hook for the format registry.
auto open_tar(const OpenOptions &options) -> Result<std::unique_ptr<IArchiveReader>> {
    auto reader = std::make_unique<TarReader>(options.path);
    if (auto started = reader->open(); !started) {
        return Result<std::unique_ptr<IArchiveReader>>::failure(started.error());
    }
    return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
}

}  // namespace

void register_container() {
    if (auto reg = FormatRegistry::instance().register_reader(Format::Tar, open_tar); !reg) {
        log::error(log::Channel::Format, "tar reader registration rejected: " + reg.error().message);
    }
}

}  // namespace az::format::tar
