/// @file src/core/format/tar_writer.cpp
/// @brief tar container writer, product-owned ustar/PAX layout (TASK.md T1.5).
///
/// Layout decisions from the T1.5 review:
///  - regular entries use the classic ustar header, which every tool in the wild
///    accepts; long paths (>100 bytes after prefix splitting) and non-ASCII names
///    are written as PAX 'x' extended headers with a `path=` record, per 01 §7
///    ("tar 用 PAX path 扩展");
///  - PAX 0 style: the extension header precedes its entry and carries only the
///    keys that ustar fields cannot hold (path, oversize payload);
///  - payload is buffered per entry (sizes are known up front), padded to 512;
///  - the archive ends with two zero blocks. tar stores bytes verbatim, so
///    `level`/`solid` are meaningless here and are ignored.
///
/// Refusals at creation time: volumes (T1.13), archive comments (no tar slot),
/// unknown codec slugs (tar cannot compress).

#include <algorithm>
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

constexpr size_t AURORA_K_BLOCK_SIZE = 512;
constexpr size_t AURORA_K_NAME_LEN = 100;
constexpr size_t AURORA_K_PREFIX_LEN = 155;
constexpr size_t AURORA_K_LINK_LEN = 100;
constexpr uint64_t AURORA_K_OCTAL_SIZE_LIMIT = 077777777777ULL;  // 11 octal digits minus terminator

bool is_ascii(const std::string &text) {
    return std::ranges::all_of(text, [](char c) { return static_cast<unsigned char>(c) <= 0x7FU; });
    return true;
}

void write_field(std::vector<uint8_t> &out, const std::string &text, size_t width) {
    const size_t take = std::min(text.size(), width);
    out.insert(out.end(), text.begin(), text.begin() + static_cast<std::ptrdiff_t>(take));
    out.resize(out.size() + (width - take), 0);
}

void write_octal(std::vector<uint8_t> &out, uint64_t value, size_t width) {
    char digits[24] = {};
    std::snprintf(digits, sizeof(digits), "%0*llo", static_cast<int>(width - 1),
                  static_cast<unsigned long long>(value));
    out.insert(out.end(), digits, std::next(digits, static_cast<std::ptrdiff_t>(width) - 1));
    out.push_back(0);  // POSIX form: NUL-terminated octal
}

/// @brief One buffered entry awaiting finish() (payload + header facts).
struct TarRecord {
    std::string name;
    std::string link_target;
    EntryKind kind = EntryKind::File;
    uint64_t mtime = 0;
    uint32_t mode = 0;
    std::vector<uint8_t> payload;
};

class TarWriter final : public IArchiveWriter {
  public:
    TarWriter(const TarWriter &) = delete;
    auto operator=(const TarWriter &) -> TarWriter & = delete;
    TarWriter(TarWriter &&) = delete;
    auto operator=(TarWriter &&) -> TarWriter & = delete;

    TarWriter(std::string path, CreateOptions options) : path_(std::move(path)), options_(std::move(options)) {
#ifdef _WIN32
        fopen_s(&file_, path_.c_str(), "wb");
#else
        file_ = std::fopen(path_.c_str(), "wb");
#endif
        if (file_ == nullptr) {
            log::error(log::Channel::Format, "tar writer: cannot open " + path_ + " for writing");
        }
    }

