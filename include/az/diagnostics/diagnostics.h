#pragma once

/// @file az/diagnostics/diagnostics.h
/// @brief Crash-report and anonymous-usage diagnostics (ARCH §6, FR-DEP-06).
///
/// Independent `diagnostics` module; compiled out entirely with
/// `AZ_ENABLE_DIAGNOSTICS=OFF`, in which case every entry point below is a
/// no-op and the binary takes no dbghelp dependency.
///
/// Privacy contract (FR-DEP-06/08, SRS §6.4):
/// - Crash minidumps stay on disk locally (`<dump_dir>`); nothing is uploaded.
/// - Usage records are anonymous event tags only — no file contents, no paths,
///   no free-form text. `record_usage` rejects any tag containing path
///   separators or characters outside `[A-Za-z0-9._-]`.
/// - Usage recording is disabled until the user opts in at runtime
///   (`set_usage_enabled(true)`, wired to the `advanced.telemetry` setting).
/// - The module performs no network I/O at all (FR-DEP-08).

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace az::diagnostics {

/// @brief Install the Windows unhandled-exception crash handler.
///
/// Subsequent unhandled exceptions write a minidump named
/// `aurorazip-<yyyymmdd-hhmmss>.dmp` under @p dump_dir (created if missing).
/// Only the newest @p keep_dumps dumps are retained; older ones are deleted.
/// The handler terminates the process after writing the dump, so crashes stay
/// one-shot and dumps cannot pile up within a single run.
/// @param dump_dir Directory for minidumps (create if missing).
/// @param keep_dumps Maximum retained dumps (clamped to >= 1).
/// @return True when the handler was installed (false: disabled at compile
///         time, directory creation failed, or a handler is already set).
[[nodiscard]] auto install_crash_handler(const std::filesystem::path &dump_dir,
                                         std::size_t keep_dumps = 5) -> bool;

/// @brief Newest crash minidump under @p dump_dir, if any.
/// @param dump_dir Directory scanned (no creation).
/// @return Path of the newest `*.dmp`, or `std::nullopt` when none exists.
[[nodiscard]] auto last_crash_dump(const std::filesystem::path &dump_dir)
    -> std::optional<std::filesystem::path>;

/// @brief Enable or disable anonymous usage recording (default: disabled).
///
/// Mirrors the user-facing `advanced.telemetry` setting. When disabled,
/// `record_usage` drops events without touching the disk.
/// @param enabled True to append future events to the usage log.
auto set_usage_enabled(bool enabled) -> void;

/// @brief Whether usage recording is currently enabled.
[[nodiscard]] auto usage_enabled() -> bool;

/// @brief Record one anonymous usage event (JSON line appended to @p log_file).
///
/// The tag must be a bare event identifier (`[A-Za-z0-9._-]` only, no path
/// separators) — anything else is rejected and returns false without writing.
/// Each line carries a UTC timestamp and the tag; nothing else is collected.
/// @param log_file Target JSON-Lines file (created on first event; parent
///                 directory must exist).
/// @param event    Bare event tag, e.g. `"task.extract.ok"`.
/// @return True when the event was written (false: disabled, rejected tag,
///         or I/O failure).
[[nodiscard]] auto record_usage(const std::filesystem::path &log_file,
                                std::string_view event) -> bool;

}  // namespace az::diagnostics
