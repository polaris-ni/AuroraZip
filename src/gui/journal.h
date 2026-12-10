/// @file src/gui/journal.h
/// @brief Crash-recovery journal for submitted tasks (FR-GUI-11, 03-gui §8).
///
/// One small text file per live task under `%LOCALAPPDATA%/AuroraZip/journal`:
/// a fixed marker line, the human title, then the serialized JobSpec. The JSON
/// never contains a password (invariant I-4), so recovery re-prompts. Files are
/// removed on terminal state and consumed at the next start.

#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace azgui::journal {

/// @brief One journal file read back at start-up.
struct Record {
  std::filesystem::path file;  ///< full path of the `.azj` file
  std::string title;           ///< task title as the dock shows it
  std::string json;            ///< serialized JobSpec (password-free)
};

/// @brief Directory holding journal files (created on demand by `write`).
/// @return `%LOCALAPPDATA%/AuroraZip/journal`, or a temp fallback when unset.
[[nodiscard]] auto default_dir() -> std::filesystem::path;

/// @brief Persist one submitted task before its worker starts.
/// @param dir Journal directory.
/// @param key Unique key (timestamp + in-session task id).
/// @param title Task title (newlines are flattened).
/// @param json Serialized JobSpec.
/// @return true when the file was written atomically.
auto write(const std::filesystem::path &dir, const std::string &key,
           const std::string &title, const std::string &json) -> bool;

/// @brief Read every parseable record, newest first.
/// @param dir Journal directory; a missing directory yields an empty list.
/// @return Records whose marker and JSON look valid.
[[nodiscard]] auto scan(const std::filesystem::path &dir) -> std::vector<Record>;

/// @brief Delete one record file (missing file is not an error).
/// @param file Record path.
auto erase(const std::filesystem::path &file) -> bool;

/// @brief Delete every journal file in the directory (graceful shutdown).
/// @param dir Journal directory.
void erase_all(const std::filesystem::path &dir);

} // namespace azgui::journal