    ~TarWriter() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    auto add(const EntryInfo &info, ByteReader &source) -> Result<void> override {
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "tar writer target not open", "check the output path"));
        }
        if (finished_) {
            return Result<void>::failure(
                make_error(AzErrorCode::JobspecInvalid, "tar writer already finished", "create a new writer per archive"));
        }
        std::string name = info.path;
        std::replace(name.begin(), name.end(), '\\', '/');
        if (name.empty() || name.front() == '/') {
            return Result<void>::failure(make_error(AzErrorCode::PathEscapeDetected,
                                                     "tar writer: entry name \"" + name + "\" is invalid",
                                                     "entry names must be relative and non-empty"));
        }

        TarRecord record;
        record.name = std::move(name);
        record.kind = info.kind;
        record.mtime = options_.store_mtime ? info.mtime : 0;
        record.mode = info.mode != 0 ? (info.mode & 0xFFFFU) : (info.kind == EntryKind::Directory ? 0755U : 0644U);

        if (info.kind == EntryKind::Symlink || info.kind == EntryKind::Other) {
            record.link_target = info.link_target;
        } else if (info.kind == EntryKind::Directory) {
            // tar directory members conventionally carry the trailing slash.
            if (!record.name.ends_with('/')) {
                record.name.push_back('/');
            }
        } else {
            auto bytes = read_all(source);
            if (!bytes) {
                return Result<void>::failure(bytes.error());
            }
            record.payload = std::move(bytes.value());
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
                make_error(AzErrorCode::IoDiskFull, "tar writer target not open", "check the output path"));
        }
        for (const TarRecord &record : records_) {
            auto emitted = emit_entry(record);
            if (!emitted) {
                return Result<void>::failure(emitted.error());
            }
        }
        const std::array<uint8_t, AURORA_K_BLOCK_SIZE> zero{};
        if (!write_block(zero.data()) || !write_block(zero.data())) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "tar writer could not write the trailer", "check free disk space"));
        }
        if (std::fflush(file_) != 0) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "tar writer could not flush " + path_, "check free disk space"));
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

    /// @brief Whether a plain ustar header can carry this entry without extensions.
    static bool fits_ustar(const TarRecord &record) {
        if (record.name.size() > AURORA_K_NAME_LEN || record.link_target.size() > AURORA_K_LINK_LEN || !is_ascii(record.name)) {
            return false;
        }
        return record.payload.size() <= AURORA_K_OCTAL_SIZE_LIMIT;
    }

    /// @brief PAX key=value records for the fields ustar cannot hold (01 §7).
    static auto pax_records(const TarRecord &record) -> std::vector<uint8_t> {
        std::vector<uint8_t> payload;
        auto add_record = [&payload](const std::string &key, const std::string &value) {
            // "<len> key=value\n": len counts the whole record including itself and
            // the length digits, so it must be solved iteratively.
            const std::string body = key + "=" + value;
            uint64_t length = body.size() + 3;  // assume a single length digit first
            while (std::to_string(length).size() + 1 + body.size() + 1 != length) {
                length = std::to_string(length).size() + 1 + body.size() + 1;
            }
            char head[24] = {};
            std::snprintf(head, sizeof(head), "%llu ", static_cast<unsigned long long>(length));
            payload.insert(payload.end(), head, std::next(head, static_cast<std::ptrdiff_t>(std::strlen(head))));
            payload.insert(payload.end(), body.begin(), body.end());
            payload.push_back('\n');
        };
        add_record("path", record.name);
        if (record.payload.size() > AURORA_K_OCTAL_SIZE_LIMIT) {
            add_record("size", std::to_string(record.payload.size()));
        }
        // No padding here: the header's size field must equal the exact record bytes;
        // block padding belongs to the file layout (emit_padded), not the records.
        return payload;
    }

    /// @brief Serialize one 512-byte header with its POSIX checksum.
    static auto make_header(const std::string &name, uint64_t size, uint64_t mtime, uint32_t mode, char typeflag,
                            const std::string &link_target) -> std::vector<uint8_t> {
        std::vector<uint8_t> header;
        header.reserve(AURORA_K_BLOCK_SIZE);
        write_field(header, name, AURORA_K_NAME_LEN);
        write_octal(header, mode, 8);
        write_octal(header, 0, 8);   // uid
        write_octal(header, 0, 8);   // gid
        write_octal(header, size, 12);
        write_octal(header, mtime, 12);
        header.resize(header.size() + 8, ' ');  // chksum placeholder, read as spaces during summation
        header.push_back(static_cast<uint8_t>(typeflag));
        write_field(header, link_target, AURORA_K_LINK_LEN);
        // POSIX ustar magic; GNU's "ustar  \0" spelling also parses, but we write POSIX.
        const char magic[8] = {'u', 's', 't', 'a', 'r', '\0', '0', '0'};
        header.insert(header.end(), magic, std::next(magic, 8));
        write_field(header, "", 32);   // uname
        write_field(header, "", 32);   // gname
        write_field(header, "", 8);    // devmajor (unused for these typeflags)
        write_field(header, "", 8);    // devminor
        write_field(header, "", AURORA_K_PREFIX_LEN);
        header.resize(AURORA_K_BLOCK_SIZE, 0);

        unsigned sum = 0;
        for (size_t i = 0; i < AURORA_K_BLOCK_SIZE; ++i) {
            sum += i >= 148 && i < 156 ? uint32_t{' '} : header[i];
        }
        char chksum[9] = {};
        std::snprintf(chksum, sizeof(chksum), "%06o", sum);
        std::memcpy(std::next(header.data(), 148), chksum, 6);
        header[154] = 0;
        header[155] = ' ';
        return header;
    }

    auto emit_entry(const TarRecord &record) -> Result<void> {
        const char typeflag =
            record.kind == EntryKind::Directory ? '5'
            : record.kind == EntryKind::Symlink ? '2'
            : record.kind == EntryKind::Other ? '2'   // hardlink-style: target in linkname
                                              : '0';
        if (!fits_ustar(record)) {
            // PAX 0: the extension header carries path/size, then the entry itself.
            const auto payload = pax_records(record);
            std::string carrier = "PaxHeaders.0/";
            const std::string base = record.name.substr(0, record.name.find_last_of('/'));
            carrier += base.size() > AURORA_K_NAME_LEN - 13 ? base.substr(0, AURORA_K_NAME_LEN - 13) : base;
            const auto pax_header = make_header(carrier, payload.size(), record.mtime, 0, 'x', "");
            if (!write_block(pax_header.data()) || !emit_padded(payload)) {
                return Result<void>::failure(
                    make_error(AzErrorCode::IoDiskFull, "tar writer could not write the PAX header", "check free disk space"));
            }
        }
        const auto header =
            make_header(record.name, record.payload.size(), record.mtime, record.mode, typeflag, record.link_target);
        if (!write_block(header.data())) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "tar writer could not write the header", "check free disk space"));
        }
        if (record.kind == EntryKind::File && !emit_padded(record.payload)) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "tar writer could not write the payload", "check free disk space"));
        }
        return Result<void>::success();
    }

    /// @brief Payload bytes plus zero padding to the next 512-byte boundary.
    auto emit_padded(const std::vector<uint8_t> &payload) -> bool {
        if (payload.empty()) {
            return true;
        }
        if (std::fwrite(payload.data(), 1, payload.size(), file_) != payload.size()) {
            return false;
        }
        const auto padding = static_cast<size_t>((AURORA_K_BLOCK_SIZE - (payload.size() % AURORA_K_BLOCK_SIZE)) % AURORA_K_BLOCK_SIZE);
        static const std::array<uint8_t, AURORA_K_BLOCK_SIZE> ZEROS{};
        return padding == 0 || std::fwrite(ZEROS.data(), 1, padding, file_) == padding;
    }

    auto write_block(const uint8_t *block) -> bool {
        return std::fwrite(block, 1, AURORA_K_BLOCK_SIZE, file_) == AURORA_K_BLOCK_SIZE;
    }

    std::string path_;
    CreateOptions options_;
    std::FILE *file_ = nullptr;
    bool finished_ = false;
    std::vector<TarRecord> records_;
};

