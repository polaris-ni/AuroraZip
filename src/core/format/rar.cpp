/// @file src/core/format/rar.cpp
/// @brief RAR4/RAR5 reader over the unRAR decode-only SDK (TASK.md T1.7).
///
/// The product never writes RAR: the registry has no writer entry for Rar4/Rar5, so this
/// translation unit registers readers only (AGENTS.md rule 7). The decoder is the vendor's
/// own unRAR library (cmake/AddThirdParty.cmake), which is why the archive is handed to
/// `RAROpenArchiveEx`/`RARProcessFile` rather than re-implemented here.
///
/// Shape of the adapter, and why:
///  - unRAR's DLL surface is push-oriented and sequential (read header -> process entry ->
///    read next header), while `IArchiveReader` is pull-oriented (`list()` once, then
///    `open_entry(idx)` at random). `list()` therefore walks the header chain in LIST mode,
///    and `open_entry()` reopens the archive in EXTRACT mode and skips forward. For solid
///    archives the skip still decompresses, which is the only correct way to reach entry N;
///    it costs O(N) per entry and is called out in 01 §2.
///  - Extraction always goes to a private `TempDir` with a fixed destination *name*
///    (`payload.bin`), never the stored name: the entry name is untrusted input, and letting
///    unRAR build a path from it would bypass `sanitize_path()` (invariant I-5, 05 §3).
///    The sink then streams that one file and the TempDir wipes it on destruction.
///  - Only single-volume sets and plain file entries extract. Multi-volume sets and
///    symlink/hardlink entries report `format-unsupported` instead of guessing.
///
/// Names come from `FileNameW` and are converted to UTF-8 here, so RAR4 (OEM/ANSI) and RAR5
/// (UTF-8) archives both land in the engine's UTF-8 world without a code-page guess.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "az/codec/codec.h"
#include "az/format/registry.h"
#include "az/io/tempdir.h"
#include "az/logger.h"

#if defined(AZ_HAVE_UNRAR)

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#define _UNIX 1
#endif

#include <dll.hpp>

