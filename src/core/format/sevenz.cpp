/// @file src/core/format/sevenz.cpp
/// @brief 7z container reader over the 7z SDK public-domain C decoder (TASK.md T1.3).
///
/// The SDK's `SzArEx_Open` / `SzArEx_Extract` pair is the same parse/decode path
/// 7-Zip itself uses, so a file written by any conformant producer opens here -- that
/// is what makes the liblzma/libarchive golden fixture meaningful. Only the C core is
/// linked; the CPP out-archive writer is not (AZ-DES-03 keeps container creation
/// product-owned), so this file registers a reader only.
///
/// Scope of this step, reported honestly through Result rather than by half-working:
///  - solid and non-solid LZMA/LZMA2/PPMD/BCJ2/Delta/Copy coders (the C decoder set);
///  - UTF-16LE entry names, mtime, attributes, per-file CRC;
///  - AES-256 content and `-mhe` header encryption through `sevenz_crypto.cpp`, which
///    removes the AES step before the SDK sees the stream (TASK.md T2.1 batch 2);
///  - encrypted BCJ2 graphs -> format-unsupported (one AES coder per pack stream).

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#include "az/codec/codec.h"
#include "az/format/registry.h"
#include "az/io/path.h"
#include "az/logger.h"

#include "sevenz_crypto.h"

#if defined(AZ_HAVE_7Z_CONTAINER)

#include <7z.h>
#include <7zAlloc.h>
#include <7zCrc.h>
#include <7zFile.h>
#include <7zTypes.h>

namespace az::format::sevenzip {
namespace {

constexpr size_t kLookBufSize = 1u << 18;  // matches the SDK sample's kInputBufSize

/// @brief SDK allocation pair wired to the product's 7zAlloc helpers.
///
/// g_Alloc/g_BigAlloc come from Alloc.c; SzAlloc/SzFree from 7zAlloc.c are the
/// small/temp pool the official sample uses, so no allocation behavior is invented.
const ISzAlloc kAllocMain{SzAlloc, SzFree};
const ISzAlloc kAllocTemp{SzAllocTemp, SzFreeTemp};

/// @brief Guards the one-time SDK CRC table init across concurrent open() calls.
std::once_flag g_crc_once;

/// @brief UTF-16LE entry name to UTF-8 std::string (engine names are UTF-8, 01 §7).
std::string utf16_to_utf8(const UInt16 *units, size_t count) {
    std::string out;
    out.reserve(count * 3 / 2 + 1);
    for (size_t i = 0; i < count; ++i) {
        uint32_t cp = units[i];
        // SDK stores names as UTF-16LE; stitch surrogate pairs back together.
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < count) {
            const uint32_t low = units[i + 1];
            if (low >= 0xDC00 && low <= 0xDFFF) {
                cp = 0x10000u + ((cp - 0xD800u) << 10) + (low - 0xDC00u);
                ++i;
            }
        }
        if (cp < 0x80u) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800u) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp < 0x10000u) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

/// @brief CNtfsFileTime (100 ns ticks since 1601) to Unix seconds.
///
/// Same conversion as the SDK sample: divide by the tick rate, subtract the 1601..1970
/// epoch offset, and floor negatives away because pre-1970 mtimes cannot be stored.
uint64_t win_time_to_unix(const CNtfsFileTime &t) {
    constexpr uint64_t kTicksPerSecond = 10000000ull;
    constexpr uint64_t kEpochShift = 11644473600ull;
    const uint64_t ticks = (static_cast<uint64_t>(t.High) << 32) | t.Low;
    const uint64_t seconds = ticks / kTicksPerSecond;
    return seconds > kEpochShift ? seconds - kEpochShift : 0;
}

/// @brief Map an SDK SRes onto the engine error table (ARCH §5, 05 §1).
auto sdk_failure(SRes res, const char *context) -> Error {
    switch (res) {
    case SZ_ERROR_NO_ARCHIVE:
        return make_error(AzErrorCode::FormatUnsupported, std::string{context} + ": not a 7z archive",
                          "check the file; magic sniffing may have been fooled");
    case SZ_ERROR_ARCHIVE:
    case SZ_ERROR_CRC:
    case SZ_ERROR_INPUT_EOF:
        return make_error(AzErrorCode::FormatCorrupt, std::string{context} + ": damaged structure",
                          "try the repair tool (FR-TOOL-04)");
    case SZ_ERROR_UNSUPPORTED:
        // AES itself never reaches the SDK: sevenz_crypto removes it first. What is
        // left here is a graph this engine does not rewrite (e.g. BCJ2 + AES, which
        // needs one AES coder per pack stream), or a coder the SDK lacks.
        return make_error(AzErrorCode::FormatUnsupported,
                          std::string{context} + ": encrypted or unsupported coder",
                          "this coder/encryption combination is not supported");
    case SZ_ERROR_MEM:
        return make_error(AzErrorCode::OutOfMemory, std::string{context} + ": allocation failed",
                          "close other processes or lower the thread count");
    default:
        return make_error(AzErrorCode::FormatCorrupt,
                          std::string{context} + ": decoder error " + std::to_string(static_cast<int>(res)));
    }
}

/// @brief Reader backed by one open file and one decoded solid-block cache.
class SevenZipReader final : public IArchiveReader {
  public:
    explicit SevenZipReader(std::string path, PasswordRef password)
        : path_(std::move(path)), open_password_(password) {}

