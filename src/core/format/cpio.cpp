/// @file src/core/format/cpio.cpp
/// @brief Standalone cpio reader (TASK.md T1.6, FR-FMT-05).
///
/// A `.cpio` is a flat byte stream of headers plus payloads, so the reader is thin: the
/// record grammar lives in `cpio_records.h` (shared verbatim with the RPM payload), and
/// this file adds the file source, the per-entry region sink and the capability record.
///
/// Supported: `newc` (070701) and `crc` (070702) -- what GNU cpio and every RPM payload
/// write -- plus `odc` (070707). Binary cpio is refused as `format-unsupported` by the
/// shared parser rather than reported as corruption.
///
/// Notes kept honest: `crc` archives carry a per-file byte sum this reader does not
/// re-verify (the record is decoded, not the checksum), and hard links appear as their
/// zero-size entries because cpio stores the content on the first link only. Both are
/// properties of the format, not gaps in the listing.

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

#include "cpio_records.h"

namespace az::format::cpio {
namespace {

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

/// @brief Pull source over the archive file, consumed forward from byte zero.
class FileSource {
  public:
    explicit FileSource(std::FILE *file) : file_(file) {}

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> {
        got = 0;
        if (want != 0) {
            const std::size_t read = std::fread(out, 1, want, file_);
            if (read != want && std::ferror(file_) != 0) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cpio: payload read failed"));
            }
            got = read;
        }
        return Result<void>::success();
    }

  private:
    std::FILE *file_;
};

/// @brief Stored bytes of one member: a plain region of the file.
class RegionSink final : public DecompressSink {
  public:
    RegionSink(std::FILE *file, std::uint64_t offset, std::uint64_t size) : file_(file), offset_(offset), size_(size) {
        seek_or_fail(file_, offset_);
    }

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        const std::uint64_t left = size_ - done_;
        got = static_cast<std::size_t>(want < left ? want : left);
        if (got != 0 && !read_exact(file_, out, got)) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cpio: member payload read failed"));
        }
        done_ += got;
        return Result<void>::success();
    }

    auto finish() -> Result<void> override {
        if (done_ != size_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cpio: member shorter than declared"));
        }
        return Result<void>::success();
    }

    [[nodiscard]] auto bytes_done() const noexcept -> std::uint64_t override { return done_; }

  private:
    std::FILE *file_;
    std::uint64_t offset_;
    std::uint64_t size_;
    std::uint64_t done_ = 0;
};

class CpioReader final : public IArchiveReader {
  public:
    explicit CpioReader(std::string path) : path_(std::move(path)) {}

    ~CpioReader() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    CpioReader(const CpioReader &) = delete;
    auto operator=(const CpioReader &) -> CpioReader & = delete;
    CpioReader(CpioReader &&) = delete;
    auto operator=(CpioReader &&) -> CpioReader & = delete;

    auto open() -> Result<void> {
        file_ = open_read_only(path_);
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "cannot open archive: " + path_, "check the path and read permission"));
        }
        if (seek_end(file_) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cpio: cannot size the file"));
        }
        total_bytes_ = file_size(file_);
        if (!seek_or_fail(file_, 0)) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cpio: not a seekable file"));
        }
        FileSource source(file_);
        auto parsed = detail::parse_cpio(source, "cpio");
        if (!parsed) {
            return Result<void>::failure(parsed.error());
        }
        listing_ = std::move(parsed.value());
        if (listing_.consumed > total_bytes_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cpio: archive runs past the file"));
        }
        for (const detail::CpioEntry &entry : listing_.entries) {
            if (entry.data_offset > total_bytes_ || entry.size > total_bytes_ - entry.data_offset) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "cpio: member runs past the file"));
            }
        }
        ready_ = true;
        log::debug(log::Channel::Format, "cpio opened entries=" + std::to_string(listing_.entries.size()), 0);
        return Result<void>::success();
    }

    auto list() -> Result<std::vector<EntryInfo>> override {
        if (!ready_) {
            return Result<std::vector<EntryInfo>>::failure(make_error(AzErrorCode::FormatCorrupt, "cpio: archive not opened"));
        }
        std::vector<EntryInfo> out;
        out.reserve(listing_.entries.size());
        for (const detail::CpioEntry &entry : listing_.entries) {
            EntryInfo info;
            info.path = entry.name;
            info.kind = entry.kind;
            info.size = entry.kind == EntryKind::File ? static_cast<std::int64_t>(entry.size) : 0;
            info.packed_size = entry.kind == EntryKind::File ? static_cast<std::int64_t>(entry.size) : 0;
            info.mtime = entry.mtime;
            info.mode = entry.mode & 0xFFFU;
            info.link_target = entry.link_target;
            out.push_back(std::move(info));
        }
        return Result<std::vector<EntryInfo>>::success(std::move(out));
    }

    auto open_entry(std::size_t idx, const PasswordRef &password) -> Result<std::unique_ptr<DecompressSink>> override {
        static_cast<void>(password);  // cpio has no payload encryption
        if (!ready_) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "cpio: archive not opened"));
        }
        if (idx >= listing_.entries.size()) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "cpio: entry index out of range"));
        }
        const detail::CpioEntry &entry = listing_.entries[idx];
        if (entry.kind != EntryKind::File) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatUnsupported, "cpio: entry carries no payload",
                           "directories and links are created from the listing, not decoded"));
        }
        return Result<std::unique_ptr<DecompressSink>>::success(
            std::make_unique<RegionSink>(file_, entry.data_offset, entry.size));
    }

    [[nodiscard]] auto meta() const -> Result<ArchiveMeta> override {
        if (!ready_) {
            return Result<ArchiveMeta>::failure(make_error(AzErrorCode::FormatCorrupt, "cpio: archive not opened"));
        }
        ArchiveMeta meta;
        meta.format = Format::Cpio;
        meta.entry_count = listing_.entries.size();
        std::uint64_t total = 0;
        std::uint64_t packed = 0;
        for (const detail::CpioEntry &entry : listing_.entries) {
            if (entry.kind == EntryKind::File) {
                total += entry.size;
                packed += entry.size;
            }
        }
        meta.total_size = static_cast<std::int64_t>(total);
        meta.packed_size = static_cast<std::int64_t>(packed);
        return Result<ArchiveMeta>::success(meta);
    }

  private:
    std::string path_;
    std::FILE *file_ = nullptr;
    std::uint64_t total_bytes_ = 0;
    detail::CpioListing listing_;
    bool ready_ = false;
};

auto open_cpio(const OpenOptions &options) -> Result<std::unique_ptr<IArchiveReader>> {
    auto reader = std::make_unique<CpioReader>(options.path);
    if (auto opened = reader->open(); !opened) {
        return Result<std::unique_ptr<IArchiveReader>>::failure(opened.error());
    }
    return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
}

}  // namespace

void register_container() {
    if (auto reg = FormatRegistry::instance().register_reader(Format::Cpio, open_cpio); !reg) {
        log::error(log::Channel::Format, "cpio reader registration rejected: " + reg.error().message);
    }
}

}  // namespace az::format::cpio
