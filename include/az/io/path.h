#pragma once

/// @file az/io/path.h
/// @brief Path handling for the I/O layer (01 §6/§8): UTF-8 <-> native, long paths, UNC,
///        cloud placeholders.
///
/// Every path in the engine is UTF-8 with '/' separators. This header is the single place
/// that turns one into something the operating system accepts, so the `\\?\` prefix, the
/// Windows ANSI code page and the UNC detection rules are written once instead of being
/// reintroduced by every container.

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>

namespace az::io {

/// @brief UTF-8 bytes to a filesystem path (no ANSI code page conversion).
/// @param utf8 UTF-8 text with '/' or '\' separators.
/// @return Native path.
[[nodiscard]] auto to_path(std::string_view utf8) -> std::filesystem::path;

/// @brief Filesystem path back to UTF-8 bytes.
/// @param path Native path.
/// @return UTF-8 text.
[[nodiscard]] auto to_utf8(const std::filesystem::path &path) -> std::string;

/// @brief Open a UTF-8 path with the C runtime, bypassing the Windows ANSI code page.
///
/// `std::fopen` receives the active ANSI code page on Windows, so a Chinese or emoji
/// archive name silently fails to open. Containers use this helper instead; POSIX
/// forwards to `std::fopen` after the extended-path transform.
/// @param utf8 Path text.
/// @param mode `"rb"`, `"wb"`, `"r+b"`, `"ab"`... as in `std::fopen`.
/// @return File handle, or null when it cannot be opened.
[[nodiscard]] auto fopen_utf8(std::string_view utf8, const char *mode) -> std::FILE *;

/// @brief Whether a path names a network (UNC) share.
///
/// On Windows `\\server\share\...` and `//server/share/...` are UNC; a POSIX path that
/// merely starts with `//` is implementation-defined, so only Windows reports true.
/// @param utf8 Path text.
/// @return true for a UNC path.
[[nodiscard]] auto is_unc(std::string_view utf8) -> bool;

/// @brief Whether the path needs the extended-length prefix on this platform.
/// @param utf8 Path text.
/// @return true when `extended()` would change it.
[[nodiscard]] auto needs_extended(std::string_view utf8) -> bool;

/// @brief Prefix a path for the extended-length API when the platform needs it.
///
/// Windows: paths longer than 248 characters (or with a trailing space/dot, which the
/// Win32 layer would silently trim) get `\\?\`; already-prefixed and relative paths are
/// left alone. POSIX: identity.
/// @param utf8 Path text.
/// @return Path text safe for the native file APIs.
[[nodiscard]] auto extended(std::string_view utf8) -> std::string;

/// @brief Cloud-provider placeholder state of a file (NFR-COM).
enum class Placeholder : std::uint8_t {
    No = 0,           ///< ordinary local file, or the host has no notion of placeholders
    Offline,          ///< dehydrated: reading it forces a download
    RecallOnDataAccess ///< hydration starts on first byte read, may stall for minutes
};

/// @brief Query whether a path is a dehydrated OneDrive/cloud placeholder.
/// @param utf8 Path text.
/// @return Placeholder state; `No` when the attributes cannot be read.
[[nodiscard]] auto placeholder_state(std::string_view utf8) -> Placeholder;

/// @brief Clamp a worker count for the volume the target lives on.
///
/// A network share serialises the write anyway, so asking for N workers only multiplies
/// latency (01 §6). Local paths return the request unchanged.
/// @param requested Requested worker count (0 = the caller's default).
/// @param path Target path.
/// @return Effective worker count.
[[nodiscard]] auto effective_threads(int requested, std::string_view path) -> int;

}  // namespace az::io
