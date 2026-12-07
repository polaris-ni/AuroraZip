/// @file src/core/format/sevenz_writer.cpp
/// @brief 7z container writer over the 7z SDK public-domain codec primitives (TASK.md T1.3).
///
/// The SDK's C layer has no out-archive API (7zUpdate lives in the CPP layer, which is
/// not linked here). This file therefore owns the 7z header layout -- as DESIGN.md
/// AZ-DES-03 requires for container creation -- and uses only the SDK's public-domain
/// C codecs (Copy/LZMA/LZMA2/PPMD/BCJ2). The header is written uncompressed, with a
/// start-header CRC and per-entry CRCs, so both our own reader and libarchive can
/// validate the archive without a header-decoding step.
///
/// Scope: no AES (T2.1), no volumes, no comments. Unknown codec slugs are rejected
/// rather than silently downgraded. Large archives are buffered in memory until
/// finish(); the streaming pipeline (T1.8) will introduce bounded spill-to-disk.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/format/registry.h"
#include "az/logger.h"

#if defined(AZ_HAVE_7Z_CONTAINER)

#include <7z.h>
#include <7zAlloc.h>
#include <7zTypes.h>
#include <Bcj2.h>
#include <Lzma2Enc.h>
#include <LzmaEnc.h>
#include <Ppmd7.h>

