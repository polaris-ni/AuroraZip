/// @file src/core/io/tempdir.cpp
/// @brief Task temp directories, orphan sweep, space pre-flight, secure wipe (01 §6).

#include "az/io/tempdir.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "az/io/path.h"
#include "az/io/stream.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace az::io {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t AURORA_K_WIPE_BYTES = std::size_t{1024} * 1024;
constexpr const char *AURORA_K_LOCK_NAME = "lock";

auto lock_path(const std::string &dir) -> std::string {
    return dir + "/" + AURORA_K_LOCK_NAME;
}

#ifdef _WIN32
auto widen(const std::string &text) -> std::wstring {
    if (text.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), wide.data(), needed);
    return wide;
}

/// @brief Open the lock file denying every other share: success means nobody holds it.
auto probe_lock(const std::string &path) -> void * {
    const std::wstring wide = widen(extended(path));
    if (wide.empty()) {
        return nullptr;
    }
    HANDLE handle = ::CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
    return handle == INVALID_HANDLE_VALUE ? nullptr : handle;
}
#else
auto probe_lock(const std::string &path) -> int {
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0644);
    if (fd < 0) {
        return -1;
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}
#endif

void release_lock(
#ifdef _WIN32
    void *handle
#else
    int fd
#endif
) {
#ifdef _WIN32
    if (handle != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(handle));
    }
#else
    if (fd >= 0) {
        (void)::flock(fd, LOCK_UN);
        ::close(fd);
    }
#endif
}

auto is_file(const fs::path &path) -> bool {
    std::error_code ec;
    return fs::is_regular_file(path, ec);
}

}  // namespace

auto temp_root() -> std::string {
#ifdef _WIN32
    const DWORD needed = ::GetTempPathW(0, nullptr);
    if (needed > 0) {
        std::wstring buffer(needed + 1, L'\0');
        const DWORD got = ::GetTempPathW(static_cast<DWORD>(buffer.size()), buffer.data());
        if (got > 0) {
            buffer.resize(got);
            const int utf8 = ::WideCharToMultiByte(CP_UTF8, 0, buffer.c_str(), static_cast<int>(buffer.size()), nullptr, 0,
                                                   nullptr, nullptr);
            if (utf8 > 0) {
                std::string out(static_cast<std::size_t>(utf8), '\0');
                ::WideCharToMultiByte(CP_UTF8, 0, buffer.c_str(), static_cast<int>(buffer.size()), out.data(), utf8,
                                      nullptr, nullptr);
                return out + "AuroraZip";
            }
        }
    }
    return "AuroraZip";
#else
    const char *base = std::getenv("TMPDIR");
    if (base == nullptr || base[0] == '\0') {
        base = "/tmp";
    }
    return std::string(base) + "/aurora-zip";
#endif
}

TempDir::~TempDir() {
    release_lock(lock_);
#ifdef _WIN32
    lock_ = nullptr;
#else
    lock_ = -1;
#endif
    if (!remove_) {
        return;
    }
    // A destructor runs on the way out of a failure path; it must not throw on top of the
    // error being unwound (bugprone-exception-escape).
    try {
        std::error_code ec;
        if (wipe_) {
            for (const auto &entry : fs::recursive_directory_iterator(to_path(path_), ec)) {
                if (is_file(entry.path())) {
                    wipe_file(to_utf8(entry.path()));
                }
                ec.clear();
            }
        }
        fs::remove_all(to_path(path_), ec);
    } catch (...) {
        // Leaving the scratch directory behind is the safe failure; there is nothing a
        // destructor can report at this point.
        return;
    }
}

