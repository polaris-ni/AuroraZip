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
/// Scope: AES-256 content/header encryption (T2.1 batch 2), no volumes, no comments.
/// Unknown codec slugs are rejected
/// rather than silently downgraded. Encoding runs on the bounded pipeline (01 §3.1):
/// solid/non-solid blocks and, for single large LZMA2 files, 2 MiB dictionary slices
/// are compressed by the worker pool with backpressure; payloads are still buffered
/// until finish(), and bounded spill-to-disk remains with the I/O layer (T1.13).

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/crypto/cipher.h"
#include "az/format/registry.h"
#include "az/fs/sanitize.h"
#include "az/io/path.h"
#include "az/logger.h"
#include "az/pipeline.h"

#ifdef AZ_HAVE_7Z_CONTAINER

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
constexpr Byte AURORA_K_NID_END = 0x00;
constexpr Byte AURORA_K_NID_HEADER = 0x01;
constexpr Byte AURORA_K_NID_MAIN_STREAMS_INFO = 0x04;
constexpr Byte AURORA_K_NID_FILES_INFO = 0x05;
constexpr Byte AURORA_K_NID_PACK_INFO = 0x06;
constexpr Byte AURORA_K_NID_UNPACK_INFO = 0x07;
constexpr Byte AURORA_K_NID_SUB_STREAMS_INFO = 0x08;
constexpr Byte AURORA_K_NID_SIZE = 0x09;
constexpr Byte AURORA_K_NID_CRC = 0x0A;
constexpr Byte AURORA_K_NID_FOLDER = 0x0B;
constexpr Byte AURORA_K_NID_CODERS_UNPACK_SIZE = 0x0C;
constexpr Byte AURORA_K_NID_NUM_UNPACK_STREAM = 0x0D;
constexpr Byte AURORA_K_NID_EMPTY_STREAM = 0x0E;
constexpr Byte AURORA_K_NID_EMPTY_FILE = 0x0F;
constexpr Byte AURORA_K_NID_NAME = 0x11;
constexpr Byte AURORA_K_NID_M_TIME = 0x14;
constexpr Byte AURORA_K_NID_WIN_ATTRIBUTES = 0x15;
constexpr Byte AURORA_K_NID_ENCODED_HEADER = 0x17;

/// 7z AES-256 coder tuning: 7-Zip's own encoder writes no salt and 2^19 KDF rounds.
constexpr unsigned AURORA_K_7Z_AES_CYCLES = 19;

constexpr uint64_t AURORA_K_SIGNATURE_HEADER_SIZE = 32;
constexpr uint64_t AURORA_K_EPOCH_SHIFT_TICKS = 11644473600ULL * 10000000ULL;

const ISzAlloc AURORA_K_ALLOC{.Alloc=SzAlloc, .Free=SzFree};
const ISzAlloc AURORA_K_ALLOC_BIG{.Alloc=SzAllocTemp, .Free=SzFreeTemp};

void write_u16(std::vector<Byte> &out, uint16_t value);

/// @brief 7z UINT64 variable-length number (DOC/7zFormat.txt).
void write_number(std::vector<Byte> &out, uint64_t value) {
    for (unsigned i = 0; i < 7; ++i) {
        const uint64_t limit = 1ULL << (7 - i);
        if (value < limit) {
            out.push_back(static_cast<Byte>((0xFFU << (8 - i)) | (value >> (8 * i))));
            for (unsigned j = 0; j < i; ++j) {
                out.push_back(static_cast<Byte>(value >> (8 * j)));
            }
            return;
        }
    }
    if (value < (1ULL << 56)) {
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
        if (lead < 0x80U) {
            cp = lead;
        } else if ((lead & 0xE0U) == 0xC0U && i + 1 < text.size()) {
            cp = ((lead & 0x1FU) << 6) | (static_cast<unsigned char>(text[i + 1]) & 0x3FU);
            width = 2;
        } else if ((lead & 0xF0U) == 0xE0U && i + 2 < text.size()) {
            cp = ((lead & 0x0FU) << 12) | ((static_cast<unsigned char>(text[i + 1]) & 0x3FU) << 6) |
                 (static_cast<unsigned char>(text[i + 2]) & 0x3FU);
            width = 3;
        } else if ((lead & 0xF8U) == 0xF0U && i + 3 < text.size()) {
            cp = ((lead & 0x07U) << 18) | ((static_cast<unsigned char>(text[i + 1]) & 0x3FU) << 12) |
                 ((static_cast<unsigned char>(text[i + 2]) & 0x3FU) << 6) |
                 (static_cast<unsigned char>(text[i + 3]) & 0x3FU);
            width = 4;
        } else {
            cp = 0xFFFDU;
        }
        i += width;
        if (cp < 0x10000U) {
            write_u16(out, static_cast<uint16_t>(cp));
        } else {
            cp -= 0x10000U;
            write_u16(out, static_cast<uint16_t>(0xD800U + (cp >> 10)));
            write_u16(out, static_cast<uint16_t>(0xDC00U + (cp & 0x3FFU)));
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
            out[i / 8] |= static_cast<Byte>(0x80U >> (i % 8));
        }
    }
}

/// @brief SDK ISeqOutStream adapter appending into a vector.
struct VectorOutStream {
    ISeqOutStream vt{};
    std::vector<Byte> bytes;

    VectorOutStream() { vt.Write = &write; }