namespace az::format::sevenzip {
namespace {

// NIDs from DOC/7zFormat.txt.
constexpr Byte kNidEnd = 0x00;
constexpr Byte kNidHeader = 0x01;
constexpr Byte kNidMainStreamsInfo = 0x04;
constexpr Byte kNidFilesInfo = 0x05;
constexpr Byte kNidPackInfo = 0x06;
constexpr Byte kNidUnpackInfo = 0x07;
constexpr Byte kNidSubStreamsInfo = 0x08;
constexpr Byte kNidSize = 0x09;
constexpr Byte kNidCrc = 0x0A;
constexpr Byte kNidFolder = 0x0B;
constexpr Byte kNidCodersUnpackSize = 0x0C;
constexpr Byte kNidNumUnpackStream = 0x0D;
constexpr Byte kNidEmptyStream = 0x0E;
constexpr Byte kNidEmptyFile = 0x0F;
constexpr Byte kNidName = 0x11;
constexpr Byte kNidMTime = 0x14;
constexpr Byte kNidWinAttributes = 0x15;

constexpr uint64_t kSignatureHeaderSize = 32;
constexpr uint64_t kEpochShiftTicks = 11644473600ull * 10000000ull;

const ISzAlloc kAlloc{SzAlloc, SzFree};
const ISzAlloc kAllocBig{SzAllocTemp, SzFreeTemp};

void write_u16(std::vector<Byte> &out, uint16_t value);

/// @brief 7z UINT64 variable-length number (DOC/7zFormat.txt).
void write_number(std::vector<Byte> &out, uint64_t value) {
    for (unsigned i = 0; i < 7; ++i) {
        const uint64_t limit = 1ull << (7 - i);
        if (value < limit) {
            out.push_back(static_cast<Byte>((0xFFu << (8 - i)) | (value >> (8 * i))));
            for (unsigned j = 0; j < i; ++j) {
                out.push_back(static_cast<Byte>(value >> (8 * j)));
            }
            return;
        }
    }
    if (value < (1ull << 56)) {
        out.push_back(0xFE);
        for (unsigned j = 0; j < 7; ++j) {
            out.push_back(static_cast<Byte>(value >> (8 * j)));
        }
        return;
    }
    out.push_back(0xFF);
    for (unsigned j = 0; j < 8; ++j) {
        out.push_back(static_cast<Byte>(value >> (8 * j)));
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

/// @brief UTF-8 to UTF-16LE; 7z names are NUL-terminated wchar_t units (01 §7).
auto utf8_to_utf16(const std::string &text) -> std::vector<Byte> {
    std::vector<Byte> out;
    out.reserve((text.size() + 1) * 2);
    size_t i = 0;
    while (i < text.size()) {
        const auto lead = static_cast<unsigned char>(text[i]);
        uint32_t cp = 0;
        size_t width = 1;
        if (lead < 0x80u) {
            cp = lead;
        } else if ((lead & 0xE0u) == 0xC0u && i + 1 < text.size()) {
            cp = ((lead & 0x1Fu) << 6) | (static_cast<unsigned char>(text[i + 1]) & 0x3Fu);
            width = 2;
        } else if ((lead & 0xF0u) == 0xE0u && i + 2 < text.size()) {
            cp = ((lead & 0x0Fu) << 12) | ((static_cast<unsigned char>(text[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(text[i + 2]) & 0x3Fu);
            width = 3;
        } else if ((lead & 0xF8u) == 0xF0u && i + 3 < text.size()) {
            cp = ((lead & 0x07u) << 18) | ((static_cast<unsigned char>(text[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<unsigned char>(text[i + 2]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(text[i + 3]) & 0x3Fu);
            width = 4;
        } else {
            cp = 0xFFFDu;
        }
        i += width;
        if (cp < 0x10000u) {
            write_u16(out, static_cast<uint16_t>(cp));
        } else {
            cp -= 0x10000u;
            write_u16(out, static_cast<uint16_t>(0xD800u + (cp >> 10)));
            write_u16(out, static_cast<uint16_t>(0xDC00u + (cp & 0x3FFu)));
        }
    }
    write_u16(out, 0);
    return out;
}

void write_u16(std::vector<Byte> &out, uint16_t value) {
    out.push_back(static_cast<Byte>(value));
    out.push_back(static_cast<Byte>(value >> 8));
}

void write_bits(std::vector<Byte> &out, const std::vector<bool> &flags) {
    out.assign((flags.size() + 7) / 8, 0);
    for (size_t i = 0; i < flags.size(); ++i) {
        if (flags[i]) {
            out[i / 8] |= static_cast<Byte>(0x80u >> (i % 8));
        }
    }
}

/// @brief SDK ISeqOutStream adapter appending into a vector.
struct VectorOutStream {
    ISeqOutStream vt;
    std::vector<Byte> bytes;

    VectorOutStream() { vt.Write = &write; }

    static auto write(ISeqOutStreamPtr self, const void *buffer, size_t size) -> size_t {
        auto *stream = reinterpret_cast<VectorOutStream *>(const_cast<ISeqOutStream *>(self));
        const auto *begin = static_cast<const Byte *>(buffer);
        stream->bytes.insert(stream->bytes.end(), begin, begin + size);
        return size;
    }
};

/// @brief SDK ISeqInStream adapter over an in-memory block.
struct MemoryInStream {
    ISeqInStream vt;
    const Byte *data = nullptr;
    size_t size = 0;
    size_t pos = 0;

    MemoryInStream() { vt.Read = &read; }

    static auto read(ISeqInStreamPtr self, void *buffer, size_t *size) -> SRes {
        auto *stream = reinterpret_cast<MemoryInStream *>(const_cast<ISeqInStream *>(self));
        const size_t remaining = stream->size - stream->pos;
        const size_t take = std::min(*size, remaining);
        if (take != 0) {
            std::memcpy(buffer, stream->data + stream->pos, take);
            stream->pos += take;
        }
        *size = take;
        return SZ_OK;
    }
};

/// @brief SDK IByteOut adapter for the PPMD range encoder.
struct ByteOutStream {
    IByteOut vt;
    std::vector<Byte> bytes;

    ByteOutStream() { vt.Write = &write; }

    static void write(IByteOutPtr self, Byte value) {
        reinterpret_cast<ByteOutStream *>(const_cast<IByteOut *>(self))->bytes.push_back(value);
    }
};

enum class Method : int { Copy, Lzma1, Lzma2, Ppmd, Bcj2 };

struct Coder {
    Method method = Method::Copy;
    std::vector<Byte> props;
    unsigned num_in = 1;
    unsigned num_out = 1;
};

struct Folder {
    std::vector<Coder> coders;
    std::vector<std::pair<uint64_t, uint64_t>> bonds;  // {in index, out index}
    std::vector<uint64_t> packed_indices;
    std::vector<uint64_t> unpack_sizes;  // one per coder output stream
    std::vector<uint64_t> pack_sizes;    // one per packed stream
    std::vector<uint32_t> pack_crcs;
    std::vector<size_t> files;           // file records sharing this folder
};

struct FileRecord {
    std::string path;
    az::format::EntryKind kind = az::format::EntryKind::File;
    uint64_t size = 0;
    uint32_t crc = 0;
    uint64_t mtime = 0;
    uint32_t attributes = 0;
    bool empty_stream = false;
    bool empty_file = false;
    size_t folder = std::numeric_limits<size_t>::max();
};

/// @brief 7z method IDs as big-endian byte sequences (SDK SzGetNextFolderItem).
auto method_bytes(Method method) -> std::vector<Byte> {
    switch (method) {
    case Method::Copy:
        return {0x00};
    case Method::Lzma1:
        return {0x03, 0x01, 0x01};
    case Method::Lzma2:
        return {0x21};
    case Method::Ppmd:
        return {0x03, 0x04, 0x01};
    case Method::Bcj2:
        // k_BCJ2 in 7zDec.c is 0x0303011B (7-Zip's x86 BCJ2 method ID).
        return {0x03, 0x03, 0x01, 0x1B};
    }
    return {0x00};
}

auto encode_copy(const std::vector<Byte> &input) -> std::vector<Byte> { return input; }

auto encode_lzma(const std::vector<Byte> &input, int level, std::vector<Byte> &props) -> std::vector<Byte> {
    CLzmaEncProps enc_props;
    LzmaEncProps_Init(&enc_props);
    enc_props.level = std::clamp(level, 0, 9);
    CLzmaEncHandle encoder = LzmaEnc_Create(&kAlloc);
    if (encoder == nullptr) {
        return {};
    }
    if (LzmaEnc_SetProps(encoder, &enc_props) != SZ_OK) {
        LzmaEnc_Destroy(encoder, &kAlloc, &kAllocBig);
        return {};
    }
    Byte props_buf[16] = {};
    SizeT props_size = sizeof(props_buf);
    if (LzmaEnc_WriteProperties(encoder, props_buf, &props_size) != SZ_OK) {
        LzmaEnc_Destroy(encoder, &kAlloc, &kAllocBig);
        return {};
    }
    props.assign(props_buf, props_buf + props_size);

    VectorOutStream out;
    MemoryInStream in;
    in.data = input.data();
    in.size = input.size();
    const SRes res = LzmaEnc_Encode(encoder, &out.vt, &in.vt, nullptr, &kAlloc, &kAllocBig);
    LzmaEnc_Destroy(encoder, &kAlloc, &kAllocBig);
    if (res != SZ_OK) {
        return {};
    }
    return std::move(out.bytes);
}

auto encode_lzma2(const std::vector<Byte> &input, int level, std::vector<Byte> &props) -> std::vector<Byte> {
    CLzma2EncProps enc_props;
    Lzma2EncProps_Init(&enc_props);
    enc_props.lzmaProps.level = std::clamp(level, 0, 9);
    Lzma2EncProps_Normalize(&enc_props);
    CLzma2EncHandle encoder = Lzma2Enc_Create(&kAlloc, &kAllocBig);
    if (encoder == nullptr) {
        return {};
    }
    if (Lzma2Enc_SetProps(encoder, &enc_props) != SZ_OK) {
        Lzma2Enc_Destroy(encoder);
        return {};
    }
    props.assign(1, Lzma2Enc_WriteProperties(encoder));

    VectorOutStream out;
    MemoryInStream in;
    in.data = input.data();
    in.size = input.size();
    const SRes res = Lzma2Enc_Encode2(encoder, &out.vt, nullptr, nullptr, &in.vt, nullptr, 0, nullptr);
    Lzma2Enc_Destroy(encoder);
    if (res != SZ_OK) {
        return {};
    }
    return std::move(out.bytes);
}

auto encode_ppmd(const std::vector<Byte> &input, int level, std::vector<Byte> &props) -> std::vector<Byte> {
    constexpr unsigned kOrder = 6;
    const uint32_t memory = level <= 3 ? (1u << 16) : (level <= 5 ? (1u << 20) : (level <= 7 ? (1u << 22) : (1u << 24)));
    CPpmd7 *model = static_cast<CPpmd7 *>(ISzAlloc_Alloc(&kAlloc, sizeof(CPpmd7)));
    if (model == nullptr) {
        return {};
    }
    Ppmd7_Construct(model);
    if (!Ppmd7_Alloc(model, memory, &kAlloc)) {
        ISzAlloc_Free(&kAlloc, model);
        return {};
    }
    Ppmd7_Init(model, kOrder);
    ByteOutStream out;
    model->rc.enc.Stream = &out.vt;
    Ppmd7z_Init_RangeEnc(model);
    Ppmd7z_EncodeSymbols(model, input.data(), input.data() + input.size());
    Ppmd7z_Flush_RangeEnc(model);
    Ppmd7_Free(model, &kAlloc);
    ISzAlloc_Free(&kAlloc, model);

    props.clear();
    props.push_back(static_cast<Byte>(kOrder));
    write_u32(props, memory);
    return std::move(out.bytes);
}

/// @brief Split one block into the four BCJ2 substreams (main/call/jump/rc).
auto encode_bcj2_streams(const std::vector<Byte> &input) -> std::array<std::vector<Byte>, 4> {
    std::array<std::vector<Byte>, 4> streams;
    if (input.empty()) {
        return streams;
    }
    constexpr size_t kBufferSize = 1u << 16;
    std::array<std::vector<Byte>, 4> buffers;
    for (auto &buffer : buffers) {
        buffer.resize(kBufferSize);
    }
    CBcj2Enc encoder;
    Bcj2Enc_Init(&encoder);
    for (unsigned i = 0; i < 4; ++i) {
        encoder.bufs[i] = buffers[i].data();
        encoder.lims[i] = buffers[i].data() + kBufferSize;
    }
    encoder.src = input.data();
    encoder.srcLim = input.data() + input.size();
    encoder.finishMode = BCJ2_ENC_FINISH_MODE_END_STREAM;
    encoder.relatLimit = BCJ2_ENC_RELAT_LIMIT_DEFAULT;
    Bcj2Enc_SET_FileSize(&encoder, input.size());

    // Each pass either consumes input or drains a full output buffer; the bound
    // prevents a malformed SDK state from spinning forever.
    const size_t max_passes = input.size() * 2 + 64;
    for (size_t pass = 0; pass < max_passes && !Bcj2Enc_IsFinished(&encoder); ++pass) {
        Bcj2Enc_Encode(&encoder);
        for (unsigned i = 0; i < 4; ++i) {
            const size_t used = static_cast<size_t>(encoder.bufs[i] - buffers[i].data());
            if (used != 0) {
                streams[i].insert(streams[i].end(), buffers[i].begin(), buffers[i].begin() + static_cast<std::ptrdiff_t>(used));
                encoder.bufs[i] = buffers[i].data();
                encoder.lims[i] = buffers[i].data() + kBufferSize;
            }
        }
        if (encoder.state < BCJ2_NUM_STREAMS) {
            continue;  // output buffer was full; drained above
        }
        if (encoder.state == BCJ2_ENC_STATE_ORIG && encoder.src == encoder.srcLim) {
            // END_STREAM flushes the range coder on the final call; a second pass
            // with the same srcLim lets it emit the tail.
            continue;
        }
    }
    if (!Bcj2Enc_IsFinished(&encoder)) {
        return {};
    }
    return streams;
}

auto next_method(const std::string &slug, int level) -> Method {
    if (slug.empty() || slug == "lzma2") {
        return level == 0 ? Method::Copy : Method::Lzma2;
    }
    if (slug == "copy" || slug == "store") {
        return Method::Copy;
    }
    if (slug == "lzma" || slug == "lzma1") {
        return Method::Lzma1;
    }
    if (slug == "ppmd") {
        return Method::Ppmd;
    }
    if (slug == "bcj2") {
        return Method::Bcj2;
    }
    return Method::Copy;
}

/// @brief Emit one folder description; payload bytes are appended to `packets`.
auto encode_folder(const std::vector<Byte> &input, Method method, int level, std::vector<std::vector<Byte>> &packets)
    -> Folder {
    Folder folder;
    switch (method) {
    case Method::Copy:
    case Method::Lzma1:
    case Method::Lzma2:
    case Method::Ppmd: {
        Coder coder;
        coder.method = method;
        std::vector<Byte> payload;
        switch (method) {
        case Method::Copy:
            payload = encode_copy(input);
            break;
        case Method::Lzma1:
            payload = encode_lzma(input, level, coder.props);
            break;
        case Method::Lzma2:
            payload = encode_lzma2(input, level, coder.props);
            break;
        case Method::Ppmd:
            payload = encode_ppmd(input, level, coder.props);
            break;
        default:
            break;
        }
        folder.coders.push_back(std::move(coder));
        folder.unpack_sizes.push_back(input.size());
        folder.pack_sizes.push_back(payload.size());
        folder.pack_crcs.push_back(az::codec::crc32(payload.data(), payload.size()));
        packets.push_back(std::move(payload));
        break;
    }
    case Method::Bcj2: {
        // A 7z BCJ2 folder has one fixed shape (7zDec.c CheckSupportedFolder):
        // three main-method coders feed BCJ2's MAIN/CALL/JUMP inputs, BCJ2 is the
        // fourth coder, and the raw range-coder stream is the fourth packed stream.
        // The SDK also declares BCJ2 with four *input* streams and one output.
        // Any other arrangement is rejected at parse time, so mirror it exactly.
        const auto streams = encode_bcj2_streams(input);
        if (streams[3].empty() || (streams[0].empty() && !input.empty())) {
            return {};
        }
        std::vector<Byte> jump_props;
        std::vector<Byte> call_props;
        std::vector<Byte> main_props;
        const std::vector<Byte> jump = encode_lzma(streams[2], level, jump_props);
        const std::vector<Byte> call = encode_lzma(streams[1], level, call_props);
        const std::vector<Byte> main = encode_lzma(streams[0], level, main_props);
        if (jump.empty() || call.empty() || main.empty()) {
            return {};
        }

        // Coder order is jump, call, main, bcj2. Bonds map each main coder's
        // output onto the matching BCJ2 input (in indices 0, 1, 2 -> 3, 4, 5).
        const std::vector<const std::vector<Byte> *> props = {&jump_props, &call_props, &main_props};
        for (const std::vector<Byte> *prop : props) {
            Coder coder;
            coder.method = Method::Lzma1;
            coder.props = *prop;
            folder.coders.push_back(std::move(coder));
        }
        Coder bcj2;
        bcj2.method = Method::Bcj2;
        bcj2.num_in = 4;
        folder.coders.push_back(std::move(bcj2));
        folder.bonds = {{5, 0}, {4, 1}, {3, 2}};
        folder.packed_indices = {2, 6, 1, 0};

        // One unpack size per coder: jump, call, main, then the folder output.
        folder.unpack_sizes = {streams[2].size(), streams[1].size(), streams[0].size(), input.size()};

        // Packed stream order must be MAIN, RC, CALL, JUMP so that the SDK's
        // hardcoded packPositions{0,1,2,3} lookup decodes the right payload.
        for (const std::vector<Byte> *packet : {&main, &streams[3], &call, &jump}) {
            folder.pack_sizes.push_back(packet->size());
            folder.pack_crcs.push_back(az::codec::crc32(packet->data(), packet->size()));
            packets.push_back(*packet);
        }
        break;
    }
    }
    return folder;
}

void serialize_folder(const Folder &folder, std::vector<Byte> &out) {
    write_number(out, folder.coders.size());
    for (const Coder &coder : folder.coders) {
        const auto id = method_bytes(coder.method);
        Byte flags = static_cast<Byte>(id.size() & 0x0Fu);
        if (coder.num_in != 1 || coder.num_out != 1) {
            flags |= 0x10;
        }
        if (!coder.props.empty()) {
            flags |= 0x20;
        }
        out.push_back(flags);
        out.insert(out.end(), id.begin(), id.end());
        if (flags & 0x10) {
            write_number(out, coder.num_in);
            write_number(out, coder.num_out);
        }
        if (!coder.props.empty()) {
            write_number(out, coder.props.size());
            out.insert(out.end(), coder.props.begin(), coder.props.end());
        }
    }
    // 7zFormat.txt: NumBindPairs = NumOutStreamsTotal - 1; the count itself is
    // NEVER stored. Every coder here has one output, so the implied count is
    // coders.size() - 1. Writing an explicit count desynchronises every parser.
    // Packed indices are also omitted when there is only one packed stream.
    for (const auto &[in_index, out_index] : folder.bonds) {
        write_number(out, in_index);
        write_number(out, out_index);
    }
    if (folder.packed_indices.size() > 1) {
        for (uint64_t index : folder.packed_indices) {
            write_number(out, index);
        }
    }
}

/// @brief Build the complete uncompressed header (01 §3.1, DOC/7zFormat.txt).
auto build_header(const std::vector<Folder> &folders, const std::vector<FileRecord> &files) -> std::vector<Byte> {
    std::vector<Byte> header;
    header.push_back(kNidHeader);
    header.push_back(kNidMainStreamsInfo);
    header.push_back(kNidPackInfo);
    // PackPos is relative to the byte after the signature header, where the packed
    // streams start. The SDK checks PackPos + sum(sizes) <= StartHeader.NextHeaderOffset.
    write_number(header, 0);
    size_t packet_count = 0;
    for (const Folder &folder : folders) {
        packet_count += folder.pack_sizes.size();
    }
    write_number(header, packet_count);
    header.push_back(kNidSize);
    for (const Folder &folder : folders) {
        for (uint64_t size : folder.pack_sizes) {
            write_number(header, size);
        }
    }
    header.push_back(kNidCrc);
    header.push_back(1);  // all CRCs defined
    for (const Folder &folder : folders) {
        for (uint32_t crc : folder.pack_crcs) {
            write_u32(header, crc);
        }
    }
    header.push_back(kNidEnd);

    header.push_back(kNidUnpackInfo);
    header.push_back(kNidFolder);
    write_number(header, folders.size());
    header.push_back(0);  // external = 0, folders are stored inline
    for (const Folder &folder : folders) {
        serialize_folder(folder, header);
    }
    header.push_back(kNidCodersUnpackSize);
    for (const Folder &folder : folders) {
        for (uint64_t size : folder.unpack_sizes) {
            write_number(header, size);
        }
    }
    // No folder-level CRC: every substream carries its own CRC below, which is
    // what the SDK reader expects when FolderCRCs is absent.
    header.push_back(kNidEnd);

    header.push_back(kNidSubStreamsInfo);
    header.push_back(kNidNumUnpackStream);
    for (const Folder &folder : folders) {
        write_number(header, folder.files.size());
    }
    bool has_sizes = false;
    for (const Folder &folder : folders) {
        if (folder.files.size() > 1) {
            has_sizes = true;
        }
    }
    if (has_sizes) {
        header.push_back(kNidSize);
        for (const Folder &folder : folders) {
            for (size_t i = 0; i + 1 < folder.files.size(); ++i) {
                write_number(header, files[folder.files[i]].size);
            }
        }
    }
    header.push_back(kNidCrc);
    header.push_back(1);
    for (const FileRecord &file : files) {
        if (!file.empty_stream) {
            write_u32(header, file.crc);
        }
    }
    header.push_back(kNidEnd);
    header.push_back(kNidEnd);  // end of MainStreamsInfo

    header.push_back(kNidFilesInfo);
    write_number(header, files.size());
    std::vector<bool> empty_stream(files.size(), false);
    std::vector<bool> empty_file(files.size(), false);
    bool any_empty = false;
    for (size_t i = 0; i < files.size(); ++i) {
        empty_stream[i] = files[i].empty_stream;
        empty_file[i] = files[i].empty_file;
        any_empty = any_empty || files[i].empty_stream;
    }
    if (any_empty) {
        std::vector<Byte> bits;
        write_bits(bits, empty_stream);
        header.push_back(kNidEmptyStream);
        write_number(header, bits.size());
        header.insert(header.end(), bits.begin(), bits.end());
        // kEmptyFile is indexed by the *empty streams only*, not by every file.
        std::vector<bool> empty_file_bits;
        for (size_t i = 0; i < files.size(); ++i) {
            if (files[i].empty_stream) {
                empty_file_bits.push_back(empty_file[i]);
            }
        }
        write_bits(bits, empty_file_bits);
        header.push_back(kNidEmptyFile);
        write_number(header, bits.size());
        header.insert(header.end(), bits.begin(), bits.end());
    }

    std::vector<Byte> names;
    for (const FileRecord &file : files) {
        const auto encoded = utf8_to_utf16(file.path);
        names.insert(names.end(), encoded.begin(), encoded.end());
    }
    header.push_back(kNidName);
    write_number(header, names.size() + 1);
    header.push_back(0);  // external = 0
    header.insert(header.end(), names.begin(), names.end());

    if (!files.empty()) {
        header.push_back(kNidMTime);
        write_number(header, 2 + files.size() * 8);
        header.push_back(1);  // all defined
        header.push_back(0);  // external = 0
        for (const FileRecord &file : files) {
            write_u64(header, file.mtime);
        }
        header.push_back(kNidWinAttributes);
        write_number(header, 2 + files.size() * 4);
        header.push_back(1);
        header.push_back(0);
        for (const FileRecord &file : files) {
            write_u32(header, file.attributes);
        }
    }
    header.push_back(kNidEnd);  // end of FilesInfo
    header.push_back(kNidEnd);  // end of Header
    return header;
}

class SevenZipWriter final : public IArchiveWriter {
  public:
    SevenZipWriter(std::string path, CreateOptions options) : path_(std::move(path)), options_(std::move(options)) {
#if defined(_WIN32)
        fopen_s(&file_, path_.c_str(), "wb");
#else
        file_ = std::fopen(path_.c_str(), "wb");
#endif
        if (file_ == nullptr) {
            log::error(log::Channel::Format, "7z writer: cannot open " + path_ + " for writing");
        }
    }

    ~SevenZipWriter() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    auto add(const EntryInfo &info, ByteReader &source) -> Result<void> override {
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "7z writer target not open", "check the output path"));
        }
        FileRecord record;
        record.path = info.path;
        record.kind = info.kind;
        record.attributes = info.kind == EntryKind::Directory ? 0x10u : 0x20u;
        // EntryInfo.mtime is Unix seconds; 7z stores FILETIME ticks since 1601.
        const uint64_t unix_seconds = options_.store_mtime ? info.mtime : 0;
        record.mtime = (unix_seconds * 10000000ull) + kEpochShiftTicks;
        record.empty_stream = info.kind == EntryKind::Directory;
        record.empty_file = info.kind != EntryKind::Directory;

        std::vector<Byte> payload;
        if (!record.empty_stream) {
            auto bytes = read_all(source);
            if (!bytes.ok()) {
                return Result<void>::failure(bytes.error());
            }
            payload = std::move(bytes.value());
            record.size = payload.size();
            record.crc = az::codec::crc32(payload.data(), payload.size());
            if (payload.empty()) {
                record.empty_stream = true;
                record.empty_file = true;
            }
        }
        const bool is_empty = record.empty_stream;
        files_.push_back(std::move(record));
        const size_t file_index = files_.size() - 1;
        if (is_empty) {
            return Result<void>::success();
        }

        if (!options_.solid) {
            return flush_block({file_index}, std::move(payload));
        }
        block_.push_back({file_index, std::move(payload)});
        const size_t threshold = options_.solid_block == 0 ? std::numeric_limits<size_t>::max() : options_.solid_block;
        if (block_.size() >= threshold) {
            return flush_pending();
        }
        return Result<void>::success();
    }

    auto finish() -> Result<void> override {
        if (finished_) {
            return Result<void>::success();
        }
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "7z writer target not open", "check the output path"));
        }
        auto flushed = flush_pending();
        if (!flushed) {
            return Result<void>::failure(flushed.error());
        }

        // Packets were accumulated in encode order; flatten them so PackInfo offsets
        // stay deterministic and match the per-folder sizes written in the header.
        std::vector<Byte> packets;
        for (const auto &packet : packets_) {
            packets.insert(packets.end(), packet.begin(), packet.end());
        }
        const std::vector<Byte> header = build_header(folders_, files_);

        std::vector<Byte> start;
        start.reserve(20);
        write_u64(start, packets.size());  // header offset relative to the 32-byte signature
        write_u64(start, header.size());
        write_u32(start, az::codec::crc32(header.data(), header.size()));
        std::vector<Byte> signature;
        const Byte magic[6] = {'7', 'z', 0xBC, 0xAF, 0x27, 0x1C};
        signature.insert(signature.end(), magic, magic + 6);
        signature.push_back(0);  // major
        signature.push_back(4);  // minor
        write_u32(signature, az::codec::crc32(start.data(), start.size()));
        signature.insert(signature.end(), start.begin(), start.end());

        const bool wrote_signature = std::fwrite(signature.data(), 1, signature.size(), file_) == signature.size();
        const bool wrote_packets = packets.empty() || std::fwrite(packets.data(), 1, packets.size(), file_) == packets.size();
        const bool wrote_header = std::fwrite(header.data(), 1, header.size(), file_) == header.size();
        if (std::fflush(file_) != 0 || !wrote_signature || !wrote_packets || !wrote_header) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "7z writer could not flush " + path_, "check free disk space"));
        }
        finished_ = true;
        return Result<void>::success();
    }

  private:
    struct BlockItem {
        size_t file;
        std::vector<Byte> bytes;
    };

    static auto read_all(ByteReader &source) -> Result<std::vector<Byte>> {
        std::vector<Byte> out;
        std::array<uint8_t, 1u << 16> buffer{};
        for (;;) {
            size_t got = 0;
            auto result = source.read(buffer.data(), buffer.size(), got);
            if (!result) {
                return Result<std::vector<Byte>>::failure(result.error());
            }
            if (got == 0) {
                break;
            }
            out.insert(out.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(got));
        }
        return Result<std::vector<Byte>>::success(std::move(out));
    }

    auto flush_block(const std::vector<size_t> &indices, const std::vector<Byte> &bytes) -> Result<void> {
        const Method method = next_method(options_.codec, options_.level);
        std::vector<std::vector<Byte>> new_packets;
        Folder folder = encode_folder(bytes, method, options_.level, new_packets);
        if (folder.unpack_sizes.empty()) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatUnsupported, "7z codec failed: " + options_.codec,
                           "choose copy, lzma, lzma2, ppmd or bcj2"));
        }
        folder.files = indices;
        for (auto &packet : new_packets) {
            packets_.push_back(std::move(packet));
        }
        folders_.push_back(std::move(folder));
        return Result<void>::success();
    }

    auto flush_pending() -> Result<void> {
        if (block_.empty()) {
            return Result<void>::success();
        }
        std::vector<size_t> indices;
        std::vector<Byte> joined;
        for (auto &item : block_) {
            indices.push_back(item.file);
            joined.insert(joined.end(), item.bytes.begin(), item.bytes.end());
        }
        block_.clear();
        return flush_block(indices, joined);
    }

    std::string path_;
    CreateOptions options_;
    std::FILE *file_ = nullptr;
    bool finished_ = false;
    std::vector<FileRecord> files_;
    std::vector<BlockItem> block_;
    std::vector<Folder> folders_;
    std::vector<std::vector<Byte>> packets_;
};