    ~SevenZipReader() override {
        release();
        if (!decrypt_path_.empty()) {
            std::error_code ignored;
            std::filesystem::remove(decrypt_path_, ignored);
        }
    }

    SevenZipReader(const SevenZipReader &) = delete;
    auto operator=(const SevenZipReader &) -> SevenZipReader & = delete;

    /// @brief Open the container and parse its header.
    ///
    /// Two passes: first the SDK directly, which handles compressed (but unencrypted)
    /// headers; when that fails or the folders carry AES, `prepare_encrypted_copy`
    /// removes the AES step into a temp archive and the SDK parses that instead.
    /// @return Success, or the mapped/decryption error (never an exception).
    auto open() -> Result<void> {
        // The SDK fills g_CrcTable at run time; the official sample calls this once
        // before any decode (7zMain.c). Idempotent under concurrency.
        std::call_once(g_crc_once, [] { CrcGenerateTable(); });
        auto direct = open_sdk(path_);
        if (direct) {
            // Probe with no password: a content-encrypted archive reports
            // CryptoHeadEncrypted here (names stay readable), a plain one succeeds.
            // The probe never writes a copy, so listing stays cheap.
            auto probe = prepare_encrypted_copy(path_, nullptr);
            if (!probe && probe.error().code == AzErrorCode::CryptoHeadEncrypted) {
                content_encrypted_ = true;
            }
            return Result<void>::success();
        }
        // The SDK could not read the header at all; the usual cause is header AES. The
        // crypto helper either decrypts it or reports why it cannot.
        auto prepared = prepare_encrypted_copy(path_, open_password_);
        if (!prepared) {
            if (prepared.error().code == AzErrorCode::CryptoHeadEncrypted) {
                header_encrypted_ = true;
            }
            return Result<void>::failure(prepared.error());
        }
        if (prepared.value().copy_path.empty()) {
            return Result<void>::failure(direct.error());
        }
        if (!reopen_prepared(prepared.value())) {
            return Result<void>::failure(
                make_error(AzErrorCode::CryptoWrongPassword, "7z: cannot open the decrypted archive"));
        }
        return Result<void>::success();
    }