    static auto write(ISeqOutStreamPtr self, const void *buffer, size_t size) -> size_t {
        auto *stream = reinterpret_cast<VectorOutStream *>(const_cast<ISeqOutStream *>(self));  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-type-const-cast): SDK C 回调以 void* 传递宿主指针
        const auto *begin = static_cast<const Byte *>(buffer);
        stream->bytes.insert(stream->bytes.end(), begin, std::next(begin, static_cast<std::ptrdiff_t>(size)));
        return size;
    }
};

/// @brief SDK ISeqInStream adapter over an in-memory block.
struct MemoryInStream {
    ISeqInStream vt{};
    const Byte *data = nullptr;
    size_t size = 0;
    size_t pos = 0;

    MemoryInStream() { vt.Read = &read; }

    static auto read(ISeqInStreamPtr self, void *buffer, size_t *size) -> SRes {
        auto *stream = reinterpret_cast<MemoryInStream *>(const_cast<ISeqInStream *>(self));  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-type-const-cast): SDK C 回调以 void* 传递宿主指针
        const size_t remaining = stream->size - stream->pos;
        const size_t take = std::min(*size, remaining);
        if (take != 0) {
            std::memcpy(buffer, std::next(stream->data, static_cast<std::ptrdiff_t>(stream->pos)), take);
            stream->pos += take;
        }
        *size = take;
        return SZ_OK;
    }
};

/// @brief SDK IByteOut adapter for the PPMD range encoder.
struct ByteOutStream {
    IByteOut vt{};
    std::vector<Byte> bytes;

    ByteOutStream() { vt.Write = &write; }

    static void write(IByteOutPtr self, Byte value) {
        reinterpret_cast<ByteOutStream *>(const_cast<IByteOut *>(self))->bytes.push_back(value);  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-type-const-cast): SDK C 回调以 void* 传递宿主指针
    }
};

enum class Method : uint8_t { Copy, Lzma1, Lzma2, Ppmd, Bcj2, Aes };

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
    case Method::Aes:
        return {0x06, 0xF1, 0x07, 0x01};
    }
    return {0x00};
}

auto encode_copy(const std::vector<Byte> &input) -> std::vector<Byte> { return input; }

auto encode_lzma(const std::vector<Byte> &input, int level, std::vector<Byte> &props, uint32_t dict_size = 0)
    -> std::vector<Byte> {
    CLzmaEncProps enc_props;
    LzmaEncProps_Init(&enc_props);
    enc_props.level = std::clamp(level, 0, 9);
    if (dict_size != 0) {
        enc_props.dictSize = dict_size;
    }
    CLzmaEncHandle encoder = LzmaEnc_Create(&AURORA_K_ALLOC);
    if (encoder == nullptr) {
        return {};
    }
    if (LzmaEnc_SetProps(encoder, &enc_props) != SZ_OK) {
        LzmaEnc_Destroy(encoder, &AURORA_K_ALLOC, &AURORA_K_ALLOC_BIG);
        return {};
    }
    Byte props_buf[16] = {};
    SizeT props_size = sizeof(props_buf);
    if (LzmaEnc_WriteProperties(encoder, props_buf, &props_size) != SZ_OK) {
        LzmaEnc_Destroy(encoder, &AURORA_K_ALLOC, &AURORA_K_ALLOC_BIG);
        return {};
    }
    props.assign(props_buf, std::next(props_buf, static_cast<std::ptrdiff_t>(props_size)));

    VectorOutStream out;
    MemoryInStream in;
    in.data = input.data();
    in.size = input.size();
    const SRes res = LzmaEnc_Encode(encoder, &out.vt, &in.vt, nullptr, &AURORA_K_ALLOC, &AURORA_K_ALLOC_BIG);
    LzmaEnc_Destroy(encoder, &AURORA_K_ALLOC, &AURORA_K_ALLOC_BIG);
    if (res != SZ_OK) {
        return {};
    }
    return std::move(out.bytes);
}

auto encode_lzma2(const std::vector<Byte> &input, int level, std::vector<Byte> &props, uint32_t dict_size = 0)
    -> std::vector<Byte> {
    CLzma2EncProps enc_props;
    Lzma2EncProps_Init(&enc_props);
    enc_props.lzmaProps.level = std::clamp(level, 0, 9);
    if (dict_size != 0) {
        enc_props.lzmaProps.dictSize = dict_size;
    }
    Lzma2EncProps_Normalize(&enc_props);
    CLzma2EncHandle encoder = Lzma2Enc_Create(&AURORA_K_ALLOC, &AURORA_K_ALLOC_BIG);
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
    constexpr unsigned k_order = 6;
    const uint32_t memory = level <= 3 ? (1U << 16) : (level <= 5 ? (1U << 20) : (level <= 7 ? (1U << 22) : (1U << 24)));
    auto *model = static_cast<CPpmd7 *>(ISzAlloc_Alloc(&AURORA_K_ALLOC, sizeof(CPpmd7)));
    if (model == nullptr) {
        return {};
    }
    Ppmd7_Construct(model);
    if (Ppmd7_Alloc(model, memory, &AURORA_K_ALLOC) == 0) {
        ISzAlloc_Free(&AURORA_K_ALLOC, model);
        return {};
    }
    Ppmd7_Init(model, k_order);
    ByteOutStream out;
    model->rc.enc.Stream = &out.vt;  // NOLINT(cppcoreguidelines-pro-type-union-access): SDK CPpmd7 的 range encoder 是 union 成员
    Ppmd7z_Init_RangeEnc(model);
    Ppmd7z_EncodeSymbols(model, input.data(), std::next(input.data(), static_cast<std::ptrdiff_t>(input.size())));
    Ppmd7z_Flush_RangeEnc(model);
    Ppmd7_Free(model, &AURORA_K_ALLOC);
    ISzAlloc_Free(&AURORA_K_ALLOC, model);

    props.clear();
    props.push_back(static_cast<Byte>(k_order));
    write_u32(props, memory);
    return std::move(out.bytes);
}

