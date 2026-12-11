/// @file src/core/format/sevenz_crypto.cpp
/// @brief Self-owned 7z header parse + AES-256 removal for the SDK C decoder (T2.1).
///
/// The SDK C decoder understands the 7z container but not the AES coder, so this file
/// does the smallest possible amount of format work around it:
///  1. parse the signature header and the next header (plain `kHeader` or an
///     `kEncodedHeader` StreamsInfo),
///  2. when the encoded header itself is AES coded, decrypt it (7z AES = SHA-256 KDF +
///     AES-CBC with zero padding) and decode its LZMA/LZMA2/Copy stage into the real
///     header bytes,
///  3. when main folders carry AES, decrypt each pack stream and rewrite the folder
///     without the AES coder,
///  4. emit a temporary archive whose header describes only the remaining coders.
///
/// Decompression (LZMA/LZMA2/PPMD/BCJ2/Delta) stays with the SDK, so this path adds no
/// second decoder table -- only the AES step and the header surgery 7-Zip's own C
/// decoder lacks. Folder graphs it cannot express (BCJ2 + AES, which needs one AES per
/// pack stream) are reported as FormatUnsupported instead of being guessed at.

#include "sevenz_crypto.h"
#include "az/io/tempdir.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/crypto/cipher.h"

#if defined(AZ_HAVE_7Z_CONTAINER)

#include <7zTypes.h>
#include <7zAlloc.h>
#include <Aes.h>
#include <Lzma2Dec.h>
#include <LzmaDec.h>

namespace az::format::sevenzip {
namespace {

using Byte = unsigned char;

constexpr std::size_t kSignatureHeaderSize = 32;
constexpr std::size_t kReadChunk = 1u << 16;

const Byte kMagic[6] = {'7', 'z', 0xBC, 0xAF, 0x27, 0x1C};

// 7z property ids (DOC/7zFormat.txt).
constexpr Byte kNidEnd = 0x00;
constexpr Byte kNidHeader = 0x01;
constexpr Byte kNidArchiveProperties = 0x02;
constexpr Byte kNidAdditionalStreams = 0x03;
constexpr Byte kNidMainStreams = 0x04;
constexpr Byte kNidFilesInfo = 0x05;
constexpr Byte kNidPackInfo = 0x06;
constexpr Byte kNidUnpackInfo = 0x07;
constexpr Byte kNidSubStreams = 0x08;
constexpr Byte kNidSize = 0x09;
constexpr Byte kNidCrc = 0x0A;
constexpr Byte kNidFolder = 0x0B;
constexpr Byte kNidCodersUnpackSize = 0x0C;
constexpr Byte kNidNumUnpackStream = 0x0D;
constexpr Byte kNidEncodedHeader = 0x17;

const std::vector<Byte> kIdCopy = {0x00};
const std::vector<Byte> kIdLzma1 = {0x03, 0x01, 0x01};
const std::vector<Byte> kIdLzma2 = {0x21};
const std::vector<Byte> kIdAes = {0x06, 0xF1, 0x07, 0x01};

const ISzAlloc kAlloc{SzAlloc, SzFree};

/// @brief Byte-vector to `std::byte` span, the type the crypto layer takes.
auto byte_span(const std::vector<Byte> &bytes) -> std::span<const std::byte> {
    return {reinterpret_cast<const std::byte *>(bytes.data()), bytes.size()};
}

/// @brief Copy derived key material into a plain byte vector for the AES entry points.
auto key_vector(const az::crypto::SessionKey &key) -> std::vector<Byte> {
    std::vector<Byte> out(key.size());
    std::memcpy(out.data(), key.bytes().data(), out.size());
    return out;
}

[[nodiscard]] auto corrupt(const char *context) -> Error {
    return make_error(AzErrorCode::FormatCorrupt, std::string{"7z crypto: "} + context,
                      "the archive structure is damaged; try the repair tool (FR-TOOL-04)");
}

[[nodiscard]] auto unsupported(const char *context) -> Error {
    return make_error(AzErrorCode::FormatUnsupported, std::string{"7z crypto: "} + context,
                      "supported: AES-256 + LZMA/LZMA2/Copy folders");
}

/// @brief Bounds-checked byte cursor over the header bytes.
struct Cursor {
    const Byte *data = nullptr;
    std::size_t size = 0;
    std::size_t pos = 0;

    [[nodiscard]] auto left() const -> std::size_t { return size - pos; }
    [[nodiscard]] auto here() const -> const Byte * { return data + pos; }

    auto byte(Byte &out) -> bool {
        if (left() < 1) {
            return false;
        }
        out = data[pos++];
        return true;
    }

    auto take(std::size_t count) -> bool {
        if (left() < count) {
            return false;
        }
        pos += count;
        return true;
    }
};

/// @brief 7z variable-length integer (7zArcIn.c ReadNumber).
auto read_number(Cursor &cursor, uint64_t &value) -> bool {
    Byte first = 0;
    if (!cursor.byte(first)) {
        return false;
    }
    if ((first & 0x80U) == 0) {
        value = first;
        return true;
    }
    Byte v = 0;
    if (!cursor.byte(v)) {
        return false;
    }
    if ((first & 0x40U) == 0) {
        value = ((static_cast<unsigned>(first) & 0x3FU) << 8) | v;
        return true;
    }
    Byte mask = 0;
    if (!cursor.byte(mask)) {
        return false;
    }
    value = static_cast<uint64_t>(v) | (static_cast<uint64_t>(mask) << 8);
    unsigned bit = 0x20U;
    for (unsigned shift = 16; shift < 64; shift += 8) {
        if ((first & bit) == 0) {
            value |= static_cast<uint64_t>(first & (bit - 1U)) << shift;
            return true;
        }
        bit >>= 1;
        Byte b = 0;
        if (!cursor.byte(b)) {
            return false;
        }
        value |= static_cast<uint64_t>(b) << shift;
    }
    return true;
}

struct CoderDef {
    std::vector<Byte> id;
    std::vector<Byte> props;
    uint64_t num_in = 1;
    uint64_t num_out = 1;
};

struct FolderDef {
    std::vector<CoderDef> coders;
    std::vector<std::pair<uint64_t, uint64_t>> bonds;
    std::vector<uint64_t> pack_streams;  // empty: the single unbound input
    std::vector<uint64_t> unpack;

