/// @file src/core/format/single_stream_writer.cpp
/// @brief Single-stream container writers: gz/bz2/xz/zst (TASK.md T1.5, FR-FMT-01).
///
/// Framing is product-owned and small: gzip's RFC 1952 header/trailer around a raw
/// deflate member, bzip2 and zstd straight from their codec backends, xz through
/// liblzma's one-call stream encoder. The member payload is buffered (bounded
/// streaming lands with T1.8). Options: `level` maps onto the backend scale;
/// codec slugs are meaningless here (the container IS the algorithm) and any
/// non-empty slug is refused; volumes and comments are refused like every other
/// single-stream container.

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/format/registry.h"
#include "az/logger.h"

#if defined(AZ_HAVE_ZLIB) || defined(AZ_HAVE_BZIP2) || defined(AZ_HAVE_ZSTD) || defined(AZ_HAVE_LZMA_XZ)

#ifdef AZ_HAVE_LZMA_XZ
#include <lzma.h>
#endif

namespace az::format {
namespace {

class SingleWriterBase : public IArchiveWriter {
  public:
    SingleWriterBase(std::string path, CreateOptions options) : path_(std::move(path)), options_(std::move(options)) {
#ifdef _WIN32
        fopen_s(&file_, path_.c_str(), "wb");
#else
        file_ = std::fopen(path_.c_str(), "wb");
#endif
        if (file_ == nullptr) {
            log::error(log::Channel::Format, "single-stream writer: cannot open " + path_ + " for writing");
        }
    }

    ~SingleWriterBase() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    SingleWriterBase(const SingleWriterBase &) = delete;
    auto operator=(const SingleWriterBase &) -> SingleWriterBase & = delete;
    SingleWriterBase(SingleWriterBase &&) = delete;
    auto operator=(SingleWriterBase &&) -> SingleWriterBase & = delete;

    auto add(const EntryInfo &info, ByteReader &source) -> Result<void> override {
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "single-stream writer target not open", "check the output path"));
        }
        if (added_) {
            return Result<void>::failure(
                make_error(AzErrorCode::JobspecInvalid, "single-stream containers hold exactly one member",
                           "create one archive per file"));
        }
        added_ = true;
        std::array<uint8_t, 1U << 16> buffer{};
        for (;;) {
            size_t got = 0;
            auto result = source.read(buffer.data(), buffer.size(), got);
            if (!result) {
                return Result<void>::failure(result.error());
            }
            if (got == 0) {
                break;
            }
            payload_.insert(payload_.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(got));
        }
        return Result<void>::success();
    }

    auto finish() -> Result<void> override {
        if (finished_) {
            return Result<void>::success();
        }
        if (file_ == nullptr) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "single-stream writer target not open", "check the output path"));
        }
        const auto framed = frame(payload_, options_);
        if (!framed) {
            return Result<void>::failure(framed.error());
        }
        if (std::fwrite(framed.value().data(), 1, framed.value().size(), file_) != framed.value().size() ||
            std::fflush(file_) != 0) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "single-stream writer could not flush " + path_,
                           "check free disk space"));
        }
        finished_ = true;
        return Result<void>::success();
    }

  protected:
    /// @brief Frame the whole member (header + member + trailer) in one buffer.
    virtual auto frame(const std::vector<uint8_t> &payload, const CreateOptions &options)
        -> Result<std::vector<uint8_t>> = 0;

    std::string path_;
    CreateOptions options_;
    std::FILE *file_ = nullptr;
    bool added_ = false;
    bool finished_ = false;
    std::vector<uint8_t> payload_;
};

/// @brief Shared refusal checks for all single-stream writers.
auto check_common(const CreateOptions &options) -> Result<void> {
    if (options.level < 0 || options.level > 9) {
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "compression level out of range", "use 0-9"));
    }
    if (!options.codec.empty()) {
        // A single-stream container IS the algorithm; there is no inner codec choice.
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "single-stream containers take no codec slug",
                                                "the container name selects the algorithm"));
    }
    if (options.dict_size != 0) {
        return Result<void>::failure(
            make_error(AzErrorCode::FormatUnsupported, "single-stream containers take no dictionary override",
                       "the presets fix each algorithm's window; leave dict_size 0"));
    }
    if (!options.volume_size.empty()) {
        return Result<void>::failure(
            make_error(AzErrorCode::FormatUnsupported, "single-stream volumes are not implemented",
                       "leave volume_size empty (T1.13)"));
    }
    if (!options.comment.empty()) {
        return Result<void>::failure(
            make_error(AzErrorCode::FormatUnsupported, "single-stream comments are not implemented",
                       "leave comment empty (P2)"));
    }
    if (options.password != nullptr) {
        // gz/xz/bz2/zst/lz4 frames carry no password slot; refusing keeps "create" honest
        // instead of emitting an archive the user believes is encrypted (05 §1).
        return Result<void>::failure(make_error(
            AzErrorCode::FormatUnsupported, "single-stream containers cannot be encrypted",
            "zip writes WinZip AE-1; 7z AES lands with the next T2.1 batch"));
    }
    return Result<void>::success();
}