auto TempDir::create(const std::string &root, std::uint64_t task_id) -> Result<std::unique_ptr<TempDir>> {
    std::error_code ec;
    fs::create_directories(to_path(root), ec);
    if (ec) {
        return Result<std::unique_ptr<TempDir>>::failure(make_error(
            AzErrorCode::IoDiskFull, "io: cannot create the temp root \"" + root + "\"", "check %TEMP% permissions"));
    }
    std::unique_ptr<TempDir> handle(new TempDir(root + "/" + std::to_string(task_id)));
    fs::create_directories(to_path(handle->path_), ec);
    if (ec) {
        return Result<std::unique_ptr<TempDir>>::failure(make_error(
            AzErrorCode::IoDiskFull, "io: cannot create \"" + handle->path_ + "\"", "check free space and permissions"));
    }
    handle->lock_ = probe_lock(lock_path(handle->path_));
#ifdef _WIN32
    const bool acquired = handle->lock_ != nullptr;
#else
    const bool acquired = handle->lock_ >= 0;
#endif
    if (!acquired) {
        return Result<std::unique_ptr<TempDir>>::failure(make_error(
            AzErrorCode::JobspecInvalid, "io: temp directory \"" + handle->path_ + "\" is in use",
            "another task with the same id is running"));
    }
    return Result<std::unique_ptr<TempDir>>::success(std::move(handle));
}

auto sweep_orphans(const std::string &root) -> std::size_t {
    if (!fs::is_directory(to_path(root))) {
        return 0;
    }
    std::size_t removed = 0;
    std::error_code ec;
    std::vector<fs::path> candidates;
    for (const auto &entry : fs::directory_iterator(to_path(root), ec)) {
        candidates.push_back(entry.path());
        ec.clear();
    }
    for (const auto &dir : candidates) {
        if (!fs::is_directory(dir)) {
            continue;
        }
        const std::string path = to_utf8(dir);
        const std::string lock = lock_path(path);
#ifdef _WIN32
        // A directory without a lock file never took one (crash between mkdir and lock).
        const bool has_lock = is_file(to_path(lock));
        void *handle = probe_lock(lock);
        const bool stale = has_lock ? handle != nullptr : true;
        if (handle != nullptr) {
            release_lock(handle);
        }
#else
        const bool has_lock = is_file(to_path(lock));
        int fd = has_lock ? probe_lock(lock) : -1;
        const bool stale = !has_lock || fd >= 0;
        if (fd >= 0) {
            release_lock(fd);
        }
#endif
        if (!stale) {
            continue;  // a live task holds the lock
        }
        std::error_code drop;
        if (fs::remove_all(dir, drop) > 0) {
            ++removed;
        }
    }
    return removed;
}

auto ensure_space(const std::string &dir, std::uint64_t needed_bytes) -> Result<void> {
    std::error_code ec;
    const fs::space_info space = fs::space(to_path(dir), ec);
    if (ec) {
        return Result<void>::failure(
            make_error(AzErrorCode::IoDiskFull, "io: cannot read the free space of \"" + dir + "\"",
                       "check that the destination directory exists"));
    }
    if (needed_bytes > static_cast<std::uint64_t>(space.available)) {
        return Result<void>::failure(make_error(
            AzErrorCode::IoDiskFull,
            "io: \"" + dir + "\" needs " + std::to_string(needed_bytes) + " bytes but only " +
                std::to_string(space.available) + " are free",
            "free space or choose another destination"));
    }
    return Result<void>::success();
}

void wipe_file(const std::string &path) {
    std::FILE *file = open_for_update(path);
    if (file == nullptr) {
        std::error_code ec;
        fs::remove(to_path(path), ec);
        return;
    }
    std::error_code ec;
    const auto size = fs::file_size(to_path(path), ec);
    std::vector<char> zeros(AURORA_K_WIPE_BYTES, '\0');
    std::uint64_t left = ec ? 0 : static_cast<std::uint64_t>(size);
    while (left > 0) {
        const std::size_t chunk = static_cast<std::size_t>(std::min<std::uint64_t>(left, zeros.size()));
        if (std::fwrite(zeros.data(), 1, chunk, file) != chunk) {
            break;
        }
        left -= chunk;
    }
    (void)std::fflush(file);
    std::fclose(file);
    fs::remove(to_path(path), ec);
}

}  // namespace az::io