/// @brief Split one block into the four BCJ2 substreams (main/call/jump/rc).
auto encode_bcj2_streams(const std::vector<Byte> &input) -> std::array<std::vector<Byte>, 4> {
    std::array<std::vector<Byte>, 4> streams;
    if (input.empty()) {
        return streams;
    }
    constexpr size_t k_buffer_size = 1U << 16;
    std::array<std::vector<Byte>, 4> buffers;
    for (auto &buffer : buffers) {
        buffer.resize(k_buffer_size);
    }
    CBcj2Enc encoder;
    Bcj2Enc_Init(&encoder);
    for (unsigned i = 0; i < 4; ++i) {
        encoder.bufs[i] = buffers[i].data();  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index): SDK CBcj2Enc 的 C 数组按流号索引
        encoder.lims[i] = std::next(buffers[i].data(),  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index): 同上
                                    static_cast<std::ptrdiff_t>(k_buffer_size));
    }
    encoder.src = input.data();
    encoder.srcLim = std::next(input.data(), static_cast<std::ptrdiff_t>(input.size()));
    encoder.finishMode = BCJ2_ENC_FINISH_MODE_END_STREAM;
    encoder.relatLimit = BCJ2_ENC_RELAT_LIMIT_DEFAULT;
    Bcj2Enc_SET_FileSize(&encoder, input.size());

    // Each pass either consumes input or drains a full output buffer; the bound
    // prevents a malformed SDK state from spinning forever.
    const size_t max_passes = (input.size() * 2) + 64;
    for (size_t pass = 0; pass < max_passes && !Bcj2Enc_IsFinished(&encoder); ++pass) {
        Bcj2Enc_Encode(&encoder);
        for (unsigned i = 0; i < 4; ++i) {
            const auto used = static_cast<size_t>(std::distance(buffers[i].data(), encoder.bufs[i]));  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index): SDK CBcj2Enc 的 C 数组按流号索引
            if (used != 0) {
                streams[i].insert(streams[i].end(), buffers[i].begin(), std::next(buffers[i].begin(), static_cast<std::ptrdiff_t>(used)));  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index): 同上
                encoder.bufs[i] = buffers[i].data();  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index): SDK C 数组按流号索引
                encoder.lims[i] = std::next(buffers[i].data(),  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index): 同上
                                            static_cast<std::ptrdiff_t>(k_buffer_size));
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
auto encode_folder(const std::vector<Byte> &input, Method method, int level, std::vector<std::vector<Byte>> &packets,
                   uint32_t dict_size = 0) -> Folder {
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
            payload = encode_lzma(input, level, coder.props, dict_size);
            break;
        case Method::Lzma2:
            payload = encode_lzma2(input, level, coder.props, dict_size);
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
        // A 7z BCJ2 folder has one fixed shape (7zDec.c CheckSupportedFolder):        // three main-method coders feed BCJ2's MAIN/CALL/JUMP inputs, BCJ2 is the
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
    case Method::Aes:
        // AES is attached after encoding (encrypt_stream), never chosen as a codec.
        break;
    }
    return folder;
}

/// @brief LZMA2 dictionary props byte: smallest index whose representable dictionary
///        covers `dict_size` (mirrors SDK Lzma2Enc_WriteProperties, which the folder
///        header carries; the decoder expands it via LZMA2_DIC_SIZE_FROM_PROP).
auto lzma2_dict_byte(uint32_t dict_size) -> Byte {
    for (unsigned i = 0; i < 40; ++i) {
        const uint32_t representable = (2U | (i & 1U)) << ((i / 2U) + 11U);
        if (dict_size <= representable) {
            return static_cast<Byte>(i);
        }
    }
    return 40;  // decoder maps 40 to 0xFFFFFFFF
}

/// @brief Default dictionary the SDK picks for a level (LzmaEncProps_Normalize).
auto level_dict_size(int level) -> uint32_t {
    CLzmaEncProps props;
    LzmaEncProps_Init(&props);
    props.level = std::clamp(level, 0, 9);
    LzmaEncProps_Normalize(&props);
    return props.dictSize;
}

