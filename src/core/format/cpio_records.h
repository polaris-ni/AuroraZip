#pragma once

/// @file src/core/format/cpio_records.h
/// @brief Shared cpio record parser (engine-internal, T1.6 second batch).
///
/// Two places in the tree read cpio: the standalone `.cpio` reader (`cpio.cpp`) and the
/// RPM payload (`rpm.cpp`). The record grammar is identical, only the byte source differs
/// -- a file for one, a decompressor for the other -- so it lives here once as a template
/// over a pull source. Keeping one parser also means the RPM listing and a plain `.cpio`
/// listing cannot drift apart in name normalization or mode mapping.
///
/// Supported flavours:
///  - `newc` (070701) and `crc` (070702): the 110-byte ASCII-hex header GNU cpio writes by
///    default, 4-byte alignment;
///  - `odc` (070707): the older 76-byte ASCII-octal header, 2-byte alignment.
/// The binary flavour (magic 0x71C7) is refused with `format-unsupported` instead of being
/// reported as corruption -- those archives exist, this reader just does not decode them.
///
/// The parser only consumes bytes forward and reports each payload's offset in the
/// plaintext coordinate system, which is what the sinks need to seek to.

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "az/error.h"
#include "az/format/archive.h"

namespace az::format::detail {

/// @brief Which cpio header grammar a stream uses.
enum class CpioFlavor : std::uint8_t {
    Newc = 0,  ///< 070701
    Crc,       ///< 070702, same layout plus a byte-sum field
    Odc,       ///< 070707, ASCII octal fields
};

/// @brief One parsed member, with its payload located in the plaintext stream.
struct CpioEntry {
    std::uint64_t data_offset = 0;  ///< stream offset of the payload
    std::uint64_t size = 0;         ///< payload bytes
    std::uint64_t mtime = 0;        ///< Unix seconds
    std::uint32_t mode = 0;         ///< full POSIX mode word (type bits included)
    EntryKind kind = EntryKind::File;
    std::string name;               ///< normalized name; never empty (root is dropped)
    std::string link_target;        ///< symlink target, empty otherwise
};

/// @brief Whole listing plus the flavour that produced it.
struct CpioListing {
    CpioFlavor flavor = CpioFlavor::Newc;
    std::uint64_t consumed = 0;  ///< stream bytes walked, trailer and padding included
    std::vector<CpioEntry> entries;
};

constexpr std::size_t AURORA_K_CPIO_NEWC_HEADER_BYTES = 110;
constexpr std::size_t AURORA_K_CPIO_ODC_HEADER_BYTES = 76;
constexpr std::size_t AURORA_K_CPIO_MAGIC_BYTES = 6;
constexpr std::size_t AURORA_K_CPIO_MAX_NAME_BYTES = 65536;
constexpr std::size_t AURORA_K_CPIO_MAX_LINK_BYTES = 65536;
constexpr std::size_t AURORA_K_CPIO_SCRATCH_BYTES = std::size_t{64} * 1024;

constexpr std::uint32_t AURORA_K_CPIO_TYPE_MASK = 0xF000U;
constexpr std::uint32_t AURORA_K_CPIO_TYPE_DIRECTORY = 0x4000U;
constexpr std::uint32_t AURORA_K_CPIO_TYPE_REGULAR = 0x8000U;
constexpr std::uint32_t AURORA_K_CPIO_TYPE_SYMLINK = 0xA000U;

namespace cpio_detail {

/// @brief Parse a fixed-width field as base 8/16/10; false on any foreign byte.
inline auto parse_field(std::span<const std::uint8_t> field, int base, std::uint64_t &value) -> bool {
    value = 0;
    for (const std::uint8_t byte : field) {
        std::uint32_t digit = 0;
        if (byte >= '0' && byte <= '9') {
            digit = byte - '0';
        } else if (base == 16 && byte >= 'a' && byte <= 'f') {
            digit = byte - 'a' + 10;
        } else if (base == 16 && byte >= 'A' && byte <= 'F') {
            digit = byte - 'A' + 10;
        } else {
            return false;
        }
        if (digit >= static_cast<std::uint32_t>(base)) {
            return false;
        }
        value = (value * static_cast<std::uint64_t>(base)) + digit;
    }
    return true;
}

/// @brief Strip the "./" prefix cpio writes and the trailing slash directories carry.
inline auto normalize_name(const std::string &name) -> std::string {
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

/// @brief Type bits to `EntryKind`; anything that is not dir/regular/link is "other".
inline auto kind_of(std::uint32_t mode) noexcept -> EntryKind {
    switch (mode & AURORA_K_CPIO_TYPE_MASK) {
        case AURORA_K_CPIO_TYPE_DIRECTORY:
            return EntryKind::Directory;
        case AURORA_K_CPIO_TYPE_REGULAR:
            return EntryKind::File;
        case AURORA_K_CPIO_TYPE_SYMLINK:
            return EntryKind::Symlink;
        default:
            return EntryKind::Other;
    }
}

/// @brief Alignment for the flavour: newc/crc pad to 4, odc pads to 2.
inline auto alignment_of(CpioFlavor flavor) noexcept -> std::uint64_t {
    return flavor == CpioFlavor::Odc ? 2 : 4;
}

}  // namespace cpio_detail

/// @brief Walk a cpio stream to its trailer.
///
/// @tparam Source Pull source with `read(uint8_t*, size_t want, size_t &got) -> Result<void>`,
///         the same call shape `DecompressSink` and the RPM payload stream already have.
/// @param source Byte source, consumed sequentially from its current position.
/// @param context Error-message prefix ("cpio", "rpm").
/// @return Listing, or FormatCorrupt/FormatUnsupported describing the first bad record.
template <typename Source>
auto parse_cpio(Source &source, const std::string &context) -> Result<CpioListing> {
    using cpio_detail::alignment_of;
    using cpio_detail::kind_of;
    using cpio_detail::normalize_name;
    using cpio_detail::parse_field;

    CpioListing listing;
    std::uint64_t position = 0;

    const auto read_exact = [&source, &context](std::uint8_t *out, std::size_t want) -> Result<void> {
        std::size_t done = 0;
        while (done < want) {
            std::size_t got = 0;
            auto step = source.read(out + done, want - done, got);
            if (!step) {
                return Result<void>::failure(step.error());
            }
            if (got == 0) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, context + ": stream ended early"));
            }
            done += got;
        }
        return Result<void>::success();
    };

    const auto skip = [&](std::uint64_t bytes) -> Result<void> {
        std::array<std::uint8_t, AURORA_K_CPIO_SCRATCH_BYTES> scratch{};
        while (bytes != 0) {
            const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(bytes, scratch.size()));
            auto stepped = read_exact(scratch.data(), want);
            if (!stepped) {
                return stepped;
            }
            bytes -= want;
        }
        return Result<void>::success();
    };

    // Every record starts with its own 6-byte magic, so the read lives inside the loop.
    std::array<std::uint8_t, AURORA_K_CPIO_MAGIC_BYTES> magic{};
    const char *magic_text = nullptr;
    bool first_record = true;

    for (;;) {
        auto magic_step = read_exact(magic.data(), magic.size());
        if (!magic_step) {
            return Result<CpioListing>::failure(magic_step.error());
        }
        position += magic.size();
        const std::span<const std::uint8_t> magic_view(magic);
        if (first_record) {
            if (magic_view[0] == 0x71 && magic_view[1] == 0xC7) {
                return Result<CpioListing>::failure(
                    make_error(AzErrorCode::FormatUnsupported, context + ": binary cpio is not supported",
                               "repack with GNU cpio -H newc and read the result"));
            }
            if (std::equal(magic_view.begin(), magic_view.end(), "070701")) {
                listing.flavor = CpioFlavor::Newc;
                magic_text = "070701";
            } else if (std::equal(magic_view.begin(), magic_view.end(), "070702")) {
                listing.flavor = CpioFlavor::Crc;
                magic_text = "070702";
            } else if (std::equal(magic_view.begin(), magic_view.end(), "070707")) {
                listing.flavor = CpioFlavor::Odc;
                magic_text = "070707";
            } else {
                return Result<CpioListing>::failure(make_error(AzErrorCode::FormatCorrupt, context + ": cpio magic missing"));
            }
            first_record = false;
        } else if (!std::equal(magic_view.begin(), magic_view.end(), magic_text)) {
            return Result<CpioListing>::failure(make_error(AzErrorCode::FormatCorrupt, context + ": cpio record magic missing"));
        }
        const std::uint64_t align = alignment_of(listing.flavor);

        // Rest of the header: 104 bytes (13 8-digit fields) or 70 bytes (octal fields).
        const std::size_t rest = listing.flavor == CpioFlavor::Odc ? AURORA_K_CPIO_ODC_HEADER_BYTES - magic.size()
                                                                   : AURORA_K_CPIO_NEWC_HEADER_BYTES - magic.size();
        std::vector<std::uint8_t> header(rest);
        auto header_step = read_exact(header.data(), header.size());
        if (!header_step) {
            return Result<CpioListing>::failure(header_step.error());
        }
        position += rest;
        const std::span<const std::uint8_t> view(header);

        std::uint64_t mode = 0;
        std::uint64_t mtime = 0;
        std::uint64_t size = 0;
        std::uint64_t name_bytes = 0;
        if (listing.flavor != CpioFlavor::Odc) {
            // newc/crc: ino, mode, uid, gid, nlink, mtime, filesize, dev*, rdev*, namesize, check
            constexpr std::size_t field_bytes = 8;
            constexpr std::size_t field_count = 13;
            std::array<std::uint64_t, field_count> fields{};
            const std::span<std::uint64_t> field_view(fields);
            for (std::size_t i = 0; i < field_count; ++i) {
                if (!parse_field(view.subspan(i * field_bytes, field_bytes), 16, field_view[i])) {
                    return Result<CpioListing>::failure(
                        make_error(AzErrorCode::FormatCorrupt, context + ": cpio header field is not hexadecimal"));
                }
            }
            mode = fields[1];
            mtime = fields[5];
            size = fields[6];
            name_bytes = fields[11];
        } else {
            // odc: dev(6) ino(6) mode(6) uid(6) gid(6) nlink(6) rdev(6) mtime(11)
            // namesize(6) filesize(11), all octal.
            std::size_t at = 0;
            std::array<std::uint64_t, 10> fields{};
            const std::span<std::uint64_t> field_view(fields);
            for (std::size_t i = 0; i < field_view.size(); ++i) {
                const std::size_t width = (i == 0 || (i >= 1 && i <= 6) || i == 8) ? 6 : 11;
                if (!parse_field(view.subspan(at, width), 8, field_view[i])) {
                    return Result<CpioListing>::failure(
                        make_error(AzErrorCode::FormatCorrupt, context + ": cpio header field is not octal"));
                }
                at += width;
            }
            mode = fields[2];
            mtime = fields[7];
            name_bytes = fields[8];
            size = fields[9];
        }

        if (name_bytes == 0 || name_bytes > AURORA_K_CPIO_MAX_NAME_BYTES) {
            return Result<CpioListing>::failure(make_error(AzErrorCode::FormatCorrupt, context + ": cpio name length out of range"));
        }
        std::vector<std::uint8_t> raw_name(static_cast<std::size_t>(name_bytes));
        auto name_step = read_exact(raw_name.data(), raw_name.size());
        if (!name_step) {
            return Result<CpioListing>::failure(name_step.error());
        }
        position += raw_name.size();
        const std::uint64_t name_padding = (align - (position % align)) % align;
        if (name_padding != 0) {
            auto skipped = skip(name_padding);
            if (!skipped) {
                return Result<CpioListing>::failure(skipped.error());
            }
            position += name_padding;
        }

        const std::span<const std::uint8_t> name_view(raw_name);
        const auto nul = std::find(name_view.begin(), name_view.end(), static_cast<std::uint8_t>(0));
        // cpio names are raw bytes; non-ASCII names reach the codepage layer unchanged (01 §7).
        std::string raw_text(name_view.begin(), nul);
        if (raw_text == "TRAILER!!!") {
            listing.consumed = position;  // header/name padding only; block padding is not payload
            break;
        }

        CpioEntry entry;
        entry.data_offset = position;
        entry.size = size;
        entry.mtime = mtime;
        entry.mode = static_cast<std::uint32_t>(mode);
        entry.kind = kind_of(entry.mode);
        if (entry.kind == EntryKind::Symlink && size <= AURORA_K_CPIO_MAX_LINK_BYTES) {
            std::vector<std::uint8_t> target(static_cast<std::size_t>(size));
            auto target_step = read_exact(target.data(), target.size());
            if (!target_step) {
                return Result<CpioListing>::failure(target_step.error());
            }
            const std::span<const std::uint8_t> target_view(target);
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): 链接目标是原样字节，按 char 视图交给 std::string
            entry.link_target.assign(reinterpret_cast<const char *>(target_view.data()), target_view.size());
            position += size;
        } else {
            auto skipped = skip(size);
            if (!skipped) {
                return Result<CpioListing>::failure(skipped.error());
            }
            position += size;
        }
        const std::uint64_t data_padding = (align - (size % align)) % align;
        if (data_padding != 0) {
            auto skipped = skip(data_padding);
            if (!skipped) {
                return Result<CpioListing>::failure(skipped.error());
            }
            position += data_padding;
        }

        entry.name = normalize_name(raw_text);
        if (entry.name.empty()) {
            continue;  // the "." root record is not a member users extract
        }
        listing.entries.push_back(std::move(entry));
    }
    return Result<CpioListing>::success(std::move(listing));
}

}  // namespace az::format::detail