    [[nodiscard]] auto total_in() const -> uint64_t {
        uint64_t sum = 0;
        for (const CoderDef &coder : coders) {
            sum += coder.num_in;
        }
        return sum;
    }
    [[nodiscard]] auto total_out() const -> uint64_t {
        uint64_t sum = 0;
        for (const CoderDef &coder : coders) {
            sum += coder.num_out;
        }
        return sum;
    }
    /// @brief Input stream index where coder `index` starts.
    [[nodiscard]] auto input_base(std::size_t index) const -> uint64_t {
        uint64_t base = 0;
        for (std::size_t i = 0; i < index; ++i) {
            base += coders[i].num_in;
        }
        return base;
    }
    [[nodiscard]] auto output_base(std::size_t index) const -> uint64_t {
        uint64_t base = 0;
        for (std::size_t i = 0; i < index; ++i) {
            base += coders[i].num_out;
        }
        return base;
    }
};

struct HeaderDef {
    uint64_t pack_pos = 0;
    std::vector<uint64_t> pack_sizes;
    std::vector<FolderDef> folders;
    std::vector<bool> folder_crc_present;
    std::vector<uint32_t> folder_crcs;
    std::vector<Byte> substreams_raw;
    std::vector<Byte> files_raw;
    bool archive_properties = false;
    bool additional_streams = false;
};

auto is_method(const CoderDef &coder, const std::vector<Byte> &id) -> bool { return coder.id == id; }

auto folder_has_aes(const FolderDef &folder) -> bool {
    return std::any_of(folder.coders.begin(), folder.coders.end(),
                       [](const CoderDef &coder) { return is_method(coder, kIdAes); });
}

// -------------------------------------------------------------- header parsing

auto parse_folder(Cursor &cursor, FolderDef &folder) -> bool {
    uint64_t num_coders = 0;
    if (!read_number(cursor, num_coders) || num_coders == 0 || num_coders > 4) {
        return false;
    }
    for (uint64_t i = 0; i < num_coders; ++i) {
        Byte flags = 0;
        if (!cursor.byte(flags)) {
            return false;
        }
        CoderDef coder;
        const unsigned id_size = flags & 0x0FU;
        if (id_size == 0 || id_size > 15 || cursor.left() < id_size) {
            return false;
        }
        coder.id.assign(cursor.here(), cursor.here() + id_size);
        cursor.take(id_size);
        if ((flags & 0x10U) != 0) {
            if (!read_number(cursor, coder.num_in) || !read_number(cursor, coder.num_out)) {
                return false;
            }
        }
        if ((flags & 0x20U) != 0) {
            uint64_t props_size = 0;
            if (!read_number(cursor, props_size) || props_size > cursor.left()) {
                return false;
            }
            coder.props.assign(cursor.here(), cursor.here() + props_size);
            cursor.take(static_cast<std::size_t>(props_size));
        }
        folder.coders.push_back(std::move(coder));
    }
    const uint64_t total_out = folder.total_out();
    const uint64_t total_in = folder.total_in();
    const uint64_t num_bonds = total_out - 1;
    for (uint64_t i = 0; i < num_bonds; ++i) {
        uint64_t in_index = 0;
        uint64_t out_index = 0;
        if (!read_number(cursor, in_index) || !read_number(cursor, out_index) || in_index >= total_in ||
            out_index >= total_out) {
            return false;
        }
        folder.bonds.emplace_back(in_index, out_index);
    }
    folder.pack_streams.clear();
    uint64_t num_pack_streams = total_in - num_bonds;
    if (num_pack_streams == 0) {
        return false;
    }
    if (num_pack_streams > 1) {
        for (uint64_t i = 0; i < num_pack_streams; ++i) {
            uint64_t index = 0;
            if (!read_number(cursor, index) || index >= total_in) {
                return false;
            }
            folder.pack_streams.push_back(index);
        }
    }
    return true;
}

/// @brief Read a "defined bits" block (7z BitVector) and the CRCs that follow it.
auto read_crc_block(Cursor &cursor, std::size_t count, std::vector<uint32_t> &crcs, std::vector<bool> &present)
    -> bool {
    Byte all_defined = 0;
    if (!cursor.byte(all_defined)) {
        return false;
    }
    if (all_defined != 0) {
        present.assign(count, true);
        crcs.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            if (!cursor.take(4)) {
                return false;
            }
            crcs[i] = static_cast<uint32_t>(cursor.here()[-4]) | (static_cast<uint32_t>(cursor.here()[-3]) << 8) |
                      (static_cast<uint32_t>(cursor.here()[-2]) << 16) |
                      (static_cast<uint32_t>(cursor.here()[-1]) << 24);
        }
        return true;
    }
    const std::size_t bits_bytes = (count + 7) / 8;
    if (cursor.left() < bits_bytes) {
        return false;
    }
    present.assign(count, false);
    for (std::size_t i = 0; i < count; ++i) {
        present[i] = (cursor.here()[i / 8] & (0x80U >> (i % 8))) != 0;
    }
    cursor.take(bits_bytes);
    crcs.assign(count, 0);
    for (std::size_t i = 0; i < count; ++i) {
        if (!present[i]) {
            continue;
        }
        if (!cursor.take(4)) {
            return false;
        }
        crcs[i] = static_cast<uint32_t>(cursor.here()[-4]) | (static_cast<uint32_t>(cursor.here()[-3]) << 8) |
                  (static_cast<uint32_t>(cursor.here()[-2]) << 16) |
                  (static_cast<uint32_t>(cursor.here()[-1]) << 24);
    }
    return true;
}

auto parse_pack_info(Cursor &cursor, HeaderDef &header) -> bool {
    uint64_t num_streams = 0;
    if (!read_number(cursor, header.pack_pos) || !read_number(cursor, num_streams) || num_streams == 0) {
        return false;
    }
    Byte id = 0;
    while (cursor.byte(id) && id != kNidEnd) {
        if (id == kNidSize) {
            header.pack_sizes.resize(num_streams);
            for (uint64_t i = 0; i < num_streams; ++i) {
                if (!read_number(cursor, header.pack_sizes[i])) {
                    return false;
                }
            }
        } else if (id == kNidCrc) {
            std::vector<uint32_t> ignored;
            std::vector<bool> present;
            if (!read_crc_block(cursor, num_streams, ignored, present)) {
                return false;
            }
        } else {
            return false;
        }
    }
    return header.pack_sizes.size() == num_streams;
}

auto parse_unpack_info(Cursor &cursor, HeaderDef &header) -> bool {
    Byte id = 0;
    if (!cursor.byte(id) || id != kNidFolder) {
        return false;
    }
    uint64_t num_folders = 0;
    if (!read_number(cursor, num_folders) || num_folders == 0) {
        return false;
    }
    Byte external = 0;
    if (!cursor.byte(external) || external != 0) {
        return false;
    }
    header.folders.resize(num_folders);
    for (uint64_t i = 0; i < num_folders; ++i) {
        if (!parse_folder(cursor, header.folders[i])) {
            return false;
        }
    }
    if (!cursor.byte(id) || id != kNidCodersUnpackSize) {
        return false;
    }
    for (FolderDef &folder : header.folders) {
        const uint64_t count = folder.total_out();
        folder.unpack.resize(count);
        for (uint64_t i = 0; i < count; ++i) {
            if (!read_number(cursor, folder.unpack[i])) {
                return false;
            }
        }
    }
    header.folder_crc_present.assign(num_folders, false);
    header.folder_crcs.assign(num_folders, 0);
    while (cursor.byte(id) && id != kNidEnd) {
        if (id != kNidCrc) {
            return false;
        }
        if (!read_crc_block(cursor, num_folders, header.folder_crcs, header.folder_crc_present)) {
            return false;
        }
    }
    return true;
}

auto parse_substreams(Cursor &cursor, HeaderDef &header) -> bool {
    const std::size_t start = cursor.pos - 1;
    const std::size_t num_folders = header.folders.size();
    std::vector<uint64_t> num_streams(num_folders, 1);
    Byte id = 0;
    bool sizes_written = false;
    for (;;) {
        if (!cursor.byte(id)) {
            return false;
        }
        if (id == kNidEnd) {
            break;
        }
        if (id == kNidNumUnpackStream) {
            for (std::size_t i = 0; i < num_folders; ++i) {
                if (!read_number(cursor, num_streams[i])) {
                    return false;
                }
            }
            continue;
        }
        if (id == kNidSize) {
            sizes_written = true;
            for (std::size_t i = 0; i < num_folders; ++i) {
                for (uint64_t k = 0; k + 1 < num_streams[i]; ++k) {
                    uint64_t ignored = 0;
                    if (!read_number(cursor, ignored)) {
                        return false;
                    }
                }
            }
            continue;
        }
        if (id == kNidCrc) {
            // Folders with one substream reuse the folder CRC; only the rest carry new
            // digests here. Parse (not store) so the cursor lands on the section end.
            for (std::size_t i = 0; i < num_folders; ++i) {
                const bool reuse_folder_crc = num_streams[i] == 1 && header.folder_crc_present[i];
                if (reuse_folder_crc) {
                    continue;
                }
                std::vector<uint32_t> ignored;
                std::vector<bool> present;
                if (!read_crc_block(cursor, static_cast<std::size_t>(num_streams[i]), ignored, present)) {
                    return false;
                }
            }
            continue;
        }
        return false;
    }
    (void)sizes_written;
    header.substreams_raw.assign(cursor.data + start, cursor.data + cursor.pos);
    return true;
}

auto parse_streams(Cursor &cursor, HeaderDef &header) -> bool {
    Byte id = 0;
    for (;;) {
        if (!cursor.byte(id)) {
            return false;
        }
        if (id == kNidEnd) {
            return true;
        }
        if (id == kNidPackInfo) {
            if (!parse_pack_info(cursor, header)) {
                return false;
            }
        } else if (id == kNidUnpackInfo) {
            if (!parse_unpack_info(cursor, header)) {
                return false;
            }
        } else if (id == kNidSubStreams) {
            if (!parse_substreams(cursor, header)) {
                return false;
            }
        } else {
            return false;
        }
    }
}

/// @brief Skip one property record: `size` followed by `size` bytes.
auto skip_property(Cursor &cursor) -> bool {
    uint64_t size = 0;
    if (!read_number(cursor, size) || size > cursor.left()) {
        return false;
    }
    return cursor.take(static_cast<std::size_t>(size));
}

/// @brief Parse `kHeader` (id already consumed) into a HeaderDef.
auto parse_header(Cursor &cursor, HeaderDef &header) -> bool {
    Byte id = 0;
    for (;;) {
        if (!cursor.byte(id)) {
            return false;
        }
        if (id == kNidEnd) {
            return true;
        }
        if (id == kNidArchiveProperties) {
            header.archive_properties = true;
            // property id + generic payload until End
            for (;;) {
                Byte property = 0;
                if (!cursor.byte(property)) {
                    return false;
                }
                if (property == kNidEnd) {
                    break;
                }
                if (!skip_property(cursor)) {
                    return false;
                }
            }
        } else if (id == kNidAdditionalStreams) {
            header.additional_streams = true;
            // Parse into a scratch structure: additional streams are their own pack
            // set and must not overwrite the main StreamsInfo fields.
            HeaderDef ignored;
            if (!parse_streams(cursor, ignored)) {
                return false;
            }
        } else if (id == kNidMainStreams) {
            if (!parse_streams(cursor, header)) {
                return false;
            }
        } else if (id == kNidFilesInfo) {
            const std::size_t start = cursor.pos - 1;
            uint64_t num_files = 0;
            if (!read_number(cursor, num_files)) {
                return false;
            }
            for (;;) {
                Byte property = 0;
                if (!cursor.byte(property)) {
                    return false;
                }
                if (property == kNidEnd) {
                    break;
                }
                if (!skip_property(cursor)) {
                    return false;
                }
            }
            header.files_raw.assign(cursor.data + start, cursor.data + cursor.pos);
        } else {
            return false;
        }
    }
}

// --------------------------------------------------------------- serialization

void write_number(std::vector<Byte> &out, uint64_t value) {
    Byte first = 0;
    Byte mask = 0x80;
    int i = 0;
    for (; i < 8; ++i) {
        if (value < (1ULL << (7 * (i + 1)))) {
            first |= static_cast<Byte>(value >> (8 * i));
            break;
        }
        first |= mask;
        mask = static_cast<Byte>(mask >> 1);
    }
    out.push_back(first);
    for (; i > 0; --i) {
        out.push_back(static_cast<Byte>(value));
        value >>= 8;
    }
}

void write_u32(std::vector<Byte> &out, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) {
        out.push_back(static_cast<Byte>(value >> (8 * i)));
    }
}