/// @brief LZMA1-encode one dictionary-aligned slice and wrap it as a self-contained
///        LZMA2 chunk (control 0xE0: dict reset + new props + state reset).
///
/// Mirrors the SDK's Lzma2Enc chunk emitter (Lzma2Enc.c): an LZMA chunk carries at
/// most 2 MiB unpacked and 64 KiB packed, and a slice that compresses poorly falls
/// back to uncompressed chunks (0x01 with dict reset first, then 0x02). Because every
/// chunk is independent, the encoder here is a fresh LzmaEnc per slice -- the parallel
/// unit of the second pipeline level (01 §3.1, single-large-file chunking).
auto encode_lzma2_chunk(const std::vector<Byte> &slice, int level, uint32_t dict_size) -> std::vector<Byte> {
    std::vector<Byte> props;
    const std::vector<Byte> stream = encode_lzma(slice, level, props, dict_size);
    if (stream.empty() || props.empty()) {
        return {};
    }
    const uint64_t unpack = slice.size();
    const uint64_t packed = stream.size();
    std::vector<Byte> out;
    if (packed + 2 < unpack && packed <= 0x10000ULL) {
        out.reserve(6 + stream.size());
        out.push_back(static_cast<Byte>(0xE0U | ((unpack - 1) >> 16)));
        out.push_back(static_cast<Byte>(((unpack - 1) >> 8) & 0xFFU));
        out.push_back(static_cast<Byte>((unpack - 1) & 0xFFU));
        out.push_back(static_cast<Byte>(((packed - 1) >> 8) & 0xFFU));
        out.push_back(static_cast<Byte>((packed - 1) & 0xFFU));
        out.push_back(props[0]);  // LZMA2 chunk props: the LZMA1 lc/lp/pb byte
        out.insert(out.end(), stream.begin(), stream.end());
        return out;
    }
    // Incompressible slice: uncompressed chunks of at most 64 KiB each.
    constexpr std::size_t k_copy_chunk = 0x10000;
    out.reserve(unpack + (3 * ((unpack / k_copy_chunk) + 1)));
    std::size_t offset = 0;
    while (offset < slice.size()) {
        const std::size_t take = std::min(k_copy_chunk, slice.size() - offset);
        out.push_back(offset == 0 ? Byte{0x01} : Byte{0x02});
        out.push_back(static_cast<Byte>(((take - 1) >> 8) & 0xFFU));
        out.push_back(static_cast<Byte>((take - 1) & 0xFFU));
        out.insert(out.end(), slice.begin() + static_cast<std::ptrdiff_t>(offset),
                   slice.begin() + static_cast<std::ptrdiff_t>(offset + take));
        offset += take;
    }
    return out;
}

/// @brief 7z AES coder properties: flag byte, size byte, then the IV (no salt).
///
/// Layout per 7zAes.cpp `CKeyInfo::WriteCoderProperties`: bits 0-5 hold the cycle
/// power, bit 6 marks an IV, bit 7 marks a salt; the second byte carries `size - 1`
/// nibbles. 7-Zip's encoder writes no salt for content encryption, and the reader
/// derives `ivSize = ((b0 >> 6) & 1) + (b1 & 0x0F)`.
auto aes_coder_props(const std::vector<Byte> &iv) -> std::vector<Byte> {
    std::vector<Byte> props;
    props.reserve(2 + iv.size());
    props.push_back(static_cast<Byte>((AURORA_K_7Z_AES_CYCLES & 0x3FU) | 0x40U));
    props.push_back(static_cast<Byte>(iv.size() - 1));
    props.insert(props.end(), iv.begin(), iv.end());
    return props;
}

/// @brief One encrypted pack stream and the IV its coder properties must carry.
struct EncryptedStream {
    std::vector<Byte> bytes;
    std::vector<Byte> iv;
};

/// @brief AES-256-CBC encrypt one pack stream, zero padded to the AES block.
///
/// 7z stores the *unpadded* length as the AES coder's unpack size, so decoders truncate
/// after decrypting; the padding bytes themselves never reach the user.
auto encrypt_stream(const az::crypto::SessionKey &key, const std::vector<Byte> &plain)
    -> az::Result<EncryptedStream> {
    EncryptedStream out;
    out.iv.assign(16, 0);
    if (auto random = az::crypto::fill_random(out.iv.data(), out.iv.size()); !random) {
        return az::Result<EncryptedStream>::failure(random.error());
    }
    std::vector<Byte> padded = plain;
    padded.resize(((plain.size() + 15U) / 16U) * 16U, 0);
    az::crypto::AesCbc cbc;
    const std::span<const std::byte> iv_bytes(reinterpret_cast<const std::byte *>(out.iv.data()), out.iv.size());
    if (auto init = cbc.init(key.bytes(), iv_bytes, false); !init) {
        return az::Result<EncryptedStream>::failure(
            make_error(AzErrorCode::FormatUnsupported, "7z AES: cannot initialise the cipher"));
    }
    cbc.process(padded.data(), padded.size());
    out.bytes = std::move(padded);
    return az::Result<EncryptedStream>::success(std::move(out));
}

