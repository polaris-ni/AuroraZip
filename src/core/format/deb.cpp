/// @file src/core/format/deb.cpp
/// @brief Debian package reader: the `ar` container around control.tar/data.tar (T1.6).
///
/// A `.deb` is a SysV/GNU `ar` archive with three members: `debian-binary`,
/// `control.tar.*` and `data.tar.*`. This reader lists exactly those members with their
/// sizes, timestamps and modes, and hands out the member bytes untransformed -- the tar
/// inside is the caller's next step, the same way 7-Zip and libarchive present a `.deb`.
///
/// Both long-name conventions are understood because real packages ship one or the other
/// depending on the `ar` implementation: GNU (`//` name table, members reference
/// `/<offset>`) and BSD (`#1/<len>`, name stored as the first bytes of the data).
/// `ar` is also used for static libraries; `probe()` only maps the magic onto this format
/// when the name says `.deb`, so a stray `.a` is not silently presented as a package.

#include <algorithm>
#include <array>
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

namespace az::format::deb {
namespace {

constexpr std::size_t AURORA_K_MAGIC_BYTES = 8;
constexpr std::size_t AURORA_K_HEADER_BYTES = 60;
constexpr std::size_t AURORA_K_CHUNK_BYTES = std::size_t{1} << 16;
constexpr std::size_t AURORA_K_NAME_FIELD = 16;

constexpr std::array<std::uint8_t, AURORA_K_MAGIC_BYTES> AURORA_K_MAGIC = {'!', '<', 'a', 'r', 'c', 'h', '>', '\n'};
constexpr std::array<std::uint8_t, 2> AURORA_K_MEMBER_MAGIC = {'`', '\n'};

int seek_to(std::FILE *file, std::uint64_t pos) {
#ifdef _WIN32
    return _fseeki64(file, static_cast<std::int64_t>(pos), SEEK_SET);
#else
    return fseeko(file, static_cast<off_t>(pos), SEEK_SET);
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

/// @brief Trim the space padding ar uses inside every header field.
auto trim_field(std::span<const std::uint8_t> field) -> std::string {
    std::string text;
    text.reserve(field.size());
    for (const std::uint8_t byte : field) {
        if (byte != ' ' && byte != '\0') {
            text.push_back(static_cast<char>(byte));
        }
    }
    return text;
}

auto parse_decimal(const std::string &text) -> std::uint64_t {
    std::uint64_t value = 0;
    for (const char character : text) {
        if (character < '0' || character > '9') {
            return 0;
        }
        value = (value * 10) + static_cast<std::uint64_t>(character - '0');
    }
    return value;
}

auto parse_octal(const std::string &text) -> std::uint32_t {
    std::uint32_t value = 0;
    for (const char character : text) {
        if (character < '0' || character > '7') {
            return value;
        }
        value = (value * 8) + static_cast<std::uint32_t>(character - '0');
    }
    return value;
}

/// @brief One archive member, ready for `list()`.
struct Member {
    std::uint64_t data_offset = 0;
    std::uint64_t size = 0;
    std::uint32_t mode = 0;
    std::uint64_t mtime = 0;
    std::string name;
};

/// @brief Stored bytes of one member.
class RegionSink final : public DecompressSink {
  public:
    RegionSink(std::FILE *file, std::uint64_t offset, std::uint64_t size) : file_(file), offset_(offset), size_(size) {
        seek_or_fail(file_, offset_);
    }

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        const std::uint64_t left = size_ - done_;
        got = static_cast<std::size_t>(want < left ? want : left);
        if (got != 0 && !read_exact(file_, out, got)) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: member payload read failed"));
        }
        done_ += got;
        return Result<void>::success();
    }

