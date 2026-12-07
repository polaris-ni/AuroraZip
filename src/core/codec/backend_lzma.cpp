/// @file src/core/codec/backend_lzma.cpp
/// @brief LZMA1 backend over the 7z SDK public-domain C core (TASK.md T1.3, first step).
///
/// Framing follows the SDK's documented .lzma (FORMAT_ALONE) layout:
///   [5-byte props][8-byte uncompressed size LE][range-coded stream]
/// The first 5 bytes are exactly what LzmaDec_Allocate consumes, so the backend stays
/// self-describing: `create_decoder()` needs no out-of-band dictionary or lc/lp/pb
/// arguments the way raw LZMA2 streams would (those belong to the 7z container, where
/// the header carries them). liblzma (Python's lzma module) speaks the same framing,
/// which is what makes the golden cross-decode fixture meaningful.
///
/// Upstream sources are compiled from cmake/AddThirdParty.cmake with Z7_ST=1, so no
/// MT/threading code exists in the link. Container semantics (7z solid blocks, BCJ2,
/// headers, volumes) remain product code on top of this codec seam (AZ-DES-03).

#include <cstring>
#include <memory>
#include <vector>

#include "az/codec/codec.h"

#if defined(AZ_HAVE_LZMA)

#include <Alloc.h>
#include <LzmaDec.h>
#include <LzmaEnc.h>

namespace az::codec {
namespace {

constexpr std::size_t kLzmaHeaderSize = 13;   // props(5) + size(8)
constexpr std::size_t kOutChunk = 65536u;
constexpr uint64_t kSizeUnknown = ~0ull;

/// @brief Translate an SDK SRes into a structured engine error.
auto sdk_error(SRes res) -> Error {
    switch (res) {
    case SZ_ERROR_DATA:
        return make_error(AzErrorCode::FormatCorrupt, "lzma: damaged range-coded stream");
    case SZ_ERROR_MEM:
        return make_error(AzErrorCode::OutOfMemory, "lzma: allocation failed",
                          "lower -z or --dict, or close other processes");
    case SZ_ERROR_UNSUPPORTED:
        return make_error(AzErrorCode::FormatUnsupported, "lzma: unsupported properties byte");
    case SZ_ERROR_INPUT_EOF:
        return make_error(AzErrorCode::FormatCorruptPartial, "lzma: truncated stream",
                          "the container may be damaged; try the repair tool (FR-TOOL-04)");
    case SZ_ERROR_OUTPUT_EOF:
        return make_error(AzErrorCode::OutOfMemory, "lzma: output buffer overflow");
    default:
        return make_error(AzErrorCode::FormatCorrupt, "lzma: decoder error " + std::to_string(static_cast<int>(res)));
    }
}

// ------------------------------------------------------------------- encode

/// @brief Buffers plaintext, then emits a .lzma framing in finish().
///
/// Single-shot encode on purpose: the 7z pipeline will drive chunked parallel
/// compression through LZMA2 with explicit block boundaries (01 §3.1, T1.8); this
/// backend serves single-stream .lzma payloads, which are by nature one file.
class LzmaEncoder final : public Encoder {
  public:
    explicit LzmaEncoder(int level) : level_(level) {}

    auto push(const uint8_t *data, std::size_t length, std::vector<uint8_t> & /*out*/) -> Result<void> override {
        plain_.insert(plain_.end(), data, data + length);
        return Result<void>::success();
    }