void serialize_folder(const Folder &folder, std::vector<Byte> &out) {
    write_number(out, folder.coders.size());
    for (const Coder &coder : folder.coders) {
        const auto id = method_bytes(coder.method);
        Byte flags = static_cast<Byte>(id.size() & 0x0FU);
        if (coder.num_in != 1 || coder.num_out != 1) {
            flags |= 0x10;
        }
        if (!coder.props.empty()) {
            flags |= 0x20;
        }
        out.push_back(flags);
        out.insert(out.end(), id.begin(), id.end());
        if ((flags & 0x10) != 0) {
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
/// @param write_pack_crcs false for encrypted archives: the stored bytes are ciphertext,
///        so a pack CRC would describe the wrong stream and 7-Zip's encoder omits it too.
auto build_header(const std::vector<Folder> &folders, const std::vector<FileRecord> &files,
                  bool write_pack_crcs) -> std::vector<Byte> {
    std::vector<Byte> header;
    header.push_back(AURORA_K_NID_HEADER);
    // No folder means no MainStreamsInfo at all. Emitting the section with zero folders
    // makes libarchive report the archive as malformed ("numFolders == 0"); 7-Zip's own
    // empty archives omit the section and keep only FilesInfo with numFiles = 0.
    if (!folders.empty()) {
        header.push_back(AURORA_K_NID_MAIN_STREAMS_INFO);
        header.push_back(AURORA_K_NID_PACK_INFO);
        // PackPos is relative to the byte after the signature header, where the packed
        // streams start. The SDK checks PackPos + sum(sizes) <= StartHeader.NextHeaderOffset.
        write_number(header, 0);
        size_t packet_count = 0;
        for (const Folder &folder : folders) {
            packet_count += folder.pack_sizes.size();
        }
        write_number(header, packet_count);
        header.push_back(AURORA_K_NID_SIZE);
        for (const Folder &folder : folders) {
            for (uint64_t size : folder.pack_sizes) {
                write_number(header, size);
            }
        }
        if (write_pack_crcs) {
            header.push_back(AURORA_K_NID_CRC);
            header.push_back(1);  // all CRCs defined
            for (const Folder &folder : folders) {
                for (uint32_t crc : folder.pack_crcs) {
                    write_u32(header, crc);
                }
            }
        }
        header.push_back(AURORA_K_NID_END);

        header.push_back(AURORA_K_NID_UNPACK_INFO);
        header.push_back(AURORA_K_NID_FOLDER);
        write_number(header, folders.size());
        header.push_back(0);  // external = 0, folders are stored inline
        for (const Folder &folder : folders) {
            serialize_folder(folder, header);
        }
        header.push_back(AURORA_K_NID_CODERS_UNPACK_SIZE);
        for (const Folder &folder : folders) {
            for (uint64_t size : folder.unpack_sizes) {
                write_number(header, size);
            }
        }
        // No folder-level CRC: every substream carries its own CRC below, which is
        // what the SDK reader expects when FolderCRCs is absent.
        header.push_back(AURORA_K_NID_END);

        header.push_back(AURORA_K_NID_SUB_STREAMS_INFO);
        header.push_back(AURORA_K_NID_NUM_UNPACK_STREAM);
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
            header.push_back(AURORA_K_NID_SIZE);
            for (const Folder &folder : folders) {
                for (size_t i = 0; i + 1 < folder.files.size(); ++i) {
                    write_number(header, files[folder.files[i]].size);
                }
            }
        }
        header.push_back(AURORA_K_NID_CRC);
        header.push_back(1);
        for (const FileRecord &file : files) {
            if (!file.empty_stream) {
                write_u32(header, file.crc);
            }
        }
        header.push_back(AURORA_K_NID_END);
        header.push_back(AURORA_K_NID_END);  // end of MainStreamsInfo
    }

    header.push_back(AURORA_K_NID_FILES_INFO);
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
        header.push_back(AURORA_K_NID_EMPTY_STREAM);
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
        header.push_back(AURORA_K_NID_EMPTY_FILE);
        write_number(header, bits.size());
        header.insert(header.end(), bits.begin(), bits.end());
    }

    std::vector<Byte> names;
    for (const FileRecord &file : files) {
        const auto encoded = utf8_to_utf16(file.path);
        names.insert(names.end(), encoded.begin(), encoded.end());
    }
    header.push_back(AURORA_K_NID_NAME);
    write_number(header, names.size() + 1);
    header.push_back(0);  // external = 0
    header.insert(header.end(), names.begin(), names.end());

    if (!files.empty()) {
        header.push_back(AURORA_K_NID_M_TIME);
        write_number(header, 2 + (files.size() * 8));
        header.push_back(1);  // all defined
        header.push_back(0);  // external = 0
        for (const FileRecord &file : files) {
            write_u64(header, file.mtime);
        }
        header.push_back(AURORA_K_NID_WIN_ATTRIBUTES);
        write_number(header, 2 + (files.size() * 4));
        header.push_back(1);
        header.push_back(0);
        for (const FileRecord &file : files) {
            write_u32(header, file.attributes);
        }
    }
    header.push_back(AURORA_K_NID_END);  // end of FilesInfo
    header.push_back(AURORA_K_NID_END);  // end of Header
    return header;
}

/// @brief Encoded header split into its StreamsInfo description and the pack bytes it points at.
struct EncodedHeader {
    std::vector<Byte> streams;
    std::vector<Byte> pack;
};

/// @brief Wrap a plain header into `kEncodedHeader`: LZMA1 compression, then AES-256.
///
/// This is 7-Zip's `-mhe=on` shape: the encoded header is a one-folder StreamsInfo whose
/// pack stream is AES over the LZMA1 stream of the real header. Names are gone from the
/// clear until the password decrypts this stream; the cycle power and IV travel in the
/// AES coder properties.
/// @param key Derived 7z AES key.
/// @param plain_header Header bytes from `build_header`.
/// @param pack_pos Offset of the encoded header's pack stream (relative to +32).
/// @param level Compression level for the header's LZMA1 stream.
/// @return StreamsInfo + pack bytes, or an error when compression fails.
auto build_encoded_header(const az::crypto::SessionKey &key, const std::vector<Byte> &plain_header,
                          uint64_t pack_pos, int level) -> az::Result<EncodedHeader> {
    std::vector<Byte> lzma_props;
    const std::vector<Byte> compressed = encode_lzma(plain_header, level, lzma_props);
    if (compressed.empty()) {
        return az::Result<EncodedHeader>::failure(
            make_error(AzErrorCode::FormatUnsupported, "7z header compression failed"));
    }
    auto encrypted = encrypt_stream(key, compressed);
    if (!encrypted) {
        return az::Result<EncodedHeader>::failure(encrypted.error());
    }

    Folder folder;
    Coder aes;
    aes.method = Method::Aes;
    aes.props = aes_coder_props(encrypted.value().iv);
    Coder lzma;
    lzma.method = Method::Lzma1;
    lzma.props = lzma_props;
    folder.coders.push_back(std::move(aes));
    folder.coders.push_back(std::move(lzma));
    // Coders are declared output-last: AES input 0 takes the pack stream, LZMA input 1
    // consumes AES output 0. Unpack sizes follow the same order (compressed, plain).
    folder.bonds = {{1, 0}};
    folder.unpack_sizes = {compressed.size(), plain_header.size()};
    folder.pack_sizes = {encrypted.value().bytes.size()};

    std::vector<Byte> out;
    out.push_back(AURORA_K_NID_ENCODED_HEADER);
    out.push_back(AURORA_K_NID_PACK_INFO);
    write_number(out, pack_pos);
    write_number(out, 1);  // one pack stream
    out.push_back(AURORA_K_NID_SIZE);
    write_number(out, folder.pack_sizes[0]);
    out.push_back(AURORA_K_NID_END);

    out.push_back(AURORA_K_NID_UNPACK_INFO);
    out.push_back(AURORA_K_NID_FOLDER);
    write_number(out, 1);
    out.push_back(0);  // folders stored inline
    serialize_folder(folder, out);
    out.push_back(AURORA_K_NID_CODERS_UNPACK_SIZE);
    write_number(out, folder.unpack_sizes[0]);
    write_number(out, folder.unpack_sizes[1]);
    out.push_back(AURORA_K_NID_END);

    out.push_back(AURORA_K_NID_SUB_STREAMS_INFO);
    out.push_back(AURORA_K_NID_NUM_UNPACK_STREAM);
    write_number(out, 1);
    out.push_back(AURORA_K_NID_END);
    out.push_back(AURORA_K_NID_END);
    EncodedHeader encoded;
    encoded.streams = std::move(out);
    encoded.pack = std::move(encrypted.value().bytes);
    return az::Result<EncodedHeader>::success(std::move(encoded));
}

class SevenZipWriter final : public IArchiveWriter {
  public:
    SevenZipWriter(const SevenZipWriter &) = delete;
    auto operator=(const SevenZipWriter &) -> SevenZipWriter & = delete;
    SevenZipWriter(SevenZipWriter &&) = delete;
    auto operator=(SevenZipWriter &&) -> SevenZipWriter & = delete;

    SevenZipWriter(std::string path, CreateOptions options)
        : path_(std::move(path)), options_(std::move(options)), pool_(options_.threads) {
        file_ = io::fopen_utf8(path_, "wb");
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
        auto safe = az::fs::sanitize_path({}, info.path);
        if (!safe) {
            return Result<void>::failure(safe.error());
        }
        FileRecord record;
        record.path = std::move(safe.value().name);
        record.kind = info.kind;
        record.attributes = info.win_attributes != 0
                                ? info.win_attributes
                                : (info.kind == EntryKind::Directory ? 0x10U : 0x20U);
        // EntryInfo.mtime is Unix seconds; 7z stores FILETIME ticks since 1601.
        const uint64_t unix_seconds = options_.store_mtime ? info.mtime : 0;
        record.mtime = (unix_seconds * 10000000ULL) + AURORA_K_EPOCH_SHIFT_TICKS;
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
            if (worth_chunking(payload)) {
                return submit_chunked(file_index, std::move(payload));
            }
            return submit_block({file_index}, std::move(payload));
        }
        block_.push_back({.file=file_index, .bytes=std::move(payload)});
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
        auto collected = collect_blocks();
        if (!collected) {
            return Result<void>::failure(collected.error());
        }

        // Encryption runs after compression: each pack stream is already a finished
        // byte sequence, so AES is appended as a final coder and only the stored bytes
        // change. The same key serves every folder and the header (T2.1).
        std::optional<az::crypto::SessionKey> key;
        if (options_.password != nullptr) {
            auto derived = az::crypto::sevenz_kdf_sha256(options_.password->bytes(), {},
                                                        AURORA_K_7Z_AES_CYCLES);
            if (!derived) {
                return Result<void>::failure(derived.error());
            }
            key.emplace(std::move(derived.value()));
            auto encrypted = encrypt_folders(key.value());
            if (!encrypted) {
                return Result<void>::failure(encrypted.error());
            }
        }

        // Packets were accumulated in encode order; flatten them so PackInfo offsets
        // stay deterministic and match the per-folder sizes written in the header.
        std::vector<Byte> packets;
        for (const auto &packet : packets_) {
            packets.insert(packets.end(), packet.begin(), packet.end());
        }
        std::vector<Byte> header = build_header(folders_, files_, !key.has_value());
        std::vector<Byte> header_pack;
        if (key.has_value() && options_.encrypt_header) {
            // The encoded header's pack stream must sit after the main pack streams, and
            // PackPos counts bytes from there, not the packet count.
            auto encoded = build_encoded_header(key.value(), header, packets.size(), options_.level);
            if (!encoded) {
                return Result<void>::failure(encoded.error());
            }
            header_pack = std::move(encoded.value().pack);
            header = std::move(encoded.value().streams);
        }

        std::vector<Byte> start;
        start.reserve(20);
        write_u64(start, packets.size() + header_pack.size());  // header offset relative to the 32-byte signature
        write_u64(start, header.size());
        write_u32(start, az::codec::crc32(header.data(), header.size()));
        std::vector<Byte> signature;
        const Byte magic[6] = {'7', 'z', 0xBC, 0xAF, 0x27, 0x1C};
        signature.insert(signature.end(), magic, std::next(magic, 6));
        signature.push_back(0);  // major
        signature.push_back(4);  // minor
        write_u32(signature, az::codec::crc32(start.data(), start.size()));
        signature.insert(signature.end(), start.begin(), start.end());

        const bool wrote_signature = std::fwrite(signature.data(), 1, signature.size(), file_) == signature.size();
        const bool wrote_packets = packets.empty() || std::fwrite(packets.data(), 1, packets.size(), file_) == packets.size();
        const bool wrote_header_pack =
            header_pack.empty() || std::fwrite(header_pack.data(), 1, header_pack.size(), file_) == header_pack.size();
        const bool wrote_header = std::fwrite(header.data(), 1, header.size(), file_) == header.size();
        if (std::fflush(file_) != 0 || !wrote_signature || !wrote_packets || !wrote_header_pack || !wrote_header) {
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
        std::array<uint8_t, 1U << 16> buffer{};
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

    /// @brief Single-large-file chunking trigger: LZMA2, more than one worker, and
    ///        enough payload that several 2 MiB slices amortise the fan-out (01 §3.1
    ///        second parallelism level). Solid blocks stay whole: their LZMA2 stream
    ///        must keep cross-entry match context.
    [[nodiscard]] bool worth_chunking(const std::vector<Byte> &payload) const {
        return next_method(options_.codec, options_.level) == Method::Lzma2 && pool_.thread_count() > 1 &&
               payload.size() >= static_cast<std::size_t>(AURORA_K_CHUNK_SIZE) * 4U;
    }

    /// @brief Effective per-slice dictionary: min(configured-or-level default, chunk).
    [[nodiscard]] uint32_t chunk_dict() const {
        const uint32_t base =
            options_.dict_size != 0 ? static_cast<uint32_t>(options_.dict_size) : level_dict_size(options_.level);
        return std::min<uint32_t>(base, AURORA_K_CHUNK_SIZE);
    }

    /// @brief Queue one solid/non-solid block for parallel encoding.
    ///
    /// Blocks are submitted in folder order; finish() collects results by that order,
    /// so packet layout stays deterministic. Backpressure: submit() blocks while the
    /// uncollected window (threads × 2) is full.
    auto submit_block(std::vector<size_t> indices, std::vector<Byte> bytes) -> Result<void> {
        const Method method = next_method(options_.codec, options_.level);
        auto job = [bytes = std::move(bytes), method, level = options_.level,
                    dict = static_cast<uint32_t>(options_.dict_size)]() -> Result<EncodedBlock> {
            EncodedBlock out;
            out.folder = encode_folder(bytes, method, level, out.packets, dict);
            if (out.folder.unpack_sizes.empty()) {
                return Result<EncodedBlock>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                                "7z codec failed",
                                                                "choose copy, lzma, lzma2, ppmd or bcj2"));
            }
            return Result<EncodedBlock>::success(std::move(out));
        };
        PendingBlock pending;
        pending.indices = std::move(indices);
        pending.job_id = pool_.submit(std::move(job));
        pending_.push_back(std::move(pending));
        return Result<void>::success();
    }

    /// @brief Slice one large file into self-contained LZMA2 chunks (parallel jobs).
    ///
    /// Slices are submitted in order and, once the window fills, the oldest slice is
    /// taken eagerly so a huge file never parks more than `window` encoded slices in
    /// the pool (backpressure, 01 §3.1).
    auto submit_chunked(size_t file_index, std::vector<Byte> bytes) -> Result<void> {
        const uint32_t dict = chunk_dict();
        PendingBlock pending;
        pending.indices = {file_index};
        pending.chunked = true;
        pending.unpack_total = bytes.size();
        for (std::size_t offset = 0; offset < bytes.size(); offset += AURORA_K_CHUNK_SIZE) {
            const std::size_t take = std::min<std::size_t>(AURORA_K_CHUNK_SIZE, bytes.size() - offset);
            std::vector<Byte> slice(bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                                    bytes.begin() + static_cast<std::ptrdiff_t>(offset + take));
            auto job = [slice = std::move(slice), level = options_.level, dict]() -> Result<EncodedBlock> {
                EncodedBlock out;
                out.packets.push_back(encode_lzma2_chunk(slice, level, dict));
                if (out.packets.back().empty()) {
                    return Result<EncodedBlock>::failure(
                        make_error(AzErrorCode::FormatUnsupported, "7z LZMA2 chunk encode failed"));
                }
                Coder coder;
                coder.method = Method::Lzma2;
                coder.props = {lzma2_dict_byte(dict)};
                out.folder.coders.push_back(std::move(coder));
                return Result<EncodedBlock>::success(std::move(out));
            };
            if (pending.chunk_ids.size() - pending.collected.size() >= pool_.window()) {
                auto chunk = pool_.take(pending.chunk_ids[pending.collected.size()]);
                if (!chunk) {
                    return Result<void>::failure(chunk.error());
                }
                pending.collected.push_back(std::move(chunk.value()));
            }
            pending.chunk_ids.push_back(pool_.submit(std::move(job)));
        }
        pending_.push_back(std::move(pending));
        return Result<void>::success();
    }

    /// @brief Collect submitted blocks in folder order; materialises folders/packets.
    auto collect_blocks() -> Result<void> {
        for (PendingBlock &pending : pending_) {
            if (pending.chunked) {
                Folder folder;
                folder.files = pending.indices;
                Coder coder;
                coder.method = Method::Lzma2;
                coder.props = {lzma2_dict_byte(chunk_dict())};
                folder.coders.push_back(std::move(coder));
                folder.unpack_sizes.push_back(pending.unpack_total);
                std::vector<Byte> stream;
                for (std::size_t i = 0; i < pending.chunk_ids.size(); ++i) {
                    std::optional<EncodedBlock> chunk;
                    if (i < pending.collected.size()) {
                        chunk = std::move(pending.collected[i]);
                    } else {
                        auto taken = pool_.take(pending.chunk_ids[i]);
                        if (!taken) {
                            return Result<void>::failure(taken.error());
                        }
                        chunk = std::move(taken.value());
                    }
                    const std::vector<Byte> &pieces = chunk->packets[0];
                    stream.insert(stream.end(), pieces.begin(), pieces.end());
                }
                stream.push_back(0x00);  // LZMA2 end-of-data marker; the SDK decoder
                                         // waits for it even with exact sizes known
                folder.pack_sizes.push_back(stream.size());
                folder.pack_crcs.push_back(az::codec::crc32(stream.data(), stream.size()));
                packets_.push_back(std::move(stream));
                folders_.push_back(std::move(folder));
                continue;
            }
            auto block = pool_.take(pending.job_id);
            if (!block) {
                return Result<void>::failure(block.error());
            }
            if (block.value().folder.unpack_sizes.empty()) {
                return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                        "7z codec failed: " + options_.codec,
                                                        "choose copy, lzma, lzma2, ppmd or bcj2"));
            }
            block.value().folder.files = pending.indices;
            for (auto &packet : block.value().packets) {
                packets_.push_back(std::move(packet));
            }
            folders_.push_back(std::move(block.value().folder));
        }
        pending_.clear();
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
        return submit_block(std::move(indices), std::move(joined));
    }

    /// @brief Encrypt every folder's single pack stream and prepend the AES coder.
    ///
    /// Folder shape after this call is 7-Zip's non-BCJ2 encrypted form: two coders
    /// [AES, main], one bond `{1, 0}` (main input consumes AES output), unpack sizes
    /// `[compressed, plain]`, one pack stream and no pack CRC. Multi-stream folders
    /// (BCJ2) would need one AES coder per pack stream, which this writer refuses
    /// rather than emitting a graph it cannot verify.
    auto encrypt_folders(const az::crypto::SessionKey &key) -> Result<void> {
        if (folders_.size() != packets_.size()) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatUnsupported, "7z encryption does not support multi-stream folders",
                           "choose a single-stream codec (bcj2 folders stay unencryptable)"));
        }
        for (std::size_t i = 0; i < folders_.size(); ++i) {
            Folder &folder = folders_[i];
            if (folder.coders.size() != 1 || folder.pack_sizes.size() != 1) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatUnsupported, "7z encryption: unexpected folder shape"));
            }
            const std::size_t plain_size = packets_[i].size();
            auto encrypted = encrypt_stream(key, packets_[i]);
            if (!encrypted) {
                return Result<void>::failure(encrypted.error());
            }
            Coder aes;
            aes.method = Method::Aes;
            aes.props = aes_coder_props(encrypted.value().iv);
            folder.coders.insert(folder.coders.begin(), std::move(aes));
            folder.bonds = {{1, 0}};
            folder.unpack_sizes.insert(folder.unpack_sizes.begin(), plain_size);
            packets_[i] = std::move(encrypted.value().bytes);
            folder.pack_sizes = {packets_[i].size()};
            folder.pack_crcs.clear();
        }
        return Result<void>::success();
    }

    /// @brief One pipeline job result: folder metadata plus its packed streams.
    struct EncodedBlock {
        Folder folder;
        std::vector<std::vector<Byte>> packets;
    };

    /// @brief A submitted block, awaiting collection in finish().
    struct PendingBlock {
        std::vector<size_t> indices;
        bool chunked = false;
        uint64_t job_id = 0;                 ///< non-chunked path: the block job
        std::vector<uint64_t> chunk_ids;     ///< chunked path: slice jobs in slice order
        std::vector<EncodedBlock> collected; ///< chunked: slices already taken in order
        uint64_t unpack_total = 0;           ///< chunked: folder unpack size (whole file)
    };

    /// @brief LZMA2 chunk cap from the format: unpacked size is 5 control bits + 16
    ///        bits, so 2 MiB per chunk (Lzma2Dec.c header grammar).
    static constexpr uint32_t AURORA_K_CHUNK_SIZE = 1U << 21;

    std::string path_;
    CreateOptions options_;
    std::FILE *file_ = nullptr;
    bool finished_ = false;
    std::vector<FileRecord> files_;
    std::vector<BlockItem> block_;
    std::vector<Folder> folders_;
    std::vector<std::vector<Byte>> packets_;
    pipeline::JobPipeline<EncodedBlock> pool_;
    std::vector<PendingBlock> pending_;
};