    auto finish() -> Result<void> override {
        if (done_ != size_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: member shorter than declared"));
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

class ArReader final : public IArchiveReader {
  public:
    explicit ArReader(std::string path) : path_(std::move(path)) {}

    ~ArReader() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    ArReader(const ArReader &) = delete;
    auto operator=(const ArReader &) -> ArReader & = delete;
    ArReader(ArReader &&) = delete;
    auto operator=(ArReader &&) -> ArReader & = delete;

    auto open() -> Result<void> {
        file_ = open_read_only(path_);
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "cannot open archive: " + path_, "check the path and read permission"));
        }
        if (seek_to(file_, 0) != 0 || !read_exact(file_, magic_.data(), magic_.size())) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: global header unreadable"));
        }
        if (std::memcmp(magic_.data(), AURORA_K_MAGIC.data(), AURORA_K_MAGIC.size()) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: !<arch> signature missing"));
        }
        // Size the file while the handle is at 8 bytes.
        if (seek_to(file_, AURORA_K_MAGIC_BYTES) != 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: not a seekable file"));
        }
#ifdef _WIN32
        if (::_fseeki64(file_, 0, SEEK_END) != 0) {
#else
        if (fseeko(file_, 0, SEEK_END) != 0) {
#endif
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: cannot size the file"));
        }
        total_bytes_ = file_size(file_);
        auto members = parse_members();
        if (!members) {
            return Result<void>::failure(members.error());
        }
        ready_ = true;
        log::debug(log::Channel::Format, "ar opened entries=" + std::to_string(members_.size()), 0);
        return Result<void>::success();
    }

    auto list() -> Result<std::vector<EntryInfo>> override {
        if (!ready_) {
            return Result<std::vector<EntryInfo>>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: archive not opened"));
        }
        std::vector<EntryInfo> out;
        out.reserve(members_.size());
        for (const Member &member : members_) {
            EntryInfo info;
            info.path = member.name;
            info.kind = EntryKind::File;
            info.size = static_cast<std::int64_t>(member.size);
            info.packed_size = static_cast<std::int64_t>(member.size);
            info.mtime = member.mtime;
            info.mode = member.mode;
            out.push_back(std::move(info));
        }
        return Result<std::vector<EntryInfo>>::success(std::move(out));
    }