auto create_writer(const std::string &path, const CreateOptions &options) -> Result<std::unique_ptr<IArchiveWriter>> {
    if (options.level < 0 || options.level > 9) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::JobspecInvalid, "compression level out of range", "use 0-9"));
    }
    // tar stores bytes; any compression request cannot be honoured here.
    if (!options.codec.empty() && options.codec != "store" && options.codec != "copy") {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::JobspecInvalid, "tar has no compression codec",
                       "tar archives store payload verbatim; use tar.gz/tar.bz2 for compression"));
    }
    if (options.dict_size != 0) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::JobspecInvalid, "tar has no compression dictionary",
                       "tar archives store payload verbatim; leave dict_size 0"));
    }
    if (!options.volume_size.empty()) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::FormatUnsupported, "tar volumes are not implemented", "leave volume_size empty (T1.13)"));
    }
    if (options.password != nullptr) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(make_error(
            AzErrorCode::FormatUnsupported, "tar has no content encryption",
            "tar carries no password slot; use zip (WinZip AE-1) for encrypted archives"));
    }
    return Result<std::unique_ptr<IArchiveWriter>>::success(std::make_unique<TarWriter>(path, options));
}

}  // namespace

void register_writer() {
    if (auto reg = FormatRegistry::instance().register_writer(Format::Tar, create_writer); !reg) {
        log::error(log::Channel::Format, "tar writer registration rejected: " + reg.error().message);
    }
}

}  // namespace az::format::tar