#ifdef AZ_HAVE_ZLIB

class GzipWriter final : public SingleWriterBase {
  public:
    using SingleWriterBase::SingleWriterBase;

  protected:
    auto frame(const std::vector<uint8_t> &payload, const CreateOptions &options) -> Result<std::vector<uint8_t>> override {
        auto checked = check_common(options);
        if (!checked) {
            return Result<std::vector<uint8_t>>::failure(checked.error());
        }
        const codec::Backend *backend = codec::Registry::instance().find(codec::Algorithm::Deflate);
        if (backend == nullptr) {
            return Result<std::vector<uint8_t>>::failure(
                make_error(AzErrorCode::FormatUnsupported, "deflate backend not linked", "this build lacks zlib"));
        }
        auto encoder = backend->create_encoder(options.level);
        if (!encoder) {
            return Result<std::vector<uint8_t>>::failure(encoder.error());
        }
        std::vector<uint8_t> member;
        if (auto pushed = encoder.value()->push(payload.data(), payload.size(), member); !pushed) {
            return Result<std::vector<uint8_t>>::failure(pushed.error());
        }
        if (auto done = encoder.value()->finish(member); !done) {
            return Result<std::vector<uint8_t>>::failure(done.error());
        }

        std::vector<uint8_t> out;
        out.reserve(18 + member.size());
        const uint8_t header[10] = {0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 3};  // OS = Unix
        out.insert(out.end(), header, std::next(header, 10));
        out.insert(out.end(), member.begin(), member.end());
        const uint32_t crc = az::codec::crc32(payload.data(), payload.size());
        const auto isize = static_cast<uint32_t>(payload.size() & 0xFFFFFFFFULL);
        for (unsigned i = 0; i < 4; ++i) {
            out.push_back(static_cast<uint8_t>(crc >> (8 * i)));
        }
        for (unsigned i = 0; i < 4; ++i) {
            out.push_back(static_cast<uint8_t>(isize >> (8 * i)));
        }
        return Result<std::vector<uint8_t>>::success(std::move(out));
    }
};

#endif  // AZ_HAVE_ZLIB

#ifdef AZ_HAVE_BZIP2

class BZip2Writer final : public SingleWriterBase {
  public:
    using SingleWriterBase::SingleWriterBase;

  protected:
    auto frame(const std::vector<uint8_t> &payload, const CreateOptions &options) -> Result<std::vector<uint8_t>> override {
        auto checked = check_common(options);
        if (!checked) {
            return Result<std::vector<uint8_t>>::failure(checked.error());
        }
        const codec::Backend *backend = codec::Registry::instance().find(codec::Algorithm::BZip2);
        if (backend == nullptr) {
            return Result<std::vector<uint8_t>>::failure(
                make_error(AzErrorCode::FormatUnsupported, "bzip2 backend not linked", "this build lacks bzip2"));
        }
        auto encoder = backend->create_encoder(options.level);
        if (!encoder) {
            return Result<std::vector<uint8_t>>::failure(encoder.error());
        }
        std::vector<uint8_t> out;
        if (auto pushed = encoder.value()->push(payload.data(), payload.size(), out); !pushed) {
            return Result<std::vector<uint8_t>>::failure(pushed.error());
        }
        if (auto done = encoder.value()->finish(out); !done) {
            return Result<std::vector<uint8_t>>::failure(done.error());
        }
        return Result<std::vector<uint8_t>>::success(std::move(out));
    }
};

#endif  // AZ_HAVE_BZIP2

#ifdef AZ_HAVE_ZSTD

class ZstdWriter final : public SingleWriterBase {
  public:
    using SingleWriterBase::SingleWriterBase;

  protected:
    auto frame(const std::vector<uint8_t> &payload, const CreateOptions &options) -> Result<std::vector<uint8_t>> override {
        auto checked = check_common(options);
        if (!checked) {
            return Result<std::vector<uint8_t>>::failure(checked.error());
        }
        const codec::Backend *backend = codec::Registry::instance().find(codec::Algorithm::Zstd);
        if (backend == nullptr) {
            return Result<std::vector<uint8_t>>::failure(
                make_error(AzErrorCode::FormatUnsupported, "zstd backend not linked", "this build lacks zstd"));
        }
        auto encoder = backend->create_encoder(options.level);
        if (!encoder) {
            return Result<std::vector<uint8_t>>::failure(encoder.error());
        }
        std::vector<uint8_t> out;
        if (auto pushed = encoder.value()->push(payload.data(), payload.size(), out); !pushed) {
            return Result<std::vector<uint8_t>>::failure(pushed.error());
        }
        if (auto done = encoder.value()->finish(out); !done) {
            return Result<std::vector<uint8_t>>::failure(done.error());
        }
        return Result<std::vector<uint8_t>>::success(std::move(out));
    }
};