void write_u64(std::vector<Byte> &out, uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) {
        out.push_back(static_cast<Byte>(value >> (8 * i)));
    }
}

void serialize_folder(const FolderDef &folder, std::vector<Byte> &out) {
    write_number(out, folder.coders.size());
    for (const CoderDef &coder : folder.coders) {
        Byte flags = static_cast<Byte>(coder.id.size() & 0x0FU);
        if (coder.num_in != 1 || coder.num_out != 1) {
            flags |= 0x10U;
        }
        if (!coder.props.empty()) {
            flags |= 0x20U;
        }
        out.push_back(flags);
        out.insert(out.end(), coder.id.begin(), coder.id.end());
        if ((flags & 0x10U) != 0) {
            write_number(out, coder.num_in);
            write_number(out, coder.num_out);
        }
        if (!coder.props.empty()) {
            write_number(out, coder.props.size());
            out.insert(out.end(), coder.props.begin(), coder.props.end());
        }
    }
    for (const auto &[in_index, out_index] : folder.bonds) {
        write_number(out, in_index);
        write_number(out, out_index);
    }
    if (folder.pack_streams.size() > 1) {
        for (uint64_t index : folder.pack_streams) {
            write_number(out, index);
        }
    }
}

/// @brief Serialize a full plain `kHeader` from the (rewritten) structures.
auto build_plain_header(const HeaderDef &header) -> std::vector<Byte> {
    std::vector<Byte> out;
    out.push_back(kNidHeader);
    if (!header.folders.empty()) {
        out.push_back(kNidMainStreams);
        out.push_back(kNidPackInfo);
        write_number(out, header.pack_pos);
        write_number(out, header.pack_sizes.size());
        out.push_back(kNidSize);
        for (uint64_t size : header.pack_sizes) {
            write_number(out, size);
        }
        out.push_back(kNidEnd);

        out.push_back(kNidUnpackInfo);
        out.push_back(kNidFolder);
        write_number(out, header.folders.size());
        out.push_back(0);
        for (const FolderDef &folder : header.folders) {
            serialize_folder(folder, out);
        }
        out.push_back(kNidCodersUnpackSize);
        for (const FolderDef &folder : header.folders) {
            for (uint64_t size : folder.unpack) {
                write_number(out, size);
            }
        }
        if (std::any_of(header.folder_crc_present.begin(), header.folder_crc_present.end(),
                        [](bool present) { return present; })) {
            out.push_back(kNidCrc);
            const bool all = std::all_of(header.folder_crc_present.begin(), header.folder_crc_present.end(),
                                         [](bool present) { return present; });
            out.push_back(all ? 1 : 0);
            if (!all) {
                std::vector<Byte> bits((header.folder_crc_present.size() + 7) / 8, 0);
                for (std::size_t i = 0; i < header.folder_crc_present.size(); ++i) {
                    if (header.folder_crc_present[i]) {
                        bits[i / 8] |= static_cast<Byte>(0x80U >> (i % 8));
                    }
                }
                out.insert(out.end(), bits.begin(), bits.end());
            }
            for (std::size_t i = 0; i < header.folder_crcs.size(); ++i) {
                if (header.folder_crc_present[i]) {
                    write_u32(out, header.folder_crcs[i]);
                }
            }
        }
        out.push_back(kNidEnd);

        out.insert(out.end(), header.substreams_raw.begin(), header.substreams_raw.end());
        out.push_back(kNidEnd);  // end of MainStreamsInfo
    }
    out.insert(out.end(), header.files_raw.begin(), header.files_raw.end());
    out.push_back(kNidEnd);  // end of Header
    return out;
}