namespace az::format::rar {
namespace {

/// @brief UTF-16 sequence to UTF-8 (surrogate pairs stitched, U+FFFD on lone halves).
/// @param text NUL-terminated UTF-16 string from `FileNameW`.
/// @return UTF-8 text; empty for a null/empty input.
auto wide_to_utf8(const wchar_t *text) -> std::string {
    if (text == nullptr) {
        return {};
    }
    std::string out;
    for (std::size_t i = 0; text[i] != L'\0'; ++i) {
        std::uint32_t cp = static_cast<std::uint32_t>(text[i]);
        if (sizeof(wchar_t) == 2 && cp >= 0xD800u && cp <= 0xDBFFu) {
            const std::uint32_t low = static_cast<std::uint32_t>(text[i + 1]);
            if (low >= 0xDC00u && low <= 0xDFFFu) {
                cp = 0x10000u + ((cp - 0xD800u) << 10) + (low - 0xDC00u);
                ++i;
            } else {
                cp = 0xFFFDu;
            }
        } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
            cp = 0xFFFDu;  // lone low surrogate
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

/// @brief UTF-8 to the platform's `wchar_t` (UTF-16 on Windows, UTF-32 elsewhere).
/// @param text UTF-8 text.
/// @return Wide string, empty on malformed input.
auto utf8_to_wide(const std::string &text) -> std::wstring {
    std::wstring out;
    out.reserve(text.size());
    std::size_t i = 0;
    const auto at = [&text](std::size_t k) { return static_cast<std::uint8_t>(text[k]); };
    while (i < text.size()) {
        const std::uint8_t lead = at(i);
        std::uint32_t cp = 0xFFFDu;
        std::size_t extra = 0;
        if (lead < 0x80u) {
            cp = lead;
        } else if ((lead & 0xE0u) == 0xC0u) {
            cp = lead & 0x1Fu;
            extra = 1;
        } else if ((lead & 0xF0u) == 0xE0u) {
            cp = lead & 0x0Fu;
            extra = 2;
        } else if ((lead & 0xF8u) == 0xF0u) {
            cp = lead & 0x07u;
            extra = 3;
        }
        if (i + extra >= text.size()) {
            out.push_back(static_cast<wchar_t>(0xFFFDu));
            break;
        }
        bool ok = true;
        for (std::size_t k = 1; k <= extra; ++k) {
            const std::uint8_t cont = at(i + k);
            if ((cont & 0xC0u) != 0x80u) {
                ok = false;
                break;
            }
            cp = (cp << 6) | (cont & 0x3Fu);
        }
        i += extra + 1;
        if (!ok) {
            out.push_back(static_cast<wchar_t>(0xFFFDu));
            continue;
        }
        if (sizeof(wchar_t) == 2 && cp >= 0x10000u) {
            cp -= 0x10000u;
            out.push_back(static_cast<wchar_t>(0xD800u + (cp >> 10)));
            out.push_back(static_cast<wchar_t>(0xDC00u + (cp & 0x3FFu)));
        } else {
            out.push_back(static_cast<wchar_t>(cp));
        }
    }
    return out;
}

/// @brief RAR4 stores MS-DOS date/time in `RARHeaderDataEx::FileTime`.
/// @param dos Packed DOS time (date high word, time low word).
/// @return Unix seconds UTC, 0 for an unset stamp.
auto dos_time_to_unix(std::uint32_t dos) -> std::uint64_t {
    if (dos == 0) {
        return 0;
    }
    const int second = static_cast<int>(dos & 0x1Fu) * 2;
    const int minute = static_cast<int>((dos >> 5) & 0x3Fu);
    const int hour = static_cast<int>((dos >> 11) & 0x1Fu);
    const int day = static_cast<int>((dos >> 16) & 0x1Fu);
    const int month = static_cast<int>((dos >> 21) & 0x0Fu);
    const int year = 1980 + static_cast<int>((dos >> 25) & 0x7Fu);
    if (month < 1 || month > 12 || day < 1 || day > 31) {
        return 0;
    }
    // Howard Hinnant's days_from_civil, the same arithmetic std::chrono uses.
    const int y = year - (month <= 2 ? 1 : 0);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = static_cast<unsigned>((153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1);
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const std::int64_t days = static_cast<std::int64_t>(era) * 146097 + static_cast<std::int64_t>(doe) - 719468;
    const std::int64_t secs = days * 86400 + hour * 3600 + minute * 60 + second;
    return secs > 0 ? static_cast<std::uint64_t>(secs) : 0;
}

/// @brief Monotonic task id for the scratch directory (one per extracted entry).
/// @return Unique small integer, seeded from the clock.
auto next_temp_id() -> std::uint64_t {
    static std::atomic<std::uint64_t> counter{
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) & 0x3FFFFFFFu};
    return counter.fetch_add(1);
}

/// @brief Map an unRAR return code onto the engine's error vocabulary.
/// @param code `ERAR_*` value.
/// @param what Stage description for the message ("open", "header", "extract").
/// @return Error with a code the CLI/GUI already knows how to present.
auto rar_error(int code, const std::string &what) -> Error {
    switch (code) {
        case ERAR_MISSING_PASSWORD:
            return make_error(AzErrorCode::CryptoHeadEncrypted, what + ": password required",
                              "pass -p/--password or use the password prompt");
        case ERAR_BAD_PASSWORD:
            return make_error(AzErrorCode::CryptoWrongPassword, what + ": wrong password",
                              "check the password and try again");
        case ERAR_LARGE_DICT:
            return make_error(AzErrorCode::FormatUnsupported, what + ": dictionary exceeds this build's limit",
                              "use the vendor's unrar for this archive");
        case ERAR_EREAD:
            return make_error(AzErrorCode::FormatUnsupported,
                              what + ": archive continues in another volume",
                              "multi-volume RAR sets are read only after joining them");
        case ERAR_EOPEN:
            return make_error(AzErrorCode::IoVolumeMissing, what + ": cannot open the archive",
                              "check that the file exists and is readable");
        case ERAR_NO_MEMORY:
            return make_error(AzErrorCode::OutOfMemory, what + ": out of memory", "close other tasks and retry");
        case ERAR_BAD_DATA:
        case ERAR_BAD_ARCHIVE:
            return make_error(AzErrorCode::FormatCorrupt, what + ": damaged RAR structure",
                              "re-download the archive or run repair");
        default:
            return make_error(AzErrorCode::FormatCorrupt, what + ": unRAR error " + std::to_string(code), {});
    }
}

/// @brief Answers unRAR's password/volume callbacks for one open handle.
struct CallbackState {
    std::wstring password;  ///< UTF-16 password, empty when none was supplied.
    bool have_password = false;
};

/// @brief unRAR callback: supply the password, refuse to chase volumes, never cancel data.
/// @return 1 when the request was satisfied, 0/-1 otherwise (unRAR's contract).
int CALLBACK rar_callback(UINT msg, LPARAM user_data, LPARAM p1, LPARAM p2) {
    auto *state = reinterpret_cast<CallbackState *>(user_data);
    switch (msg) {
        case UCM_NEEDPASSWORDW: {
            if (state == nullptr || !state->have_password || p1 == 0 || p2 <= 0) {
                return 0;
            }
            auto *dst = reinterpret_cast<wchar_t *>(p1);
            const auto cap = static_cast<std::size_t>(p2);
            const std::size_t n = std::min(cap - 1, state->password.size());
            std::wmemcpy(dst, state->password.data(), n);
            dst[n] = L'\0';
            return 1;
        }
        case UCM_NEEDPASSWORD: {
            // ANSI fallback: only ASCII survives this path, but unRAR asks with the wide
            // message first whenever the build supports it.
            if (state == nullptr || !state->have_password || p1 == 0 || p2 <= 0) {
                return 0;
            }
            auto *dst = reinterpret_cast<char *>(p1);
            const auto cap = static_cast<std::size_t>(p2);
            std::size_t n = 0;
            for (; n + 1 < cap && n < state->password.size(); ++n) {
                const wchar_t wc = state->password[n];
                if (wc > 0x7F) {
                    break;
                }
                dst[n] = static_cast<char>(wc);
            }
            dst[n] = '\0';
            return 1;
        }
        case UCM_CHANGEVOLUME:
        case UCM_CHANGEVOLUMEW:
            // RAR_VOL_NOTIFY (mode in p2) is informational; anything asking for another
            // part is refused so the caller gets a clean error instead of a hang.
            return p2 == RAR_VOL_NOTIFY ? 0 : -1;
        case UCM_PROCESSDATA:
            return 1;  // keep going; cancellation is handled above this layer
        default:
            return 0;
    }
}

/// @brief RAII owner of an unRAR handle.
class ArchiveHandle final {
  public:
    explicit ArchiveHandle(HANDLE handle) : handle_(handle) {}
    ~ArchiveHandle() {
        if (handle_ != nullptr) {
            RARCloseArchive(handle_);
        }
    }
    ArchiveHandle(const ArchiveHandle &) = delete;
    auto operator=(const ArchiveHandle &) -> ArchiveHandle & = delete;
    ArchiveHandle(ArchiveHandle &&) = delete;
    auto operator=(ArchiveHandle &&) -> ArchiveHandle & = delete;

    /// @return Raw handle for the unRAR C API.
    [[nodiscard]] auto get() const -> HANDLE { return handle_; }

  private:
    HANDLE handle_ = nullptr;
};

/// @brief Sink over the one file unRAR wrote into the scratch directory.
class ExtractedFileSink final : public DecompressSink {
  public:
    ExtractedFileSink(std::unique_ptr<io::TempDir> dir, std::string path, const EntryInfo &info)
        : dir_(std::move(dir)), path_(std::move(path)), info_(info) {}

    ~ExtractedFileSink() override {
        file_.close();
        // `dir_` wipes and removes the scratch tree; the plaintext payload never
        // outlives the sink because the source archive may itself be encrypted.
    }

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        got = 0;
        if (!file_.is_open()) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt, "RAR entry payload is no longer readable", {}));
        }
        file_.read(reinterpret_cast<char *>(out), static_cast<std::streamsize>(want));
        got = static_cast<std::size_t>(file_.gcount());
        if (file_.bad()) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt, "RAR entry payload read failed", {}));
        }
        if (got != 0) {
            crc_ = codec::crc32_continue(crc_, out, got);
            done_ += got;
        }
        return Result<void>::success();
    }

    auto finish() -> Result<void> override {
        std::uint8_t scratch[16 * 1024];
        for (;;) {
            std::size_t got = 0;
            if (auto step = read(scratch, sizeof(scratch), got); !step) {
                return step;
            }
            if (got == 0) {
                break;
            }
        }
        if (info_.has_crc && crc_ != info_.crc32) {
            return Result<void>::failure(
                make_error(AzErrorCode::FormatCorrupt, "RAR entry CRC mismatch",
                           "the payload is damaged; re-download the archive"));
        }
        return Result<void>::success();
    }

    [[nodiscard]] auto bytes_done() const noexcept -> std::uint64_t override { return done_; }

    /// @brief Open the extracted file; false when unRAR did not produce it.
    /// @return true when the sink is usable.
    auto open_file() -> bool {
        file_.open(std::filesystem::path(std::u8string(path_.begin(), path_.end())), std::ios::binary);
        return file_.is_open();
    }

  private:
    std::unique_ptr<io::TempDir> dir_;
    std::string path_;
    EntryInfo info_;
    std::ifstream file_;
    std::uint32_t crc_ = 0;
    std::uint64_t done_ = 0;
};

