/// @file src/core/codec/backend_thirdparty.cpp
/// @brief Third-party algorithm backends for the product-owned codec registry.
///
/// Division of labour (codespec/DESIGN.md AZ-DES-03): container semantics stay in
/// az_core, while the heavy single-stream algorithms come from battle-tested
/// libraries (zlib / bzip2 / zstd / lz4) wired in cmake/AddThirdParty.cmake.
/// None of these are aurora headers, so the engine boundary (AGENTS.md rule 1,
/// invariant I-1) still holds -- tools/check_core_layer_boundary.py keeps proving it.
///
/// All backends are streaming (push/finish) so the pipeline never holds a whole
/// file in memory, and every decoder honours the max_output bomb ceiling.

#include "az/codec/codec.h"

#include <cstring>
#include <memory>

#if defined(AZ_HAVE_ZLIB)
#include <zlib.h>
#endif
#if defined(AZ_HAVE_BZIP2)
#include <bzlib.h>
#endif
#if defined(AZ_HAVE_ZSTD)
#include <zstd.h>
#endif
#if defined(AZ_HAVE_LZ4)
#include <lz4frame.h>
#endif

namespace az::codec {
namespace {

constexpr std::size_t kChunk = 65536u;

}  // namespace

#if defined(AZ_HAVE_ZLIB)
// ------------------------------------------------------------------- deflate

namespace {

class ZlibEncoder final : public Encoder {
  public:
    explicit ZlibEncoder(int level) {
        std::memset(&zs_, 0, sizeof(zs_));
        ok_ = (deflateInit2(&zs_, level, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    }
    ~ZlibEncoder() override { deflateEnd(&zs_); }

    auto push(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out) -> Result<void> override {
        return run(data, length, out, Z_NO_FLUSH);
    }
    auto finish(std::vector<uint8_t> &out) -> Result<void> override { return run(nullptr, 0, out, Z_FINISH); }

  private:
    auto run(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out, int flush) -> Result<void> {
        if (!ok_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "deflate encoder init failed"));
        }
        zs_.next_in = const_cast<Bytef *>(data);
        zs_.avail_in = static_cast<uInt>(length);
        std::vector<uint8_t> buf(kChunk);
        while (true) {
            zs_.next_out = buf.data();
            zs_.avail_out = static_cast<uInt>(buf.size());
            const int ret = deflate(&zs_, flush);
            out.insert(out.end(), buf.begin(),
                       buf.begin() + static_cast<std::ptrdiff_t>(buf.size() - zs_.avail_out));
            if (ret == Z_STREAM_END) {
                return Result<void>::success();
            }
            if (ret == Z_OK || ret == Z_BUF_ERROR) {
                const bool need_input = (zs_.avail_in == 0);
                if (flush == Z_NO_FLUSH && need_input) {
                    return Result<void>::success();  // buffered, wait for the next chunk
                }
                if (!need_input && zs_.avail_out == 0) {
                    continue;  // output buffer full, keep draining
                }
                if (need_input && zs_.avail_out > 0) {
                    return (flush == Z_NO_FLUSH) ? Result<void>::success()
                                                 : Result<void>::failure(make_error(AzErrorCode::FormatCorrupt,
                                                                                    "deflate stream stalled"));
                }
                continue;
            }
            if (ret == Z_MEM_ERROR) {
                return Result<void>::failure(make_error(AzErrorCode::OutOfMemory, "deflate out of memory"));
            }
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "deflate rejected the stream"));
        }
    }

    z_stream zs_;
    bool ok_ = false;
};

class ZlibDecoder final : public Decoder {
  public:
    ZlibDecoder() {
        std::memset(&zs_, 0, sizeof(zs_));
        ok_ = (inflateInit2(&zs_, -MAX_WBITS) == Z_OK);
    }
    ~ZlibDecoder() override { inflateEnd(&zs_); }

