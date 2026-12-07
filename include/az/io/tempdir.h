#pragma once

/// @file az/io/tempdir.h
/// @brief Task temporary directories, orphan sweep and space pre-flight (01 §6).
///
/// Every task that needs scratch space (joining volumes, encrypted intermediates) gets
/// `%TEMP%\AuroraZip\<taskid>\`, held by an exclusive lock file. A process that dies leaves
/// the directory behind but not a held lock, so the next start can tell an orphan from a
/// live task and remove only the orphan -- the rule the spec states and the reason the lock
/// exists at all.
///
/// Space pre-flight is a single check against the destination volume: the caller passes the
/// bytes it expects to write (output estimate plus the largest entry it will expand) and gets
/// `io-disk-full` before any work starts.

#include <cstdint>
#include <memory>
#include <string>

#include "az/error.h"

namespace az::io {

/// @brief Root of all task scratch space (`%TEMP%\AuroraZip`, `$TMPDIR/aurora-zip`).
/// @return UTF-8 directory path.
[[nodiscard]] auto temp_root() -> std::string;

/// @brief A task-scoped directory with an exclusive lock.
///
/// Destruction releases the lock and removes the directory tree; call `keep()` first when
/// the files must survive the object (debugging, crash reproduction).
class TempDir final {
  public:
    TempDir(const TempDir &) = delete;
    auto operator=(const TempDir &) -> TempDir & = delete;
    TempDir(TempDir &&) = delete;
    auto operator=(TempDir &&) -> TempDir & = delete;
    ~TempDir();

    /// @brief Create (or re-enter) `root/<task_id>` and take its lock.
    /// @param root Root directory; created when missing.
    /// @param task_id Task handle id (the directory name).
    /// @return Directory handle, or an I/O error.
    [[nodiscard]] static auto create(const std::string &root, std::uint64_t task_id)
        -> Result<std::unique_ptr<TempDir>>;

    /// @brief Directory path (UTF-8).
    /// @return Scratch directory.
    [[nodiscard]] auto path() const -> const std::string & { return path_; }

    /// @brief Overwrite every file with zeros, then remove the tree at destruction.
    ///
    /// The default subset of FR-SEC-07: encrypted tasks must not leave plaintext behind on
    /// disk, and a plain delete only unlinks the name.
    void wipe_on_destroy() { wipe_ = true; }

    /// @brief Leave the directory in place when this handle dies.
    void keep() { remove_ = false; }

  private:
    TempDir(std::string path) : path_(std::move(path)) {}

    std::string path_;
    bool wipe_ = false;
    bool remove_ = true;
#ifdef _WIN32
    void *lock_ = nullptr;  ///< HANDLE of the lock file
#else
    int lock_ = -1;         ///< fd of the lock file
#endif
};

/// @brief Remove task directories whose lock is not held.
///
/// Called once at engine start. A directory without a lock file is an orphan too (a crash
/// between mkdir and lock). Directories that cannot be probed are left alone: deleting a
/// live task's scratch space is worse than leaving garbage.
///
/// @param root Root directory (missing root = nothing to do).
/// @return Number of directories removed.
[[nodiscard]] auto sweep_orphans(const std::string &root) -> std::size_t;

/// @brief Fail early when the destination volume cannot hold the expected output.
/// @param dir Destination directory (must exist).
/// @param needed_bytes Expected bytes to be written.
/// @return Success, or IoDiskFull naming the shortfall.
[[nodiscard]] auto ensure_space(const std::string &dir, std::uint64_t needed_bytes) -> Result<void>;

/// @brief Overwrite one file with zeros, then remove it.
/// @param path File to destroy.
void wipe_file(const std::string &path);

}  // namespace az::io