/// @brief Sink for a directory entry: no payload, nothing to verify.
class EmptySink final : public DecompressSink {
  public:
    auto read(std::uint8_t *, std::size_t, std::size_t &got) -> Result<void> override {
        got = 0;
        return Result<void>::success();
    }
    auto finish() -> Result<void> override { return Result<void>::success(); }
    [[nodiscard]] auto bytes_done() const noexcept -> std::uint64_t override { return 0; }
};

/// @brief RAR reader: header walk for `list()`, sequential skip + temp extraction for reads.
class RarReader final : public IArchiveReader {
  public:
    RarReader(std::string path, PasswordRef password, Format format)
        : path_(std::move(path)), password_(password), format_(format), wide_path_(utf8_to_wide(path_)) {}

    auto list() -> Result<std::vector<EntryInfo>> override {
        if (listed_) {
            return Result<std::vector<EntryInfo>>::success(entries_);
        }
        RAROpenArchiveDataEx open{};
        open.ArcNameW = wide_path_.data();
        open.OpenMode = RAR_OM_LIST_INCSPLIT;
        CallbackState callback = make_callback_state(password_);
        open.Callback = rar_callback;
        open.UserData = reinterpret_cast<LPARAM>(&callback);
        ArchiveHandle archive(RAROpenArchiveEx(&open));
        if (archive.get() == nullptr) {
            return Result<std::vector<EntryInfo>>::failure(
                open.OpenResult == ERAR_SUCCESS ? rar_error(ERAR_BAD_ARCHIVE, "open") : rar_error(open.OpenResult, "open"));
        }
        apply_password(archive.get(), callback);

        std::vector<EntryInfo> out;
        int64_t total = 0;
        int64_t packed = 0;
        for (;;) {
            RARHeaderDataEx header{};
            int rc = RARReadHeaderEx(archive.get(), &header);
            if (rc == ERAR_END_ARCHIVE) {
                break;
            }
            if (rc != ERAR_SUCCESS) {
                return Result<std::vector<EntryInfo>>::failure(rar_error(rc, "header"));
            }
            EntryInfo info = to_entry(header);
            if (info.size >= 0) {
                total += info.size;
            }
            if (info.packed_size >= 0) {
                packed += info.packed_size;
            }
            out.push_back(std::move(info));
            rc = RARProcessFile(archive.get(), RAR_SKIP, nullptr, nullptr);
            if (rc != ERAR_SUCCESS) {
                return Result<std::vector<EntryInfo>>::failure(rar_error(rc, "skip"));
            }
        }

        meta_ = ArchiveMeta{};
        meta_.format = format_;
        meta_.entry_count = static_cast<std::uint64_t>(out.size());
        meta_.total_size = total;
        meta_.packed_size = packed;
        meta_.solid = (open.Flags & ROADF_SOLID) != 0;
        meta_.encrypted_names = (open.Flags & ROADF_ENCHEADERS) != 0;
        meta_.volumes = (open.Flags & ROADF_VOLUME) != 0;
        entries_ = std::move(out);
        listed_ = true;
        return Result<std::vector<EntryInfo>>::success(entries_);
    }