    auto push(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out, std::size_t max_output)
        -> Result<void> override {
        if (!ok_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "deflate decoder init failed"));
        }
        zs_.next_in = const_cast<Bytef *>(data);
        zs_.avail_in = static_cast<uInt>(length);
        std::vector<uint8_t> buf(kChunk);
        while (true) {
            zs_.next_out = buf.data();
            zs_.avail_out = static_cast<uInt>(buf.size());
            const int ret = inflate(&zs_, Z_NO_FLUSH);
            out.insert(out.end(), buf.begin(),
                       buf.begin() + static_cast<std::ptrdiff_t>(buf.size() - zs_.avail_out));
            if (out.size() > max_output) {
                return Result<void>::failure(make_error(AzErrorCode::OutOfMemory,
                                                        "deflate output exceeded the ceiling",
                                                        "possible decompression bomb"));
            }
            if (ret == Z_STREAM_END) {
                return Result<void>::success();
            }
            if (ret == Z_OK) {
                if (zs_.avail_in == 0 && zs_.avail_out > 0) {
                    return Result<void>::success();  // needs more input
                }
                continue;
            }
            if (ret == Z_MEM_ERROR) {
                return Result<void>::failure(make_error(AzErrorCode::OutOfMemory, "deflate out of memory"));
            }
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "deflate stream corrupt"));
        }
    }

    auto finish(std::vector<uint8_t> & /*out*/) -> Result<void> override { return Result<void>::success(); }

    /// @brief CAB MSZIP history: raw inflate accepts a preset dictionary before input.
    auto set_dictionary(const std::uint8_t *data, std::size_t length) -> Result<void> override {
        if (!ok_ || data == nullptr || length == 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "deflate: dictionary cannot be applied"));
        }
        if (inflateSetDictionary(&zs_, data, static_cast<uInt>(length)) != Z_OK) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "deflate: preset dictionary rejected"));
        }
        return Result<void>::success();
    }

  private:
    z_stream zs_;
    bool ok_ = false;
};

class DeflateBackend final : public Backend {
  public:
    DeflateBackend() {
        algorithm = Algorithm::Deflate;
        name = "deflate";
        caps = {true, true, true, 0, 9};
    }
    [[nodiscard]] auto create_encoder(int level) const -> Result<std::unique_ptr<Encoder>> override {
        if (level < 0 || level > 9) {
            return Result<std::unique_ptr<Encoder>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "deflate level out of range 0..9"));
        }
        return Result<std::unique_ptr<Encoder>>::success(std::make_unique<ZlibEncoder>(level));
    }
    [[nodiscard]] auto create_decoder() const -> Result<std::unique_ptr<Decoder>> override {
        return Result<std::unique_ptr<Decoder>>::success(std::make_unique<ZlibDecoder>());
    }
};

}  // namespace
#endif  // AZ_HAVE_ZLIB

#if defined(AZ_HAVE_BZIP2)
// -------------------------------------------------------------------- bzip2

namespace {

class BzEncoder final : public Encoder {
  public:
    explicit BzEncoder(int level) {
        std::memset(&s_, 0, sizeof(s_));
        ok_ = (BZ2_bzCompressInit(&s_, level, 0, 30) == BZ_OK);
    }
    ~BzEncoder() override { BZ2_bzCompressEnd(&s_); }

    auto push(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out) -> Result<void> override {
        return run(data, length, out, BZ_RUN);
    }
    auto finish(std::vector<uint8_t> &out) -> Result<void> override { return run(nullptr, 0, out, BZ_FINISH); }

  private:
    auto run(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out, int action) -> Result<void> {
        if (!ok_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "bzip2 encoder init failed"));
        }
        s_.next_in = reinterpret_cast<char *>(const_cast<uint8_t *>(data));
        s_.avail_in = static_cast<unsigned>(length);
        std::vector<char> buf(kChunk);
        while (true) {
            s_.next_out = buf.data();
            s_.avail_out = static_cast<unsigned>(buf.size());
            const int rc = BZ2_bzCompress(&s_, action);
            out.insert(out.end(), buf.begin(),
                       buf.begin() + static_cast<std::ptrdiff_t>(buf.size() - s_.avail_out));
            if (rc == BZ_STREAM_END) {
                return Result<void>::success();
            }
            if (rc == BZ_RUN_OK || rc == BZ_OK || rc == BZ_FINISH_OK) {
                if (action == BZ_RUN && s_.avail_in == 0) {
                    return Result<void>::success();  // buffered, wait for more input
                }
                if (s_.avail_in > 0 || s_.avail_out == 0) {
                    continue;  // keep draining
                }
                if (action == BZ_FINISH) {
                    continue;  // finishing needs more output rounds
                }
                return Result<void>::success();
            }
            if (rc == BZ_PARAM_ERROR || rc == BZ_CONFIG_ERROR) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "bzip2 misuse"));
            }
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "bzip2 rejected the stream"));
        }
    }

    bz_stream s_;
    bool ok_ = false;
};