    auto finish(std::vector<uint8_t> &out) -> Result<void> override {
        CLzmaEncHandle enc = LzmaEnc_Create(&g_Alloc);
        if (enc == nullptr) {
            return Result<void>::failure(make_error(AzErrorCode::OutOfMemory, "lzma: encoder create failed"));
        }
        CLzmaEncProps props;
        LzmaEncProps_Init(&props);
        props.level = level_;
        props.numThreads = 1;
        SRes res = LzmaEnc_SetProps(enc, &props);

        std::vector<uint8_t> props5(LZMA_PROPS_SIZE);
        SizeT props_size = LZMA_PROPS_SIZE;
        if (res == SZ_OK) {
            res = LzmaEnc_WriteProperties(enc, props5.data(), &props_size);
        }
        // Worst-case range-coder expansion is roughly 1.5x plus slack; the SDK docs
        // use srcLen + srcLen/2 + 4096 as the safe capacity.
        const std::size_t capacity = plain_.size() + plain_.size() / 2 + 4096;
        std::vector<uint8_t> stream(capacity);
        SizeT stream_len = capacity;
        if (res == SZ_OK) {
            // Size is written in the header, so no end-of-payload mark is needed.
            res = LzmaEnc_MemEncode(enc, stream.data(), &stream_len, plain_.data(), plain_.size(),
                                    0 /*writeEndMark*/, nullptr, &g_Alloc, &g_BigAlloc);
        }
        LzmaEnc_Destroy(enc, &g_Alloc, &g_BigAlloc);
        if (res != SZ_OK) {
            return Result<void>::failure(sdk_error(res));
        }
        out.insert(out.end(), props5.begin(), props5.begin() + static_cast<std::ptrdiff_t>(props_size));
        const uint64_t total = plain_.size();
        for (int i = 0; i < 8; ++i) {
            out.push_back(static_cast<uint8_t>((total >> (8 * i)) & 0xFF));
        }
        out.insert(out.end(), stream.begin(), stream.begin() + static_cast<std::ptrdiff_t>(stream_len));
        return Result<void>::success();
    }

  private:
    int level_;
    std::vector<uint8_t> plain_;
};

// ------------------------------------------------------------------- decode

/// @brief Streaming decoder over a .lzma framed stream.
class LzmaDecoder final : public Decoder {
  public:
    LzmaDecoder() { LzmaDec_Construct(&dec_); }
    ~LzmaDecoder() override {
        if (allocated_) {
            LzmaDec_Free(&dec_, &g_Alloc);
        }
    }

    auto push(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out, std::size_t max_output)
        -> Result<void> override {
        if (finished_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "lzma: bytes after stream end"));
        }
        if (!header_ready_) {
            std::size_t take = length;
            if (header_.size() + take > kLzmaHeaderSize) {
                take = kLzmaHeaderSize - header_.size();
            }
            header_.insert(header_.end(), data, data + take);
            data += take;
            length -= take;
            if (header_.size() < kLzmaHeaderSize) {
                return Result<void>::success();  // need more header bytes
            }
            if (auto armed = arm(); !armed) {
                return armed;
            }
        }
        ceiling_ = max_output;  // finish() reuses the same ceiling
        return pump(data, length, out, max_output);
    }

