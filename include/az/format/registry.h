#pragma once

/// @file az/format/registry.h
/// @brief Format registry with reader/writer factories (codespec/specification/01 §2).
///
/// `probe()` in format.h classifies bytes; this registry turns a classification into a
/// live container object. Keeping the two separate means a format can advertise that it
/// is *readable* before any reader code exists, without the pipeline pretending to
/// support it: an unregistered format simply has no factory and the task layer reports
/// it instead of crashing.
///
/// RAR ban is enforced here, not by convention (01 §2, 05 §1, AGENTS.md rule 7): the
/// capability table is the single source of truth for `can_create`, and a writer
/// registration for any format whose caps say otherwise is *rejected at registration*.
/// So "can create RAR" is unreachable unless someone also edits the frozen caps table
/// and the SPEC row it mirrors -- a reviewer-visible change, not a silent one.

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "az/error.h"
#include "az/format/archive.h"
#include "az/format/format.h"

namespace az::format {

/// @brief Where to open an archive from.
///
/// The io layer (TASK.md T1.13) will add volume sets and cloud placeholders; today a
/// reader opens one path. Kept as a struct so the factory signature never has to change.
struct OpenOptions {
    std::string path;      ///< UTF-8 archive path
    bool expect_volumes = false;  ///< caller knows this is a split set (.001/.z01)
    /// Rebuild the index from entry headers when the container's own directory cannot be
    /// read. Only the repair tool sets this (FR-TOOL-04); ordinary readers keep failing
    /// loudly on a damaged trailer instead of silently presenting a scanned listing.
    bool recover_index = false;
    /// Password for containers whose *header* is encrypted, null when none is supplied.
    ///
    /// Header-encrypted 7z archives (`-mhe=on`) hide names and sizes, so the password is
    /// needed at open time, before `list()` can answer. Payload-only encryption stays
    /// lazy: `open_entry` receives the password and decrypts then (05 §4).
    PasswordRef password = nullptr;
};

/// @brief Factory that opens a container for reading.
using ReaderFactory = std::function<auto(const OpenOptions &) -> Result<std::unique_ptr<IArchiveReader>>>;

/// @brief Factory that starts a container for writing.
using WriterFactory = std::function<auto(const std::string &path, const CreateOptions &) -> Result<std::unique_ptr<IArchiveWriter>>>;

/// @brief Process-wide container registry.
class FormatRegistry {
  public:
    /// @brief The shared instance.
    /// @return Singleton reference.
    static auto instance() -> FormatRegistry &;

    /// @brief Register a reader for a format.
    /// @param format Container to serve.
    /// @param factory Reader constructor.
    /// @return Success, or FormatUnsupported when the format cannot extract at all
    ///         (so a caps/registry mismatch is caught at startup, not at runtime).
    [[nodiscard]] auto register_reader(Format format, ReaderFactory factory) -> Result<void>;

    /// @brief Register a writer for a format.
    /// @param format Container to serve.
    /// @param factory Writer constructor.
    /// @return Success, or FormatUnsupported when caps forbid creation -- this is the
    ///         structural RAR gate: passing a working RAR writer here still fails.
    [[nodiscard]] auto register_writer(Format format, WriterFactory factory) -> Result<void>;

    /// @brief Whether a reader exists.
    /// @param format Container to test.
    /// @return true when `open_reader` can produce an object.
    [[nodiscard]] auto has_reader(Format format) const -> bool;

    /// @brief Whether a writer exists.
    /// @param format Container to test.
    /// @return true when `create_writer` can produce an object.
    [[nodiscard]] auto has_writer(Format format) const -> bool;

    /// @brief Open an archive for reading.
    /// @param format Container, usually from `probe()`.
    /// @param options Path and volume expectation.
    /// @return Reader, FormatUnsupported for an unregistered container, or
    ///         EngineNotImplemented when caps deny extraction.
    [[nodiscard]] auto open_reader(Format format, const OpenOptions &options) const
        -> Result<std::unique_ptr<IArchiveReader>>;

    /// @brief Start an archive for writing.
    /// @param format Container to create.
    /// @param path Target archive path.
    /// @param options Creation settings.
    /// @return Writer, or FormatUnsupported when no writer is registered (RAR4/Rar5
    ///         always land here -- 01 §2 structural ban).
    [[nodiscard]] auto create_writer(Format format, const std::string &path, const CreateOptions &options) const
        -> Result<std::unique_ptr<IArchiveWriter>>;

    /// @brief Slugs of formats with a reader.
    /// @return Sorted list for `--info` and capability reporting.
    [[nodiscard]] auto readable_formats() const -> std::vector<std::string>;

    /// @brief Slugs of formats with a writer.
    /// @return Sorted list; never contains rar/rar5 (asserted by tests).
    [[nodiscard]] auto writable_formats() const -> std::vector<std::string>;

    /// @brief Drop all factories and reset to the built-in set (tests only).
    void reset();

  private:
    FormatRegistry() = default;

    mutable std::mutex mutex_;
    std::vector<std::pair<Format, ReaderFactory>> readers_;
    std::vector<std::pair<Format, WriterFactory>> writers_;
};

/// @brief Install reader/writer factories compiled into this build.
///
/// Idempotent. Containers arrive with TASK.md T1.3-T1.7; until then this registers
/// nothing, so the pipeline reports honestly that a format is unsupported rather than
/// half-working. Called from engine init and by tests.
void register_builtin_containers();

}  // namespace az::format