auto create_writer(const std::string &path, const CreateOptions &options) -> Result<std::unique_ptr<IArchiveWriter>> {
    if (options.level < 0 || options.level > 9) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::JobspecInvalid, "compression level out of range", "use 0-9"));
    }
    if (options.dict_size != 0 &&
        (options.dict_size < std::size_t{64} * 1024U || options.dict_size > std::size_t{1024} * 1024U * 1024U)) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(make_error(
            AzErrorCode::JobspecInvalid, "7z dictionary size out of range", "use 0 (container default) or 64 KiB..1 GiB"));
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
    if (options.password != nullptr) {
        if (options.password->empty()) {
            return Result<std::unique_ptr<IArchiveWriter>>::failure(
                make_error(AzErrorCode::CliOptionInvalid, "7z encryption needs a non-empty password"));
        }
        if (codec == "bcj2") {
            // 7-Zip encrypts BCJ2 folders with one AES coder per pack stream, a graph
            // this writer does not emit (it would be unverifiable without 7-Zip).
            return Result<std::unique_ptr<IArchiveWriter>>::failure(make_error(
                AzErrorCode::FormatUnsupported, "7z encryption does not support the bcj2 codec",
                "choose copy, lzma, lzma2 or ppmd"));
        }
    } else if (options.encrypt_header) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::CliOptionInvalid, "7z header encryption needs a password"));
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
