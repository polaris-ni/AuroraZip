#pragma once

/// @file src/core/task/atomic_file.h
/// @brief Sibling temporary file + atomic swap shared by convert and merge.
///
/// Both actions write a complete archive (or a complete single-volume stream) before
/// the user-visible output appears. The temporary sits in the same directory so the
/// final `MoveFileExW`/`rename` is a metadata operation, never a copy.

#include <atomic>
#include <cstdio>
#include <string>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "az/error.h"
#include "az/io/path.h"

namespace az::task::detail {

/// @brief Sibling temporary path; same directory as @p target.
/// @param target User-visible output path.
/// @return UTF-8 temporary path.
inline auto temp_path_for(const std::string &target) -> std::string {
    static std::atomic<unsigned> counter{0};
#ifdef _WIN32
    const long pid = static_cast<long>(::GetCurrentProcessId());
#else
    const long pid = static_cast<long>(::getpid());
#endif
    return target + ".tmp-" + std::to_string(pid) + "-" + std::to_string(counter.fetch_add(1));
}

/// @brief Removes the temporary unless the swap succeeded.
class TempFile {
  public:
    TempFile(const TempFile &) = delete;
    auto operator=(const TempFile &) -> TempFile & = delete;
    TempFile(TempFile &&) = delete;
    auto operator=(TempFile &&) -> TempFile & = delete;

    explicit TempFile(std::string path) : path_(std::move(path)) {}

    ~TempFile() {
        if (armed_) {
            std::remove(path_.c_str());
        }
    }

    /// @brief Keep the file after a successful swap.
    void release() noexcept { armed_ = false; }

  private:
    std::string path_;
    bool armed_ = true;
};

/// @brief Atomically replace @p target with @p source on the same volume.
/// @param source Completed temporary file.
/// @param target Final output path.
/// @return Result, IoDiskFull when the swap fails.
inline auto replace_file(const std::string &source, const std::string &target) -> Result<void> {
#ifdef _WIN32
    const std::wstring from = io::to_path(source).wstring();
    const std::wstring to = io::to_path(target).wstring();
    if (from.empty() || to.empty() ||
        ::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        return Result<void>::failure(make_error(AzErrorCode::IoDiskFull,
                                                "cannot replace \"" + target + "\" (win32 " +
                                                    std::to_string(::GetLastError()) + ")",
                                                "check the target directory and file locks"));
    }
    return Result<void>::success();
#else
    if (std::rename(source.c_str(), target.c_str()) != 0) {
        return Result<void>::failure(make_error(AzErrorCode::IoDiskFull, "cannot replace \"" + target + "\"",
                                                "check the directory permissions"));
    }
    return Result<void>::success();
#endif
}

}  // namespace az::task::detail