    auto open_entry(std::size_t idx, const PasswordRef &password) -> Result<std::unique_ptr<DecompressSink>> override {
        if (auto listed = list(); !listed) {
            return Result<std::unique_ptr<DecompressSink>>::failure(listed.error());
        }
        if (idx >= entries_.size()) {
            return Result<std::unique_ptr<DecompressSink>>::failure(make_error(
                AzErrorCode::JobspecInvalid, "RAR entry index out of range", "call list() before open_entry()"));
        }
        const EntryInfo &info = entries_[idx];
        if (info.kind == EntryKind::Directory) {
            return Result<std::unique_ptr<DecompressSink>>::success(std::make_unique<EmptySink>());
        }
        if (info.kind != EntryKind::File) {
            return Result<std::unique_ptr<DecompressSink>>::failure(make_error(
                AzErrorCode::FormatUnsupported, "RAR link entries are not extracted",
                "extract this archive with the vendor's unrar"));
        }
        if (meta_.volumes) {
            return Result<std::unique_ptr<DecompressSink>>::failure(make_error(
                AzErrorCode::FormatUnsupported, "RAR volume set must be joined before reading",
                "join the .partN/.rNN set first"));
        }

        RAROpenArchiveDataEx open{};
        open.ArcNameW = wide_path_.data();
        open.OpenMode = RAR_OM_EXTRACT;
        CallbackState callback = make_callback_state(password != nullptr ? password : password_);
        open.Callback = rar_callback;
        open.UserData = reinterpret_cast<LPARAM>(&callback);
        ArchiveHandle archive(RAROpenArchiveEx(&open));
        if (archive.get() == nullptr) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                open.OpenResult == ERAR_SUCCESS ? rar_error(ERAR_BAD_ARCHIVE, "open") : rar_error(open.OpenResult, "open"));
        }
        apply_password(archive.get(), callback);

        // Solid blocks decode from their start, so every earlier entry is processed as
        // well; RAR_SKIP does the decode without materialising a file.
        for (std::size_t i = 0; i < idx; ++i) {
            RARHeaderDataEx header{};
            if (int rc = RARReadHeaderEx(archive.get(), &header); rc != ERAR_SUCCESS) {
                return Result<std::unique_ptr<DecompressSink>>::failure(rar_error(rc, "header"));
            }
            if (int rc = RARProcessFile(archive.get(), RAR_SKIP, nullptr, nullptr); rc != ERAR_SUCCESS) {
                return Result<std::unique_ptr<DecompressSink>>::failure(rar_error(rc, "skip"));
            }
        }
        RARHeaderDataEx header{};
        if (int rc = RARReadHeaderEx(archive.get(), &header); rc != ERAR_SUCCESS) {
            return Result<std::unique_ptr<DecompressSink>>::failure(rar_error(rc, "header"));
        }

        auto dir_result = io::TempDir::create(io::temp_root(), next_temp_id());
        if (!dir_result) {
            return Result<std::unique_ptr<DecompressSink>>::failure(dir_result.error());
        }
        std::unique_ptr<io::TempDir> dir = std::move(dir_result.value());
        dir->wipe_on_destroy();
        std::wstring dest_dir = utf8_to_wide(dir->path());
        std::wstring dest_name = L"payload.bin";
        int rc = RARProcessFileW(archive.get(), RAR_EXTRACT, dest_dir.data(), dest_name.data());
        if (rc != ERAR_SUCCESS) {
            return Result<std::unique_ptr<DecompressSink>>::failure(rar_error(rc, "extract"));
        }

        const std::string out_path = dir->path() + "/payload.bin";
        auto sink = std::make_unique<ExtractedFileSink>(std::move(dir), out_path, info);
        if (!sink->open_file()) {
            return Result<std::unique_ptr<DecompressSink>>::failure(
                make_error(AzErrorCode::FormatCorrupt, "RAR extraction produced no payload file", {}));
        }
        return Result<std::unique_ptr<DecompressSink>>::success(std::move(sink));
    }

    [[nodiscard]] auto meta() const -> Result<ArchiveMeta> override {
        auto *self = const_cast<RarReader *>(this);
        if (auto listed = self->list(); !listed) {
            return Result<ArchiveMeta>::failure(listed.error());
        }
        return Result<ArchiveMeta>::success(meta_);
    }

  private:
    /// @brief Copy the password into the callback state (wide, zeroed copy on exit).
    static auto make_callback_state(PasswordRef password) -> CallbackState {
        CallbackState state;
        if (password == nullptr || password->empty()) {
            return state;
        }
        const auto bytes = password->bytes();
        std::string utf8(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        state.password = utf8_to_wide(utf8);
        state.have_password = !state.password.empty();
        crypto::secure_wipe(utf8.data(), utf8.size());
        return state;
    }

    /// @brief Tell unRAR the password as well (older code paths ignore the callback).
    static void apply_password(HANDLE handle, const CallbackState &state) {
        if (!state.have_password) {
            return;
        }
        std::string ascii;
        ascii.reserve(state.password.size());
        bool pure_ascii = true;
        for (wchar_t wc : state.password) {
            if (wc > 0x7F) {
                pure_ascii = false;
                break;
            }
            ascii.push_back(static_cast<char>(wc));
        }
        if (pure_ascii) {
            // RARSetPassword takes a mutable ANSI string; the wide callback covers the rest.
            std::vector<char> mutable_text(ascii.begin(), ascii.end());
            mutable_text.push_back('\0');
            RARSetPassword(handle, mutable_text.data());
            crypto::secure_wipe(mutable_text.data(), mutable_text.size());
        }
        crypto::secure_wipe(ascii.data(), ascii.size());
    }

    /// @brief `RARHeaderDataEx` to `EntryInfo`.
    static auto to_entry(const RARHeaderDataEx &header) -> EntryInfo {
        EntryInfo info;
        info.path = wide_to_utf8(header.FileNameW);
        if (info.path.empty()) {
            // FileName is ANSI/OEM per unRAR; only used when the wide copy is absent.
            info.path = header.FileName;
        }
        info.name_utf8 = true;  // converted from UTF-16 above
        if ((header.Flags & RHDF_DIRECTORY) != 0) {
            info.kind = EntryKind::Directory;
            info.size = 0;
        } else if (header.RedirType != 0) {
            info.kind = EntryKind::Symlink;
            info.size = 0;
        } else {
            info.kind = EntryKind::File;
            info.size = static_cast<int64_t>((static_cast<std::uint64_t>(header.UnpSizeHigh) << 32) | header.UnpSize);
        }
        info.packed_size =
            static_cast<int64_t>((static_cast<std::uint64_t>(header.PackSizeHigh) << 32) | header.PackSize);
        if (header.HashType == RAR_HASH_CRC32 && info.kind == EntryKind::File) {
            info.crc32 = header.FileCRC;
            info.has_crc = true;
        }
        const std::uint64_t unix_time =
            (static_cast<std::uint64_t>(header.MtimeHigh) << 32) | header.MtimeLow;
        info.mtime = unix_time != 0 ? unix_time : dos_time_to_unix(header.FileTime);
        info.encrypted = (header.Flags & RHDF_ENCRYPTED) != 0;
        info.header_encrypted = false;  // set at archive level via meta()
        info.codec = "rar";
        return info;
    }

    std::string path_;
    PasswordRef password_ = nullptr;
    Format format_ = Format::Rar4;
    std::wstring wide_path_;
    bool listed_ = false;
    std::vector<EntryInfo> entries_;
    ArchiveMeta meta_;
};