#endif  // AZ_HAVE_ZSTD

#ifdef AZ_HAVE_LZMA_XZ

class XzWriter final : public SingleWriterBase {
  public:
    using SingleWriterBase::SingleWriterBase;

  protected:
    auto frame(const std::vector<uint8_t> &payload, const CreateOptions &options) -> Result<std::vector<uint8_t>> override {
        auto checked = check_common(options);
        if (!checked) {
            return Result<std::vector<uint8_t>>::failure(checked.error());
        }
        // xz presets are 0-9 (optionally | EXTREME); the CreateOptions scale maps 1:1.
        const uint32_t preset = static_cast<uint32_t>(std::clamp(options.level, 0, 9));
        std::vector<uint8_t> out;
        out.resize(payload.size() + (payload.size() / 2) + 65536, 0);  // lzma_easy upper bound
        size_t written = 0;
        const lzma_ret ret = lzma_easy_buffer_encode(preset, LZMA_CHECK_CRC64, nullptr, payload.data(), payload.size(),
                                                     out.data(), &written, out.size());
        if (ret != LZMA_OK) {
            const auto code = ret == LZMA_MEM_ERROR ? AzErrorCode::OutOfMemory : AzErrorCode::FormatCorrupt;
            return Result<std::vector<uint8_t>>::failure(
                make_error(code, "xz: encode failed (liblzma error " + std::to_string(static_cast<int>(ret)) + ")"));
        }
        out.resize(written);
        return Result<std::vector<uint8_t>>::success(std::move(out));
    }
};

#endif  // AZ_HAVE_LZMA_XZ

}  // namespace

#ifdef AZ_HAVE_ZLIB
namespace gzip {
void register_writer() {
    auto factory = [](const std::string &path, const CreateOptions &options) -> Result<std::unique_ptr<IArchiveWriter>> {
        auto checked = check_common(options);
        if (!checked) {
            return Result<std::unique_ptr<IArchiveWriter>>::failure(checked.error());
        }
        return Result<std::unique_ptr<IArchiveWriter>>::success(std::make_unique<GzipWriter>(path, options));
    };
    if (auto reg = FormatRegistry::instance().register_writer(Format::Gzip, factory); !reg) {
        log::error(log::Channel::Format, "gz writer registration rejected: " + reg.error().message);
    }
}
}  // namespace gzip
#endif

#ifdef AZ_HAVE_BZIP2
namespace bzip2 {
void register_writer() {
    auto factory = [](const std::string &path, const CreateOptions &options) -> Result<std::unique_ptr<IArchiveWriter>> {
        auto checked = check_common(options);
        if (!checked) {
            return Result<std::unique_ptr<IArchiveWriter>>::failure(checked.error());
        }
        return Result<std::unique_ptr<IArchiveWriter>>::success(std::make_unique<BZip2Writer>(path, options));
    };
    if (auto reg = FormatRegistry::instance().register_writer(Format::BZip2, factory); !reg) {
        log::error(log::Channel::Format, "bz2 writer registration rejected: " + reg.error().message);
    }
}
}  // namespace bzip2
#endif

#ifdef AZ_HAVE_ZSTD
namespace zstd {
void register_writer() {
    auto factory = [](const std::string &path, const CreateOptions &options) -> Result<std::unique_ptr<IArchiveWriter>> {
        auto checked = check_common(options);
        if (!checked) {
            return Result<std::unique_ptr<IArchiveWriter>>::failure(checked.error());
        }
        return Result<std::unique_ptr<IArchiveWriter>>::success(std::make_unique<ZstdWriter>(path, options));
    };
    if (auto reg = FormatRegistry::instance().register_writer(Format::Zstd, factory); !reg) {
        log::error(log::Channel::Format, "zst writer registration rejected: " + reg.error().message);
    }
}
}  // namespace zstd
#endif

#ifdef AZ_HAVE_LZMA_XZ
namespace xz {
void register_writer() {
    auto factory = [](const std::string &path, const CreateOptions &options) -> Result<std::unique_ptr<IArchiveWriter>> {
        auto checked = check_common(options);
        if (!checked) {
            return Result<std::unique_ptr<IArchiveWriter>>::failure(checked.error());
        }
        return Result<std::unique_ptr<IArchiveWriter>>::success(std::make_unique<XzWriter>(path, options));
    };
    if (auto reg = FormatRegistry::instance().register_writer(Format::Xz, factory); !reg) {
        log::error(log::Channel::Format, "xz writer registration rejected: " + reg.error().message);
    }
}
}  // namespace xz
#endif

}  // namespace az::format

#else  // no single-stream backends linked

namespace az::format {
namespace gzip {
void register_writer() {}
}  // namespace gzip
namespace bzip2 {
void register_writer() {}
}  // namespace bzip2
namespace zstd {
void register_writer() {}
}  // namespace zstd
namespace xz {
void register_writer() {}
}  // namespace xz
}  // namespace az::format

#endif