// ------------------------------------------------------------ AES and decoding

struct AesProps {
    unsigned cycles = 19;
    std::vector<Byte> salt;
    std::vector<Byte> iv;
};

/// @brief Decode coder properties exactly as 7zAes.cpp SetDecoderProperties2 does.
auto decode_aes_props(const std::vector<Byte> &props, AesProps &out) -> bool {
    if (props.empty()) {
        // 7zAes.cpp: an empty property block means cycles 0 and no salt/IV. 7-Zip's own
        // encoder always writes an IV, so decrypt paths reject this later.
        out.cycles = 0;
        out.salt.clear();
        out.iv.clear();
        return true;
    }
    const unsigned b0 = props[0];
    out.cycles = b0 & 0x3FU;
    if ((b0 & 0xC0U) == 0) {
        return props.size() == 1;
    }
    if (props.size() < 2) {
        return false;
    }
    const unsigned b1 = props[1];
    const unsigned salt_size = ((b0 >> 7) & 1U) + (b1 >> 4);
    const unsigned iv_size = ((b0 >> 6) & 1U) + (b1 & 0x0FU);
    if (props.size() != 2 + salt_size + iv_size) {
        return false;
    }
    out.salt.assign(props.begin() + 2, props.begin() + 2 + salt_size);
    out.iv.assign(props.begin() + 2 + salt_size, props.begin() + 2 + salt_size + iv_size);
    return true;
}