    auto list() -> Result<std::vector<EntryInfo>> override {
        if (!header_ok_) {
            return Result<std::vector<EntryInfo>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "7z: archive not opened"));
        }
        std::vector<EntryInfo> out;
        out.reserve(db_.NumFiles);
        std::vector<UInt16> name_buf;
        for (UInt32 i = 0; i < db_.NumFiles; ++i) {
            EntryInfo info;
            // GetFileNameUtf16 first with dest == NULL to ask for the length, then
            // fill -- exactly the two-call pattern the SDK documents.
            const size_t units = SzArEx_GetFileNameUtf16(&db_, i, nullptr);
            if (units > 1) {
                name_buf.resize(units);
                SzArEx_GetFileNameUtf16(&db_, i, name_buf.data());
                // units counts the trailing NUL; strip it.
                info.path = utf16_to_utf8(name_buf.data(), units - 1);
                info.name_utf8 = true;  // UTF-16LE in the header, UTF-8 after conversion
            }
            // Container paths are '/' separated by construction (01 §7).
            std::replace(info.path.begin(), info.path.end(), '\\', '/');
            info.kind = SzArEx_IsDir(&db_, i) ? EntryKind::Directory : EntryKind::File;
            info.size = static_cast<int64_t>(SzArEx_GetFileSize(&db_, i));
            info.encrypted = content_encrypted_;
            if (SzBitWithVals_Check(&db_.CRCs, i)) {
                info.crc32 = db_.CRCs.Vals[i];
                info.has_crc = true;
            }
            if (SzBitWithVals_Check(&db_.MTime, i)) {
                info.mtime = win_time_to_unix(db_.MTime.Vals[i]);
            }
            if (SzBitWithVals_Check(&db_.Attribs, i)) {
                // The 7z property carries Windows FILE_ATTRIBUTE_* bits; POSIX archives
                // also pack st_mode here, so keep both views and let the host pick.
                info.mode = db_.Attribs.Vals[i];
                info.win_attributes = db_.Attribs.Vals[i];
            }
            out.push_back(std::move(info));
        }
        return Result<std::vector<EntryInfo>>::success(std::move(out));
    }

    /// @brief Extract one entry into memory through the solid-block cache.
    ///
    /// The cache variables (blockIndex/outBuffer/outBufferSize) survive between
    /// calls, so a solid archive decodes each block once even when many entries are
    /// read in sequence -- the documented 7z extraction pattern.
    auto open_entry(std::size_t idx, const PasswordRef &password)
        -> Result<std::unique_ptr<DecompressSink>> override {
        if (!header_ok_) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "7z: archive not opened"));
        }
        if (idx >= db_.NumFiles) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "7z: entry index out of range",
                           "list() returns " + std::to_string(db_.NumFiles) + " entries"));
        }
        if (content_encrypted_ && !decrypted_) {
            if (password == nullptr) {
                return Result<std::unique_ptr<DecompressSink>>::failure(make_error(
                    AzErrorCode::CryptoWrongPassword, "7z: this archive is encrypted, a password is required",
                    "supply the archive password"));
            }
            auto prepared = prepare_encrypted_copy(path_, password);
            if (!prepared) {
                return Result<std::unique_ptr<DecompressSink>>::failure(prepared.error());
            }
            if (prepared.value().copy_path.empty() || !reopen_prepared(prepared.value())) {
                return Result<std::unique_ptr<DecompressSink>>::failure(make_error(
                    AzErrorCode::CryptoWrongPassword, "7z: cannot decrypt the archive with this password",
                    "check the password"));
            }
        }

        UInt32 block_index = 0xFFFFFFFF;  // any value on first call, per 7z.h
        size_t offset = 0;
        size_t processed = 0;
        const SRes res = SzArEx_Extract(&db_, &look_.vt, static_cast<UInt32>(idx), &block_index, &out_buffer_,
                                        &out_buffer_size_, &offset, &processed, &kAllocMain, &kAllocTemp);
        if (res != SZ_OK) {
            if (used_password_) {
                // After a successful AES removal, an integrity failure means the key
                // produced garbage; the password is the actionable answer.
                return Result<std::unique_ptr<DecompressSink>>::failure(make_error(
                    AzErrorCode::CryptoWrongPassword, "7z: decryption failed, the password is likely wrong",
                    "check the password"));
            }
            return Result<std::unique_ptr<DecompressSink>>::failure(sdk_failure(res, "7z entry"));
        }
        CrcCheck crc;
        crc.present = SzBitWithVals_Check(&db_.CRCs, static_cast<UInt32>(idx));
        if (crc.present) {
            crc.value = db_.CRCs.Vals[idx];
        }
        return Result<std::unique_ptr<DecompressSink>>::success(
            std::make_unique<BufferSink>(out_buffer_ + offset, processed, crc));
    }

    [[nodiscard]] auto meta() const -> Result<ArchiveMeta> override {
        if (!header_ok_) {
            return Result<ArchiveMeta>::failure(make_error(AzErrorCode::FormatCorrupt, "7z: archive not opened"));
        }
        ArchiveMeta m;
        m.format = Format::SevenZip;
        m.entry_count = db_.NumFiles;
        uint64_t total = 0;
        for (UInt32 i = 0; i < db_.NumFiles; ++i) {
            total += SzArEx_GetFileSize(&db_, i);
        }
        m.total_size = static_cast<int64_t>(total);
        // One folder covering many files is the solid signature (FR-CMP-03).
        m.solid = db_.db.NumFolders == 1 && db_.NumFiles > 1;
        // Names are readable here; `encrypted_names` reflects the header AES flag set
        // by open() (content-only encryption keeps the listing in the clear).
        m.encrypted_names = header_encrypted_;
        return Result<ArchiveMeta>::success(m);
    }

    /// @brief CRC of every file is verified while extracting (7zDec checks folders).
    /// @return Repair is a zip-only tool (FR-TOOL-04), so false here honestly.
    [[nodiscard]] auto supports_repair() const -> bool override { return false; }

  private:
    /// @brief Open a 7z file through the SDK C decoder, replacing any previous handle.
    /// @param file Path to open (original or the decrypted temp archive).
    /// @return Success, or the mapped SDK error after releasing partial state.
    auto open_sdk(const std::string &file) -> Result<void> {
        release();
        // Reopening (original file, then the decrypted temp archive) reuses these structs.
        // The SDK only initialises the fields it uses, so leftover LookToRead state from
        // the previous handle can make SzArEx_Open reject an otherwise valid archive.
        std::memset(&look_, 0, sizeof(look_));
        std::memset(&archive_, 0, sizeof(archive_));
#ifdef _WIN32
        const auto native = io::to_path(file);
        if (InFile_OpenW(&archive_.file, native.c_str()) != 0) {
#else
        if (InFile_Open(&archive_.file, file.c_str()) != 0) {
#endif
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "cannot open archive: " + file,
                           "check the path and read permission"));
        }
        file_open_ = true;
        FileInStream_CreateVTable(&archive_);
        look_.buf = static_cast<Byte *>(ISzAlloc_Alloc(&kAllocMain, kLookBufSize));
        if (look_.buf == nullptr) {
            release();
            return Result<void>::failure(make_error(AzErrorCode::OutOfMemory, "reader buffer allocation failed"));
        }
        look_.bufSize = kLookBufSize;
        look_.realStream = &archive_.vt;
        LookToRead2_CreateVTable(&look_, False);  // exact reads: the file may be huge

        SzArEx_Init(&db_);
        const SRes res = SzArEx_Open(&db_, &look_.vt, &kAllocMain, &kAllocTemp);
        if (res != SZ_OK) {
            release();
            return Result<void>::failure(sdk_failure(res, "7z header"));
        }
        header_ok_ = true;
        log::debug(log::Channel::Format, "7z opened entries=" + std::to_string(db_.NumFiles), 0);
        return Result<void>::success();
    }

    /// @brief Adopt the decrypted temp archive produced by `prepare_encrypted_copy`.
    auto reopen_prepared(const CryptoPrep &prep) -> bool {
        decrypt_path_ = prep.copy_path;
        header_encrypted_ = prep.header_encrypted;
        content_encrypted_ = prep.content_encrypted;
        decrypted_ = true;
        used_password_ = true;
        return open_sdk(decrypt_path_).ok();
    }

    void release() {
        if (out_buffer_ != nullptr) {
            ISzAlloc_Free(&kAllocMain, out_buffer_);
            out_buffer_ = nullptr;
            out_buffer_size_ = 0;
        }
        if (header_ok_) {
            SzArEx_Free(&db_, &kAllocMain);
            header_ok_ = false;
        }
        if (look_.buf != nullptr) {
            ISzAlloc_Free(&kAllocMain, look_.buf);
            look_.buf = nullptr;
        }
        if (file_open_) {
            File_Close(&archive_.file);
            file_open_ = false;
        }
    }

    /// @brief Stored CRC and its presence bit, kept together so callers cannot
    /// swap a checksum value with an unrelated flag.
    struct CrcCheck {
        uint32_t value = 0;
        bool present = false;
    };

    /// @brief Sink that borrows the solid-block cache (lifetime: this reader).
    class BufferSink final : public DecompressSink {
      public:
        BufferSink(const Byte *data, size_t size, CrcCheck crc)
            : data_(data), size_(size), crc_(crc) {}

        auto read(uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
            const std::size_t left = size_ - pos_;
            got = want < left ? want : left;
            if (got != 0) {
                std::memcpy(out, data_ + pos_, got);
            }
            pos_ += got;
            return Result<void>::success();
        }

        /// @brief Validate the stored per-file CRC when the container carries one.
        ///
        /// SzArEx_Extract already validates the enclosing folder; this is the
        /// DecompressSink contract (archive.h) applied to the individual entry, so a
        /// damaged member cannot pass just because its solid folder decoded.
        auto finish() -> Result<void> override {
            if (!crc_.present || az::codec::crc32(data_, size_) == crc_.value) {
                return Result<void>::success();
            }
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt, "7z: entry CRC mismatch",
                           "the archive payload does not match its stored checksum"));
        }

        [[nodiscard]] auto bytes_done() const noexcept -> uint64_t override { return pos_; }

      private:
        const Byte *data_;
        size_t size_;
        CrcCheck crc_;
        size_t pos_ = 0;
    };

    std::string path_;
    PasswordRef open_password_ = nullptr;
    CFileInStream archive_{};
    CLookToRead2 look_{};
    CSzArEx db_{};
    Byte *out_buffer_ = nullptr;
    size_t out_buffer_size_ = 0;
    std::string decrypt_path_;      ///< temp archive after AES removal; deleted on close
    bool content_encrypted_ = false;
    bool header_encrypted_ = false;
    bool decrypted_ = false;        ///< packs already decrypted into `decrypt_path_`
    bool used_password_ = false;    ///< a password was applied (wrong-password mapping)
    bool file_open_ = false;
    bool header_ok_ = false;
};

/// @brief ReaderFactory hook for the format registry.
auto open_sevenz(const OpenOptions &options) -> Result<std::unique_ptr<IArchiveReader>> {
    auto reader = std::make_unique<SevenZipReader>(options.path, options.password);
    if (auto started = reader->open(); !started) {
        return Result<std::unique_ptr<IArchiveReader>>::failure(started.error());
    }
    return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
}

}  // namespace

void register_container() {
    // One folder with Copy/LZMA/LZMA2/PPMD/BCJ2/Delta is the complete plain-7z
    // support of the linked C decoder; everything else reports honestly (01 §2).
    if (auto reg = FormatRegistry::instance().register_reader(Format::SevenZip, open_sevenz); !reg) {
        log::error(log::Channel::Format, "7z reader registration rejected: " + reg.error().message);
    }
}

}  // namespace az::format::sevenzip

#else  // !AZ_HAVE_7Z_CONTAINER

namespace az::format::sevenzip {
void register_container() {}  // SDK container sources not linked: registry stays honest.
}  // namespace az::format::sevenzip

#endif  // AZ_HAVE_7Z_CONTAINER