    auto finish(std::vector<uint8_t> &out) -> Result<void> override {
        if (!header_ready_) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt, "lzma: header truncated",
                           "stream is shorter than the 13-byte .lzma header"));
        }
        // First drain whatever the decoder holds in its internal buffers: at chunk
        // boundaries the range coder may have consumed input without emitting the
        // final symbols yet. INPUT_EOF here simply means "genuinely needs more input",
        // which the verdict below turns into truncated/unmarked as appropriate.
        std::vector<uint8_t> scratch(kOutChunk);
        bool marked = finished_;
        for (;;) {
            SizeT dest_len = scratch.size();
            SizeT src_len = 0;
            ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
            const SRes res = LzmaDec_DecodeToBuf(&dec_, scratch.data(), &dest_len, nullptr, &src_len,
                                                 LZMA_FINISH_ANY, &status);
            if (res == SZ_ERROR_INPUT_EOF) {
                break;
            }
            if (res != SZ_OK) {
                return Result<void>::failure(sdk_error(res));
            }
            if (auto capped = append(out, scratch, dest_len, ceiling_); !capped) {
                return capped;
            }
            if (status == LZMA_STATUS_FINISHED_WITH_MARK) {
                marked = true;
            }
            if (dest_len == 0) {
                break;
            }
        }
        if (total_known_) {
            if (produced_ != expected_) {
                return Result<void>::failure(
                    make_error(AzErrorCode::FormatCorruptPartial, "lzma: produced " + std::to_string(produced_) +
                                                                      " bytes, header promised " +
                                                                      std::to_string(expected_),
                               "the stream is truncated; try the repair tool"));
            }
            return Result<void>::success();
        }
        if (!marked) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorruptPartial, "lzma: end-of-stream mark missing"));
        }
        return Result<void>::success();
    }

  private:
    /// @brief Parse the accumulated 13-byte header and allocate decoder state.
    auto arm() -> Result<void> {
        SRes res = LzmaDec_Allocate(&dec_, header_.data(), static_cast<unsigned>(LZMA_PROPS_SIZE), &g_Alloc);
        if (res != SZ_OK) {
            return Result<void>::failure(sdk_error(res));
        }
        allocated_ = true;
        LzmaDec_Init(&dec_);
        uint64_t size = 0;
        for (int i = 0; i < 8; ++i) {
            size |= static_cast<uint64_t>(header_[kSizeOffset + i]) << (8 * i);
        }
        total_known_ = (size != kSizeUnknown);
        expected_ = size;
        header_ready_ = true;
        return Result<void>::success();
    }

    /// @brief Feed compressed bytes until the SDK wants more input.
    auto pump(const uint8_t *&data, std::size_t &length, std::vector<uint8_t> &out, std::size_t max_output)
        -> Result<void> {
        std::vector<uint8_t> scratch(kOutChunk);
        while (length != 0) {
            SizeT dest_len = scratch.size();
            SizeT src_len = length;
            ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
            const SRes res =
                LzmaDec_DecodeToBuf(&dec_, scratch.data(), &dest_len, data, &src_len, LZMA_FINISH_ANY, &status);
            const std::size_t consumed = src_len;
            data += consumed;
            length -= consumed;
            if (res == SZ_ERROR_INPUT_EOF) {
                return Result<void>::success();  // same meaning as NEEDS_MORE_INPUT below
            }
            if (res != SZ_OK) {
                return Result<void>::failure(sdk_error(res));
            }
            if (auto capped = append(out, scratch, dest_len, max_output); !capped) {
                return capped;
            }
            if (status == LZMA_STATUS_FINISHED_WITH_MARK) {
                finished_ = true;
                break;
            }
            if (total_known_ && produced_ >= expected_) {
                // A known-size .lzma carries no end mark; the header count is the
                // authoritative completion signal for that framing.
                finished_ = true;
                break;
            }
            if (status == LZMA_STATUS_NEEDS_MORE_INPUT) {
                break;  // more compressed bytes may arrive on the next push
            }
            // NOT_SPECIFIED / MAYBE_FINISHED_WITHOUT_MARK with input still pending:
            // keep the loop going, but never spin on a call that produced nothing.
            if (dest_len == 0 && consumed == 0) {
                break;
            }
        }
        return Result<void>::success();
    }

    /// @brief Append decoded bytes honouring the decompression-bomb ceiling.
    auto append(std::vector<uint8_t> &out, const std::vector<uint8_t> &scratch, SizeT used, std::size_t max_output)
        -> Result<void> {
        produced_ += used;
        if (out.size() + used > max_output || (total_known_ && produced_ > expected_)) {
            return Result<void>::failure(make_error(AzErrorCode::OutOfMemory, "lzma: output ceiling exceeded",
                                                   "rejected as a decompression bomb or a bad size field"));
        }
        out.insert(out.end(), scratch.begin(), scratch.begin() + static_cast<std::ptrdiff_t>(used));
        return Result<void>::success();
    }

    static constexpr int kSizeOffset = 5;

    std::vector<uint8_t> header_;
    CLzmaDec dec_;
    bool allocated_ = false;
    bool header_ready_ = false;
    bool finished_ = false;
    bool total_known_ = false;
    uint64_t expected_ = 0;
    uint64_t produced_ = 0;
    std::size_t ceiling_ = ~0ull;
};

// ----------------------------------------------------------------- backend

class LzmaBackend final : public Backend {
  public:
    LzmaBackend() {
        algorithm = Algorithm::Lzma;
        name = "lzma";
        caps = {true, true, true, 0, 9};
    }
    [[nodiscard]] auto create_encoder(int level) const -> Result<std::unique_ptr<Encoder>> override {
        if (level < 0 || level > 9) {
            return Result<std::unique_ptr<Encoder>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "lzma level out of range 0..9"));
        }
        return Result<std::unique_ptr<Encoder>>::success(std::make_unique<LzmaEncoder>(level));
    }
    [[nodiscard]] auto create_decoder() const -> Result<std::unique_ptr<Decoder>> override {
        return Result<std::unique_ptr<Decoder>>::success(std::make_unique<LzmaDecoder>());
    }
};

}  // namespace

void register_lzma() { Registry::instance().register_backend(std::make_unique<LzmaBackend>()); }

}  // namespace az::codec

#else  // !AZ_HAVE_LZMA

namespace az::codec {
void register_lzma() {}  // SDK not linked in this build; the registry stays honest.
}  // namespace az::codec

#endif  // AZ_HAVE_LZMA