/// @brief Decrypt one AES-CBC pack stream and truncate to its stored plain length.
auto decrypt_stream(const std::vector<Byte> &cipher, const std::vector<Byte> &key, const std::vector<Byte> &iv,
                    std::size_t plain_size) -> std::vector<Byte> {
    std::vector<Byte> data = cipher;
    az::crypto::AesCbc cbc;
    const std::span<const std::byte> key_bytes(reinterpret_cast<const std::byte *>(key.data()), key.size());
    const std::span<const std::byte> iv_bytes(reinterpret_cast<const std::byte *>(iv.data()), iv.size());
    if (!cbc.init(key_bytes, iv_bytes, true)) {
        return {};
    }
    cbc.process(data.data(), data.size());
    data.resize(std::min(data.size(), plain_size));
    return data;
}

auto decode_lzma1(const std::vector<Byte> &props, const std::vector<Byte> &input, std::size_t out_size,
                  std::vector<Byte> &out) -> bool {
    if (props.size() != 5) {
        return false;
    }
    CLzmaDec decoder;
    LzmaDec_Construct(&decoder);
    if (LzmaDec_Allocate(&decoder, props.data(), static_cast<unsigned>(props.size()), &kAlloc) != SZ_OK) {
        return false;
    }
    LzmaDec_Init(&decoder);
    out.resize(out_size);
    SizeT dest_len = out_size;
    SizeT src_len = input.size();
    ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
    const SRes res = LzmaDec_DecodeToBuf(&decoder, out.data(), &dest_len, input.data(), &src_len, LZMA_FINISH_END,
                                         &status);
    LzmaDec_Free(&decoder, &kAlloc);
    return res == SZ_OK && dest_len == out_size;
}

auto decode_lzma2(const std::vector<Byte> &props, const std::vector<Byte> &input, std::size_t out_size,
                  std::vector<Byte> &out) -> bool {
    if (props.size() != 1) {
        return false;
    }
    CLzma2Dec decoder;
    Lzma2Dec_Construct(&decoder);
    if (Lzma2Dec_Allocate(&decoder, props[0], &kAlloc) != SZ_OK) {
        return false;
    }
    Lzma2Dec_Init(&decoder);
    out.resize(out_size);
    SizeT dest_len = out_size;
    SizeT src_len = input.size();
    ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
    const SRes res = Lzma2Dec_DecodeToBuf(&decoder, out.data(), &dest_len, input.data(), &src_len, LZMA_FINISH_END,
                                          &status);
    Lzma2Dec_Free(&decoder, &kAlloc);
    return res == SZ_OK && dest_len == out_size;
}

/// @brief Run one coder step over `input`, producing exactly `out_size` bytes.
auto decode_step(const CoderDef &coder, const std::vector<Byte> &input, std::size_t out_size,
                 PasswordRef password, std::vector<Byte> &out) -> Result<void> {
    if (is_method(coder, kIdCopy)) {
        if (input.size() != out_size) {
            return Result<void>::failure(corrupt("copy coder size mismatch"));
        }
        out = input;
        return Result<void>::success();
    }
    if (is_method(coder, kIdLzma1)) {
        if (!decode_lzma1(coder.props, input, out_size, out)) {
            return Result<void>::failure(corrupt("LZMA stage failed"));
        }
        return Result<void>::success();
    }
    if (is_method(coder, kIdLzma2)) {
        if (!decode_lzma2(coder.props, input, out_size, out)) {
            return Result<void>::failure(corrupt("LZMA2 stage failed"));
        }
        return Result<void>::success();
    }
    if (is_method(coder, kIdAes)) {
        if (password == nullptr) {
            return Result<void>::failure(make_error(AzErrorCode::CryptoHeadEncrypted,
                                                    "7z crypto: encrypted header needs a password"));
        }
        AesProps props;
        if (!decode_aes_props(coder.props, props) || props.iv.size() != 16) {
            return Result<void>::failure(unsupported("AES properties are not 7z AES-256 CBC"));
        }
        auto key = az::crypto::sevenz_kdf_sha256(password->bytes(), byte_span(props.salt), props.cycles);
        if (!key) {
            return Result<void>::failure(key.error());
        }
        std::vector<Byte> key_bytes = key_vector(key.value());
        out = decrypt_stream(input, key_bytes, props.iv, out_size);
        az::crypto::secure_wipe(key_bytes.data(), key_bytes.size());
        if (out.size() != out_size) {
            return Result<void>::failure(make_error(AzErrorCode::CryptoWrongPassword,
                                                    "7z crypto: AES stage produced a short stream"));
        }
        return Result<void>::success();
    }
    return Result<void>::failure(unsupported("unsupported coder in an encrypted folder"));
}