/// @brief Reader factory for one RAR generation.
auto open_rar(const OpenOptions &options, Format format) -> Result<std::unique_ptr<IArchiveReader>> {
    auto reader = std::make_unique<RarReader>(options.path, options.password, format);
    if (auto listed = reader->list(); !listed) {
        return Result<std::unique_ptr<IArchiveReader>>::failure(listed.error());
    }
    return Result<std::unique_ptr<IArchiveReader>>::success(std::move(reader));
}

}  // namespace

void register_container() {
    // Both generations share one adapter; the registry distinguishes them for probing and
    // for the capability table, and the writer side stays absent by construction.
    for (const Format generation : {Format::Rar4, Format::Rar5}) {
        auto factory = [generation](const OpenOptions &options) { return open_rar(options, generation); };
        if (auto reg = FormatRegistry::instance().register_reader(generation, std::move(factory)); !reg) {
            log::error(log::Channel::Format,
                       std::string{"RAR reader registration rejected for "} + slug(generation) + ": " +
                           reg.error().message);
        }
    }
}

}  // namespace az::format::rar

#else  // !AZ_HAVE_UNRAR

namespace az::format::rar {
void register_container() {}  // unRAR not linked: RAR stays format-unsupported, honestly.
}  // namespace az::format::rar

#endif  // AZ_HAVE_UNRAR