class BzDecoder final : public Decoder {
  public:
    BzDecoder() {
        std::memset(&s_, 0, sizeof(s_));
        ok_ = (BZ2_bzDecompressInit(&s_, 0, 0) == BZ_OK);
    }
    ~BzDecoder() override { BZ2_bzDecompressEnd(&s_); }

    auto push(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out, std::size_t max_output)
        -> Result<void> override {
        if (!ok_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "bzip2 decoder init failed"));
        }
        s_.next_in = reinterpret_cast<char *>(const_cast<uint8_t *>(data));
        s_.avail_in = static_cast<unsigned>(length);
        std::vector<char> buf(kChunk);
        while (true) {
            s_.next_out = buf.data();
            s_.avail_out = static_cast<unsigned>(buf.size());
            const int rc = BZ2_bzDecompress(&s_);
            out.insert(out.end(), buf.begin(),
                       buf.begin() + static_cast<std::ptrdiff_t>(buf.size() - s_.avail_out));
            if (out.size() > max_output) {
                return Result<void>::failure(make_error(AzErrorCode::OutOfMemory,
                                                        "bzip2 output exceeded the ceiling",
                                                        "possible decompression bomb"));
            }
            if (rc == BZ_STREAM_END) {
                return Result<void>::success();
            }
            if (rc != BZ_OK) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "bzip2 stream corrupt"));
            }
            if (s_.avail_in == 0 && s_.avail_out > 0) {
                return Result<void>::success();  // needs more input
            }
        }
    }

    auto finish(std::vector<uint8_t> & /*out*/) -> Result<void> override { return Result<void>::success(); }

  private:
    bz_stream s_;
    bool ok_ = false;
};

class Bzip2Backend final : public Backend {
  public:
    Bzip2Backend() {
        algorithm = Algorithm::BZip2;
        name = "bzip2";
        caps = {true, true, true, 1, 9};
    }
    [[nodiscard]] auto create_encoder(int level) const -> Result<std::unique_ptr<Encoder>> override {
        if (level < 1 || level > 9) {
            return Result<std::unique_ptr<Encoder>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "bzip2 level out of range 1..9"));
        }
        return Result<std::unique_ptr<Encoder>>::success(std::make_unique<BzEncoder>(level));
    }
    [[nodiscard]] auto create_decoder() const -> Result<std::unique_ptr<Decoder>> override {
        return Result<std::unique_ptr<Decoder>>::success(std::make_unique<BzDecoder>());
    }
};

}  // namespace
#endif  // AZ_HAVE_BZIP2

#if defined(AZ_HAVE_ZSTD)
// ---------------------------------------------------------------------- zstd

namespace {

class ZstdEncoder final : public Encoder {
  public:
    explicit ZstdEncoder(int level) {
        cctx_ = ZSTD_createCCtx();
        if (cctx_ != nullptr) {
            ok_ = ZSTD_isError(ZSTD_CCtx_setParameter(cctx_, ZSTD_c_compressionLevel, level)) == 0;
        }
    }
    ~ZstdEncoder() override { ZSTD_freeCCtx(cctx_); }

    auto push(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out) -> Result<void> override {
        return feed(data, length, out, ZSTD_e_continue);
    }
    auto finish(std::vector<uint8_t> &out) -> Result<void> override { return feed(nullptr, 0, out, ZSTD_e_end); }