/// @brief Decode a linear coder chain from the single packed stream to the folder output.
auto decode_chain(const FolderDef &folder, const std::vector<Byte> &packed, PasswordRef password,
                  std::vector<Byte> &out) -> Result<void> {
    if (!folder.bonds.empty() && folder.coders.size() > 2) {
        return Result<void>::failure(unsupported("folder graph with more than two coders"));
    }
    for (const CoderDef &coder : folder.coders) {
        if (coder.num_in != 1 || coder.num_out != 1) {
            return Result<void>::failure(unsupported("multi-stream coder in an encrypted folder"));
        }
    }
    // Find the coder fed by pack stream 0: with single-input coders and bonds
    // {in, out}, the unbound input belongs to the first coder of the chain.
    uint64_t start_input = 0;
    if (!folder.pack_streams.empty()) {
        start_input = folder.pack_streams[0];
    } else {
        // default: the one input stream no bond consumes
        bool found = false;
        for (uint64_t candidate = 0; candidate < folder.total_in() && !found; ++candidate) {
            const bool bound = std::any_of(folder.bonds.begin(), folder.bonds.end(),
                                           [candidate](const std::pair<uint64_t, uint64_t> &bond) {
                                               return bond.first == candidate;
                                           });
            if (!bound) {
                start_input = candidate;
                found = true;
            }
        }
        if (!found) {
            return Result<void>::failure(corrupt("every coder input is bound"));
        }
    }
    std::size_t coder_index = 0;
    for (std::size_t i = 0; i < folder.coders.size(); ++i) {
        if (folder.input_base(i) == start_input) {
            coder_index = i;
            break;
        }
    }
    if (folder.coders[coder_index].num_in != 1 || folder.input_base(coder_index) != start_input) {
        return Result<void>::failure(unsupported("pack stream feeds a multi-input coder"));
    }
    std::vector<Byte> buffer = packed;
    std::size_t out_index = folder.output_base(coder_index);
    for (;;) {
        const std::size_t target = static_cast<std::size_t>(folder.unpack.at(out_index));
        std::vector<Byte> next;
        auto decoded = decode_step(folder.coders[coder_index], buffer, target, password, next);
        if (!decoded) {
            return decoded;
        }
        buffer = std::move(next);
        const auto bond = std::find_if(folder.bonds.begin(), folder.bonds.end(),
                                       [out_index](const std::pair<uint64_t, uint64_t> &candidate) {
                                           return candidate.second == out_index;
                                       });
        if (bond == folder.bonds.end()) {
            out = std::move(buffer);
            return Result<void>::success();
        }
        bool next_found = false;
        for (std::size_t i = 0; i < folder.coders.size(); ++i) {
            if (folder.input_base(i) == bond->first) {
                coder_index = i;
                next_found = true;
                break;
            }
        }
        if (!next_found) {
            return Result<void>::failure(corrupt("bond points at an unknown input stream"));
        }
        out_index = folder.output_base(coder_index);
    }
}

// ------------------------------------------------------------- file plumbing

auto read_exact_at(std::ifstream &file, uint64_t offset, Byte *out, std::size_t size) -> bool {
    file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    return static_cast<bool>(file.read(reinterpret_cast<char *>(out), static_cast<std::streamsize>(size)));
}

auto read_file_range(std::ifstream &file, uint64_t offset, std::size_t size, std::vector<Byte> &out) -> bool {
    out.resize(size);
    return read_exact_at(file, offset, out.data(), size);
}

/// @brief Copy one pack stream into the temp archive, decrypting it when AES coded.
///
/// CBC decryption is chunked: the AES layer consumes whole 16-byte blocks, and only the
/// final plaintext prefix up to `plain_size` belongs to the archive (7z zero pads).
auto write_pack(std::ifstream &source, std::ofstream &target, uint64_t offset, uint64_t pack_size,
                const std::vector<Byte> *aes_key, const std::vector<Byte> *aes_iv, uint64_t plain_size) -> bool {
    std::vector<Byte> buffer(kReadChunk);
    if (aes_key == nullptr || aes_iv == nullptr) {
        if (pack_size != plain_size) {
            return false;
        }
        for (uint64_t done = 0; done < pack_size;) {
            const std::size_t take = static_cast<std::size_t>(std::min<uint64_t>(kReadChunk, pack_size - done));
            if (!read_exact_at(source, offset + done, buffer.data(), take)) {
                return false;
            }
            target.write(reinterpret_cast<const char *>(buffer.data()), static_cast<std::streamsize>(take));
            done += take;
        }
        return static_cast<bool>(target);
    }
    az::crypto::AesCbc cbc;
    const std::span<const std::byte> key_bytes(reinterpret_cast<const std::byte *>(aes_key->data()),
                                               aes_key->size());
    const std::span<const std::byte> iv_bytes(reinterpret_cast<const std::byte *>(aes_iv->data()),
                                              aes_iv->size());
    if (!cbc.init(key_bytes, iv_bytes, true)) {
        return false;
    }
    uint64_t written = 0;
    for (uint64_t done = 0; done < pack_size;) {
        const std::size_t take = static_cast<std::size_t>(
            std::min<uint64_t>(kReadChunk - (kReadChunk % 16), pack_size - done));
        // A CBC chunk must stay block aligned; pack_size itself is a multiple of 16.
        if (take % 16 != 0 && done + take != pack_size) {
            return false;
        }
        if (!read_exact_at(source, offset + done, buffer.data(), take)) {
            return false;
        }
        cbc.process(buffer.data(), take);
        std::size_t emit = take;
        if (written + take > plain_size) {
            emit = static_cast<std::size_t>(plain_size - written);
        }
        if (emit != 0) {
            target.write(reinterpret_cast<const char *>(buffer.data()), static_cast<std::streamsize>(emit));
            written += emit;
        }
        done += take;
    }
    return static_cast<bool>(target) && written == plain_size;
}

/// @brief The signature header as 7z defines it: 6-byte magic, version, CRC, offset/size.
struct SignatureHeader {
    uint64_t next_offset = 0;
    uint64_t next_size = 0;
    uint32_t next_crc = 0;
};

auto parse_signature(std::ifstream &file, SignatureHeader &header) -> bool {
    std::array<Byte, kSignatureHeaderSize> bytes{};
    if (!read_exact_at(file, 0, bytes.data(), bytes.size())) {
        return false;
    }
    if (std::memcmp(bytes.data(), kMagic, sizeof(kMagic)) != 0) {
        return false;
    }
    const uint32_t start_crc =
        static_cast<uint32_t>(bytes[8]) | (static_cast<uint32_t>(bytes[9]) << 8) |
        (static_cast<uint32_t>(bytes[10]) << 16) | (static_cast<uint32_t>(bytes[11]) << 24);
    if (az::codec::crc32(bytes.data() + 12, 20) != start_crc) {
        return false;
    }
    for (unsigned i = 0; i < 8; ++i) {
        header.next_offset |= static_cast<uint64_t>(bytes[12 + i]) << (8 * i);
        header.next_size |= static_cast<uint64_t>(bytes[20 + i]) << (8 * i);
    }
    header.next_crc = static_cast<uint32_t>(bytes[28]) | (static_cast<uint32_t>(bytes[29]) << 8) |
                      (static_cast<uint32_t>(bytes[30]) << 16) | (static_cast<uint32_t>(bytes[31]) << 24);
    return true;
}