auto create_writer(const std::string &path, const CreateOptions &options) -> Result<std::unique_ptr<IArchiveWriter>> {
    if (options.level < 0 || options.level > 9) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::JobspecInvalid, "compression level out of range", "use 0-9"));
    }
    const std::string &codec = options.codec;
    if (!codec.empty() && codec != "copy" && codec != "store" && codec != "lzma" && codec != "lzma1" &&
        codec != "lzma2" && codec != "ppmd" && codec != "bcj2") {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::JobspecInvalid, "unknown 7z codec \"" + codec + "\"",
                       "supported: copy, lzma, lzma2, ppmd, bcj2"));
    }
    if (!options.volume_size.empty()) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::FormatUnsupported, "7z volumes are not implemented",
                       "leave volume_size empty (T1.13)"));
    }
    return Result<std::unique_ptr<IArchiveWriter>>::success(
        std::make_unique<SevenZipWriter>(path, options));
}

}  // namespace

void register_writer() {
    if (auto reg = FormatRegistry::instance().register_writer(Format::SevenZip, create_writer); !reg) {
        log::error(log::Channel::Format, "7z writer registration rejected: " + reg.error().message);
    }
}

}  // namespace az::format::sevenzip

#else  // !AZ_HAVE_7Z_CONTAINER

namespace az::format::sevenzip {
void register_writer() {}  // SDK codec sources not linked: registry stays honest.
}  // namespace az::format::sevenzip

#endif  // AZ_HAVE_7Z_CONTAINER