  private:
    auto feed(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out, ZSTD_EndDirective how)
        -> Result<void> {
        if (!ok_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zstd encoder init failed"));
        }
        ZSTD_inBuffer in{data, length, 0};
        std::vector<uint8_t> buf(kChunk);
        while (true) {
            ZSTD_outBuffer ob{buf.data(), buf.size(), 0};
            const size_t more = ZSTD_compressStream2(cctx_, &ob, &in, how);
            out.insert(out.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(ob.pos));
            if (ZSTD_isError(more)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zstd stream rejected"));
            }
            if (how == ZSTD_e_continue) {
                if (in.pos == in.size) {
                    return Result<void>::success();
                }
                continue;
            }
            if (more == 0 && in.pos == in.size) {
                return Result<void>::success();  // frame flushed
            }
        }
    }

    ZSTD_CCtx *cctx_ = nullptr;
    bool ok_ = false;
};

class ZstdDecoder final : public Decoder {
  public:
    ZstdDecoder() {
        dctx_ = ZSTD_createDCtx();
        ok_ = (dctx_ != nullptr);
    }
    ~ZstdDecoder() override { ZSTD_freeDCtx(dctx_); }

    auto push(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out, std::size_t max_output)
        -> Result<void> override {
        if (!ok_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zstd decoder init failed"));
        }
        ZSTD_inBuffer in{data, length, 0};
        std::vector<uint8_t> buf(kChunk);
        while (in.pos < in.size) {
            ZSTD_outBuffer ob{buf.data(), buf.size(), 0};
            const size_t hint = ZSTD_decompressStream(dctx_, &ob, &in);
            out.insert(out.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(ob.pos));
            if (out.size() > max_output) {
                return Result<void>::failure(make_error(AzErrorCode::OutOfMemory,
                                                        "zstd output exceeded the ceiling",
                                                        "possible decompression bomb"));
            }
            if (ZSTD_isError(hint)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "zstd frame corrupt"));
            }
        }
        return Result<void>::success();
    }

    auto finish(std::vector<uint8_t> & /*out*/) -> Result<void> override { return Result<void>::success(); }

  private:
    ZSTD_DCtx *dctx_ = nullptr;
    bool ok_ = false;
};

class ZstdBackend final : public Backend {
  public:
    ZstdBackend() {
        algorithm = Algorithm::Zstd;
        name = "zstd";
        caps = {true, true, true, 1, 19};
    }
    [[nodiscard]] auto create_encoder(int level) const -> Result<std::unique_ptr<Encoder>> override {
        const int bound = ZSTD_maxCLevel();
        if (level < 1 || level > bound) {
            return Result<std::unique_ptr<Encoder>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "zstd level out of range 1.." + std::to_string(bound)));
        }
        return Result<std::unique_ptr<Encoder>>::success(std::make_unique<ZstdEncoder>(level));
    }
    [[nodiscard]] auto create_decoder() const -> Result<std::unique_ptr<Decoder>> override {
        return Result<std::unique_ptr<Decoder>>::success(std::make_unique<ZstdDecoder>());
    }
};

}  // namespace
#endif  // AZ_HAVE_ZSTD

#if defined(AZ_HAVE_LZ4)
// ----------------------------------------------------------------------- lz4

namespace {

class Lz4Encoder final : public Encoder {
  public:
    explicit Lz4Encoder(int level) {
        std::memset(&prefs_, 0, sizeof(prefs_));
        prefs_.compressionLevel = level;
        ok_ = (LZ4F_createCompressionContext(&cctx_, LZ4F_VERSION) == 0);
    }
    ~Lz4Encoder() override { LZ4F_freeCompressionContext(cctx_); }