    auto open_entry(std::size_t idx, const PasswordRef &password) -> Result<std::unique_ptr<DecompressSink>> override {
        static_cast<void>(password);  // ar has no payload encryption
        if (!ready_) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "ar: archive not opened"));
        }
        if (idx >= members_.size()) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "ar: entry index out of range"));
        }
        const Member &member = members_[idx];
        return Result<std::unique_ptr<DecompressSink>>::success(
            std::make_unique<RegionSink>(file_, member.data_offset, member.size));
    }

    [[nodiscard]] auto meta() const -> Result<ArchiveMeta> override {
        if (!ready_) {
            return Result<ArchiveMeta>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: archive not opened"));
        }
        ArchiveMeta meta;
        meta.format = Format::Deb;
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
    auto parse_members() -> Result<void> {
        std::uint64_t cursor = AURORA_K_MAGIC_BYTES;
        while (cursor + AURORA_K_HEADER_BYTES <= total_bytes_) {
            std::array<std::uint8_t, AURORA_K_HEADER_BYTES> header{};
            if (!seek_or_fail(file_, cursor) || !read_exact(file_, header.data(), header.size())) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: member header unreadable"));
            }
            const std::span<const std::uint8_t> view(header);
            if (std::memcmp(view.subspan(58).data(), AURORA_K_MEMBER_MAGIC.data(), AURORA_K_MEMBER_MAGIC.size()) != 0) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: member header magic missing"));
            }
            const std::string field_name = trim_field(view.first(AURORA_K_NAME_FIELD));
            // ar writes "name/" in the 16-byte field; the trailer slash is framing, not name.
            std::string raw_name = field_name;
            if (raw_name.size() > 1 && raw_name.ends_with('/') && raw_name != "//") {
                raw_name.pop_back();
            }
            const std::uint64_t size = parse_decimal(trim_field(view.subspan(48, 10)));
            const std::uint32_t mode = parse_octal(trim_field(view.subspan(40, 8)));
            const std::uint64_t mtime = parse_decimal(trim_field(view.subspan(16, 12)));
            const std::uint64_t data_offset = cursor + AURORA_K_HEADER_BYTES;
            if (data_offset + size > total_bytes_) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: member runs past the file"));
            }

            if (field_name == "//") {
                // GNU name table: names are "name/\n" and members reference them by offset.
                std::vector<std::uint8_t> table(static_cast<std::size_t>(size));
                if (size != 0 && !seek_or_fail(file_, data_offset)) {
                    return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: name table unreadable"));
                }
                if (size != 0 && !read_exact(file_, table.data(), table.size())) {
                    return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: name table unreadable"));
                }
                const std::span<const std::uint8_t> table_view(table);
                // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): 名字表是原样字节，按 char 视图交给 std::string
                long_names_.assign(reinterpret_cast<const char *>(table_view.data()), table_view.size());
                cursor = data_offset + size + (size % 2);
                continue;
            }

            if (field_name == "/") {
                // Symbol table: not a member users extract.
                cursor = data_offset + size + (size % 2);
                continue;
            }

            Member member;
            member.data_offset = data_offset;
            member.size = size;
            member.mode = mode;
            member.mtime = mtime;
            if (raw_name.starts_with("#1/")) {
                // BSD long name: the name is the first N bytes of the data.
                const auto length = parse_decimal(raw_name.substr(3));
                if (length > size || length > AURORA_K_MAX_BSD_NAME) {
                    return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: BSD name length out of range"));
                }
                std::vector<std::uint8_t> raw(static_cast<std::size_t>(length));
                if (length != 0 && (!seek_or_fail(file_, data_offset) || !read_exact(file_, raw.data(), raw.size()))) {
                    return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: BSD long name unreadable"));
                }
                const std::span<const std::uint8_t> name_view(raw);
                // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): 成员名是原样字节，按 char 视图交给 std::string
                member.name.assign(reinterpret_cast<const char *>(name_view.data()), name_view.size());
                member.name = trim_trailing_slash(member.name);
                member.data_offset = data_offset + length;
                member.size = size - length;
            } else if (raw_name.starts_with('/') && raw_name.size() > 1) {
                member.name = resolve_long_name(parse_decimal(raw_name.substr(1)));
                if (member.name.empty()) {
                    return Result<void>::failure(
                        make_error(AzErrorCode::FormatCorrupt, "ar: member references a missing long name"));
                }
            } else {
                member.name = trim_trailing_slash(raw_name);
            }
            if (member.name.empty()) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "ar: member has an empty name"));
            }
            members_.push_back(std::move(member));
            cursor = data_offset + size + (size % 2);
        }
        return Result<void>::success();
    }

    static auto trim_trailing_slash(std::string name) -> std::string {
        if (name.size() > 1 && name.ends_with('/')) {
            name.pop_back();
        }
        return name;
    }

    [[nodiscard]] auto resolve_long_name(std::uint64_t offset) const -> std::string {
        if (offset >= long_names_.size()) {
            return {};
        }
        const std::span<const char> table(long_names_);
        const auto tail = table.subspan(static_cast<std::size_t>(offset));
        const auto end = std::find(tail.begin(), tail.end(), '\n');
        std::string name(tail.begin(), end);
        return trim_trailing_slash(std::move(name));
    }

    static constexpr std::uint64_t AURORA_K_MAX_BSD_NAME = 4096;

    std::string path_;
    std::FILE *file_ = nullptr;
    std::uint64_t total_bytes_ = 0;
    std::array<std::uint8_t, AURORA_K_MAGIC_BYTES> magic_{};
    std::string long_names_;  ///< GNU `//` table, raw
    std::vector<Member> members_;
    bool ready_ = false;
};

auto open_ar(const OpenOptions &options) -> Result<std::unique_ptr<IArchiveReader>> {
    auto reader = std::make_unique<ArReader>(options.path);
    if (auto opened = reader->open(); !opened) {
        return Result<std::unique_ptr<IArchiveReader>>::failure(opened.error());
    }
    return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
}

}  // namespace

void register_container() {
    if (auto reg = FormatRegistry::instance().register_reader(Format::Deb, open_ar); !reg) {
        log::error(log::Channel::Format, "deb reader registration rejected: " + reg.error().message);
    }
}

}  // namespace az::format::deb