auto random_temp_path() -> std::string {
    std::array<Byte, 8> random{};
    if (!az::crypto::fill_random(random.data(), random.size())) {
        return {};
    }
    std::string name = "aurora-7z-";
    for (Byte byte : random) {
        static const char hex[] = "0123456789abcdef";
        name.push_back(hex[byte >> 4]);
        name.push_back(hex[byte & 0x0FU]);
    }
    name += ".tmp";
    std::error_code ec;
    const auto dir = std::filesystem::temp_directory_path(ec);
    if (ec) {
        return {};
    }
    return (dir / name).string();
}

}  // namespace

auto prepare_encrypted_copy(const std::string &path, PasswordRef password) -> Result<CryptoPrep> {
    std::ifstream source(path, std::ios::binary);
    if (!source) {
        return Result<CryptoPrep>::failure(
            make_error(AzErrorCode::IoDiskFull, "7z crypto: cannot open " + path));
    }
    SignatureHeader signature;
    if (!parse_signature(source, signature)) {
        return Result<CryptoPrep>::failure(corrupt("not a 7z signature header"));
    }
    if (signature.next_size == 0) {
        return Result<CryptoPrep>::success(CryptoPrep{});  // empty archive, not encrypted
    }
    std::vector<Byte> next_header;
    if (signature.next_size > (1ULL << 28) ||
        !read_file_range(source, kSignatureHeaderSize + signature.next_offset,
                         static_cast<std::size_t>(signature.next_size), next_header)) {
        return Result<CryptoPrep>::failure(corrupt("next header is out of bounds"));
    }
    if (az::codec::crc32(next_header.data(), next_header.size()) != signature.next_crc) {
        return Result<CryptoPrep>::failure(corrupt("next header CRC mismatch"));
    }

    HeaderDef header;
    Cursor cursor{next_header.data(), next_header.size(), 0};
    const bool encoded = !next_header.empty() && next_header[0] == kNidEncodedHeader;
    bool header_encrypted = false;

    if (encoded) {
        cursor.take(1);
        if (!parse_streams(cursor, header) || cursor.left() != 0) {
            return Result<CryptoPrep>::failure(corrupt("encoded header StreamsInfo is malformed"));
        }
        if (header.folders.size() != 1 || header.pack_sizes.size() != 1) {
            return Result<CryptoPrep>::failure(unsupported("encoded header with several folders"));
        }
        const FolderDef &folder = header.folders[0];
        header_encrypted = folder_has_aes(folder);
        if (header_encrypted && password == nullptr) {
            return Result<CryptoPrep>::failure(make_error(AzErrorCode::CryptoHeadEncrypted,
                                                          "7z: header is encrypted, a password is required",
                                                          "supply the archive password"));
        }
        // Decode the header even when it is not itself encrypted: the plain header is
        // where the main folders are declared, and only they tell us whether the content
        // is AES-encrypted (7-Zip writes a plain LZMA header for content-only encryption).
        std::vector<Byte> packed;
        if (!read_file_range(source, kSignatureHeaderSize + header.pack_pos, header.pack_sizes[0], packed)) {
            return Result<CryptoPrep>::failure(corrupt("encoded header pack stream is out of bounds"));
        }
        std::vector<Byte> plain_header;
        auto decoded = decode_chain(folder, packed, header_encrypted ? password : nullptr, plain_header);
        if (!decoded) {
            if (header_encrypted) {
                // An AES header that decrypts to a non-header is a wrong password with
                // overwhelming probability; report the actionable code.
                return Result<CryptoPrep>::failure(make_error(
                    AzErrorCode::CryptoWrongPassword, "7z: header does not decrypt with the supplied password",
                    "check the password"));
            }
            // Unencrypted but beyond our decoder (e.g. a BCJ filter in the header chain):
            // the SDK decodes this header itself, and there is no AES to remove.
            return Result<CryptoPrep>::success(CryptoPrep{});
        }
        header = HeaderDef{};
        Cursor plain_cursor{plain_header.data(), plain_header.size(), 0};
        if (plain_header.empty() || plain_header[0] != kNidHeader ||
            (plain_cursor.take(1), !parse_header(plain_cursor, header)) || plain_cursor.left() != 0) {
            if (header_encrypted) {
                return Result<CryptoPrep>::failure(make_error(
                    AzErrorCode::CryptoWrongPassword, "7z: decrypted header is not a valid 7z header",
                    "check the password"));
            }
            return Result<CryptoPrep>::success(CryptoPrep{});
        }
    } else {
        if (next_header.empty() || next_header[0] != kNidHeader) {
            return Result<CryptoPrep>::failure(corrupt("7z header is malformed"));
        }
        cursor.take(1);
        if (!parse_header(cursor, header) || cursor.left() != 0) {
            return Result<CryptoPrep>::failure(corrupt("7z header is malformed"));
        }
    }

    const bool content_encrypted =
        std::any_of(header.folders.begin(), header.folders.end(), [](const FolderDef &folder) {
            return folder_has_aes(folder);
        });
    if (!content_encrypted) {
        if (header_encrypted) {
            // A header-only AES archive would need a rewritten plain header even though
            // its pack streams stay as they are; 7-Zip's own -mhe always pairs the two.
            return Result<CryptoPrep>::failure(
                unsupported("encrypted 7z header without encrypted content"));
        }
        if (!header.additional_streams) {
            return Result<CryptoPrep>::success(CryptoPrep{});
        }
        return Result<CryptoPrep>::failure(unsupported("additional streams present"));
    }
    if (header.additional_streams || header.archive_properties) {
        return Result<CryptoPrep>::failure(unsupported("archive/additional properties in an encrypted archive"));
    }
    if (password == nullptr) {
        return Result<CryptoPrep>::failure(make_error(AzErrorCode::CryptoHeadEncrypted,
                                                      "7z: archive is encrypted, a password is required",
                                                      "supply the archive password"));
    }

    // Decrypt every AES folder and rewrite it without the AES step. Pack streams are
    // re-laid out sequentially; the header keeps every FilesInfo/SubStreams byte.
    const std::string temp_path = random_temp_path();
    if (temp_path.empty()) {
        return Result<CryptoPrep>::failure(make_error(AzErrorCode::IoDiskFull, "7z crypto: no temp path"));
    }
    std::ofstream target(temp_path, std::ios::binary | std::ios::trunc);
    if (!target) {
        return Result<CryptoPrep>::failure(
            make_error(AzErrorCode::IoDiskFull, "7z crypto: cannot create temp archive"));
    }
    std::array<Byte, kSignatureHeaderSize> placeholder{};
    target.write(reinterpret_cast<const char *>(placeholder.data()),
                 static_cast<std::streamsize>(placeholder.size()));

    std::vector<uint64_t> new_sizes;
    uint64_t data_size = 0;
    uint64_t source_offset = header.pack_pos;
    std::size_t pack_cursor = 0;
    bool ok = true;
    for (std::size_t folder_index = 0; folder_index < header.folders.size() && ok; ++folder_index) {
        const FolderDef &folder = header.folders[folder_index];
        const std::size_t folder_packs = folder.pack_streams.empty() ? 1 : folder.pack_streams.size();
        if (pack_cursor + folder_packs > header.pack_sizes.size()) {
            ok = false;
            break;
        }
        if (!folder_has_aes(folder)) {
            for (std::size_t k = 0; k < folder_packs; ++k) {
                const uint64_t size = header.pack_sizes[pack_cursor];
                ok = write_pack(source, target, kSignatureHeaderSize + source_offset, size, nullptr, nullptr, size);
                if (!ok) {
                    break;
                }
                new_sizes.push_back(size);
                data_size += size;
                source_offset += size;
                ++pack_cursor;
            }
            continue;
        }
        // Encrypted folder shape: [AES, main], one bond {1, 0}, one pack stream. This is
        // what 7-Zip emits for non-BCJ2 codecs; anything else needs a graph this path
        // does not rewrite.
        if (folder.coders.size() != 2 || folder.bonds.size() != 1 || folder_packs != 1 ||
            !is_method(folder.coders[0], kIdAes) || folder.coders[1].num_in != 1 ||
            folder.coders[1].num_out != 1) {
            ok = false;
            break;
        }
        AesProps props;
        if (!decode_aes_props(folder.coders[0].props, props) || props.iv.size() != 16 ||
            props.iv.size() != 16) {
            ok = false;
            break;
        }
        auto key = az::crypto::sevenz_kdf_sha256(password->bytes(), byte_span(props.salt), props.cycles);
        if (!key) {
            target.close();
            az::io::wipe_file(temp_path);
            return Result<CryptoPrep>::failure(key.error());
        }
        std::vector<Byte> key_bytes = key_vector(key.value());
        const uint64_t cipher_size = header.pack_sizes[pack_cursor];
        const uint64_t plain_size = folder.unpack.at(0);
        ok = write_pack(source, target, kSignatureHeaderSize + source_offset, cipher_size,
                        &key_bytes, &props.iv, plain_size);
        az::crypto::secure_wipe(key_bytes.data(), key_bytes.size());
        if (!ok) {
            break;
        }
        new_sizes.push_back(plain_size);
        data_size += plain_size;
        source_offset += cipher_size;
        ++pack_cursor;

        FolderDef rewritten;
        rewritten.coders.push_back(folder.coders[1]);
        rewritten.unpack.push_back(folder.unpack.at(1));
        header.folders[folder_index] = std::move(rewritten);
    }
    if (!ok || pack_cursor != header.pack_sizes.size()) {
        target.close();
        az::io::wipe_file(temp_path);
        return Result<CryptoPrep>::failure(corrupt("cannot decrypt the archive's pack streams"));
    }

    header.pack_pos = 0;
    header.pack_sizes = std::move(new_sizes);
    const std::vector<Byte> plain_header = build_plain_header(header);

    // Signature header: next-header offset counts from byte 32, CRC over the start
    // record and over the header body, exactly as 7zIn.c validates them.
    std::vector<Byte> start;
    write_u64(start, data_size);
    write_u64(start, plain_header.size());
    write_u32(start, az::codec::crc32(plain_header.data(), plain_header.size()));
    std::vector<Byte> signature_bytes;
    signature_bytes.insert(signature_bytes.end(), kMagic, kMagic + sizeof(kMagic));
    signature_bytes.push_back(0);  // major
    signature_bytes.push_back(4);  // minor
    write_u32(signature_bytes, az::codec::crc32(start.data(), start.size()));
    signature_bytes.insert(signature_bytes.end(), start.begin(), start.end());

    target.write(reinterpret_cast<const char *>(plain_header.data()),
                 static_cast<std::streamsize>(plain_header.size()));
    target.seekp(0);
    target.write(reinterpret_cast<const char *>(signature_bytes.data()),
                 static_cast<std::streamsize>(signature_bytes.size()));
    target.flush();
    if (!target) {
        target.close();
        az::io::wipe_file(temp_path);
        return Result<CryptoPrep>::failure(
            make_error(AzErrorCode::IoDiskFull, "7z crypto: cannot write the temp archive"));
    }
    target.close();
    return Result<CryptoPrep>::success(CryptoPrep{.copy_path = temp_path,
                                                  .header_encrypted = header_encrypted,
                                                  .content_encrypted = true});
}

}  // namespace az::format::sevenzip

#else  // !AZ_HAVE_7Z_CONTAINER

namespace az::format::sevenzip {

auto prepare_encrypted_copy(const std::string &path, PasswordRef password) -> Result<CryptoPrep> {
    static_cast<void>(path);
    static_cast<void>(password);
    return Result<CryptoPrep>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                  "7z: this build has no container backend",
                                                  "rebuild with AZ_WITH_7ZSDK=ON"));
}

}  // namespace az::format::sevenzip

#endif  // AZ_HAVE_7Z_CONTAINER