    auto push(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out) -> Result<void> override {
        if (!ok_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "lz4 encoder init failed"));
        }
        if (!header_done_) {
            std::vector<uint8_t> hb(64);  // frame header is at most LZ4F_HEADER_SIZE_MAX bytes
            const size_t n = LZ4F_compressBegin(cctx_, hb.data(), hb.size(), &prefs_);
            if (LZ4F_isError(n)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "lz4 frame header failed"));
            }
            out.insert(out.end(), hb.begin(), hb.begin() + static_cast<std::ptrdiff_t>(n));
            header_done_ = true;
        }
        if (length == 0) {
            return Result<void>::success();
        }
        std::vector<uint8_t> buf(LZ4F_compressBound(length, &prefs_));
        const size_t n = LZ4F_compressUpdate(cctx_, buf.data(), buf.size(), data, length, nullptr);
        if (LZ4F_isError(n)) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "lz4 block rejected"));
        }
        out.insert(out.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n));
        return Result<void>::success();
    }

    auto finish(std::vector<uint8_t> &out) -> Result<void> override {
        std::vector<uint8_t> buf(LZ4F_compressBound(0, &prefs_));
        const size_t n = LZ4F_compressEnd(cctx_, buf.data(), buf.size(), nullptr);
        if (LZ4F_isError(n)) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "lz4 frame end failed"));
        }
        out.insert(out.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n));
        return Result<void>::success();
    }

  private:
    LZ4F_cctx *cctx_ = nullptr;
    LZ4F_preferences_t prefs_;
    bool ok_ = false;
    bool header_done_ = false;
};

class Lz4Decoder final : public Decoder {
  public:
    Lz4Decoder() { ok_ = (LZ4F_createDecompressionContext(&dctx_, LZ4F_VERSION) == 0); }
    ~Lz4Decoder() override { LZ4F_freeDecompressionContext(dctx_); }

    auto push(const uint8_t *data, std::size_t length, std::vector<uint8_t> &out, std::size_t max_output)
        -> Result<void> override {
        if (!ok_) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "lz4 decoder init failed"));
        }
        std::vector<uint8_t> buf(kChunk);
        size_t src_left = length;
        const uint8_t *src = data;
        while (src_left > 0) {
            size_t src_size = src_left;
            size_t dst_size = buf.size();
            const size_t code = LZ4F_decompress(dctx_, buf.data(), &dst_size, src, &src_size, nullptr);
            out.insert(out.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(dst_size));
            if (out.size() > max_output) {
                return Result<void>::failure(make_error(AzErrorCode::OutOfMemory,
                                                        "lz4 output exceeded the ceiling",
                                                        "possible decompression bomb"));
            }
            if (LZ4F_isError(code)) {
                return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "lz4 frame corrupt"));
            }
            src += src_size;
            src_left -= src_size;
            if (src_size == 0 && dst_size == 0) {
                break;  // avoid a stall on frame padding
            }
        }
        return Result<void>::success();
    }

    auto finish(std::vector<uint8_t> & /*out*/) -> Result<void> override { return Result<void>::success(); }

  private:
    LZ4F_dctx *dctx_ = nullptr;
    bool ok_ = false;
};

class Lz4Backend final : public Backend {
  public:
    Lz4Backend() {
        algorithm = Algorithm::Lz4;
        name = "lz4";
        caps = {true, true, true, 1, 12};
    }
    [[nodiscard]] auto create_encoder(int level) const -> Result<std::unique_ptr<Encoder>> override {
        if (level < 1 || level > 12) {
            return Result<std::unique_ptr<Encoder>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "lz4 level out of range 1..12"));
        }
        return Result<std::unique_ptr<Encoder>>::success(std::make_unique<Lz4Encoder>(level));
    }
    [[nodiscard]] auto create_decoder() const -> Result<std::unique_ptr<Decoder>> override {
        return Result<std::unique_ptr<Decoder>>::success(std::make_unique<Lz4Decoder>());
    }
};

}  // namespace
#endif  // AZ_HAVE_LZ4

void register_thirdparty() {
    auto &registry = Registry::instance();
#if defined(AZ_HAVE_ZLIB)
    registry.register_backend(std::make_unique<DeflateBackend>());
#endif
#if defined(AZ_HAVE_BZIP2)
    registry.register_backend(std::make_unique<Bzip2Backend>());
#endif
#if defined(AZ_HAVE_ZSTD)
    registry.register_backend(std::make_unique<ZstdBackend>());
#endif
#if defined(AZ_HAVE_LZ4)
    registry.register_backend(std::make_unique<Lz4Backend>());
#endif
}

}  // namespace az::codec
