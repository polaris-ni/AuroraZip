#pragma once

/// @file az/logger.h
/// @brief Engine log channels (codespec/ARCHITECTURE.md §6).
///
/// Levels plus named channels (`format` / `task` / `crypto`) so a CLI run can tee a
/// file sink (`--log=<file>`) while the GUI keeps a rolling sink of its own. The
/// logger is engine-side only: no front-end includes it for rendering, and it never
/// pulls a UI dependency (invariant I-1).
///
/// Type-enforced redaction (invariant I-4, 05 §4): passwords are a distinct
/// `SecureBuffer` type in this engine. Every logging entry point here takes only
/// plain strings, and the overloads that would accept a secret are **deleted**, so
/// "password reaches the log" is a compile error rather than a string-masking
/// convention. Callers that genuinely need to mention a password log the *fact*
/// ("password rejected") via `Channel::Crypto`, never the bytes.

#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "az/crypto/password.h"
#include "az/error.h"

namespace az {

namespace log {

/// @brief Severity, ordered; the logger filters on `min_level`.
enum class Level : int {
    Debug = 0,  ///< internal detail, off by default
    Info = 1,   ///< normal milestones
    Warn = 2,   ///< degraded but continuing
    Error = 3,  ///< failure that will surface to the user
};

/// @brief Log channel (ARCHITECTURE.md §6: format/task/crypto).
enum class Channel : int {
    Format = 0,  ///< container parsing, registry, probe
    Task = 1,    ///< scheduling, progress, cancel, restore
    Crypto = 2,  ///< encryption, password lifecycle (facts only)
};

/// @brief Stable slug for a level ("debug"/"info"/"warn"/"error").
/// @param level Severity to name.
/// @return Lowercase slug; never null.
const char *to_slug(Level level) noexcept;

/// @brief Stable slug for a channel ("format"/"task"/"crypto").
/// @param channel Channel to name.
/// @return Lowercase slug; never null.
const char *to_slug(Channel channel) noexcept;

/// @brief One formatted log record handed to sinks.
struct Record {
    Level level = Level::Info;
    Channel channel = Channel::Task;
    uint64_t task_id = 0;         ///< owning task, 0 when outside a task
    std::string message;          ///< already-safe text (ASCII source per invariant I-6)
    std::string item;             ///< path/entry context, empty when not applicable
    std::string timestamp;        ///< ISO-8601 UTC, filled by the logger
};

/// @brief Sink callback; receives fully-formed records on the writing thread.
using Sink = std::function<void(const Record &)>;

/// @brief Process-wide logger with a mutex-guarded sink list.
///
/// Safe to call from any engine worker thread. Sink callbacks run outside the
/// registry lock, so a slow file write cannot block `add_sink`/`remove_sink`.
class Logger {
  public:
    /// @brief Process singleton.
    /// @return The one logger; alive for the whole process.
    static auto instance() -> Logger &;

    /// @brief Register a sink.
    /// @param fn Callback invoked for every record that passes the filters.
    /// @return Handle token for later removal.
    auto add_sink(Sink fn) -> uint64_t;

    /// @brief Unregister a sink by token (no-op for an unknown token).
    /// @param token Handle from `add_sink`.
    void remove_sink(uint64_t token);

    /// @brief Raise the severity floor.
    /// @param level Records below this level are dropped before formatting.
    void set_min_level(Level level) noexcept;

    /// @brief Read the severity floor.
    /// @return Current minimum level.
    [[nodiscard]] auto min_level() const noexcept -> Level;

    /// @brief Toggle a channel on or off.
    /// @param channel Channel to change.
    /// @param enabled Whether records for it should pass.
    void set_channel_enabled(Channel channel, bool enabled) noexcept;

    /// @brief Query a channel toggle.
    /// @param channel Channel to test.
    /// @return true when the channel is enabled.
    [[nodiscard]] auto channel_enabled(Channel channel) const noexcept -> bool;

    /// @brief Whether anything would be emitted for this pair (guards expensive args).
    /// @param level Severity of the intended record.
    /// @param channel Channel of the intended record.
    /// @return true when a record would reach the sinks.
    [[nodiscard]] auto enabled(Level level, Channel channel) const noexcept -> bool;

    /// @brief Emit a record.
    /// @param level Severity.
    /// @param channel Channel.
    /// @param message Safe text.
    /// @param task_id Task the record belongs to.
    /// @param item Path/entry context, may be empty.
    void write(Level level, Channel channel, std::string message, uint64_t task_id = 0, std::string item = {});

    /// @brief Emit from a structured Error (code slug included in the text).
    /// @param err Error to describe.
    /// @param channel Channel that detected it.
    /// @param task_id Task context.
    /// @param level Severity, defaults to Error.
    void write_error(const Error &err, Channel channel, uint64_t task_id = 0, Level level = Level::Error);

    /// @brief Drop all sinks and reset filters (tests only).
    void reset();

    /// @brief Deleted: a secret must never reach a record.
    void write(Level, Channel, const SecureBuffer &, uint64_t = 0, std::string = {}) = delete;

  private:
    Logger() = default;

    struct SinkEntry {
        uint64_t token;
        Sink fn;
    };

    mutable std::mutex mutex_;
    std::vector<SinkEntry> sinks_;
    uint64_t next_token_ = 1;
    Level min_level_ = Level::Info;
    bool channel_on_[3] = {true, true, true};
};

/// @brief RAII file sink for `--log=<file>` (CLI) so the handle closes on scope exit.
///
/// Appends, flushing per record so a crashed run still leaves the trail behind. The
/// GUI's rolling 5x2 MB sink is a separate concern (ARCHITECTURE.md §6, TASK.md T5).
class ScopedFileSink {
  public:
    ScopedFileSink() = default;
    ~ScopedFileSink();
    ScopedFileSink(const ScopedFileSink &) = delete;
    auto operator=(const ScopedFileSink &) -> ScopedFileSink & = delete;
    ScopedFileSink(ScopedFileSink &&other) noexcept;
    auto operator=(ScopedFileSink &&other) noexcept -> ScopedFileSink &;

    /// @brief Open a file and attach it as a sink.
    /// @param path UTF-8 file path; parent directories are not created.
    /// @return Success, or IoDiskFull-class failure carrying the OS reason.
    [[nodiscard]] auto open(const std::string &path) -> Result<void>;

    /// @brief Detach the sink and close the file early.
    void close();

    /// @brief Whether the sink is attached.
    /// @return true when records are being written.
    [[nodiscard]] auto is_open() const noexcept -> bool { return token_ != 0; }

  private:
    void detach();

    std::shared_ptr<std::FILE> file_;
    uint64_t token_ = 0;
};

/// @brief Format a record the way sinks render it ("ts [level] [channel] msg").
/// @param record Populated record.
/// @return Single-line ASCII-safe text without the trailing newline.
[[nodiscard]] auto format(const Record &record) -> std::string;

/// @brief Current UTC timestamp in ISO-8601 with millisecond precision.
/// @return e.g. "2026-05-04T09:08:07.123Z".
[[nodiscard]] auto now_iso8601() -> std::string;

/// @brief Convenience: write to the singleton logger.
/// @param level Severity.
/// @param channel Channel.
/// @param message Safe text.
/// @param task_id Task context.
inline void info(Channel channel, std::string message, uint64_t task_id = 0) {
    Logger::instance().write(Level::Info, channel, std::move(message), task_id);
}

/// @brief Convenience: warning record.
/// @param channel Channel.
/// @param message Safe text.
/// @param task_id Task context.
inline void warn(Channel channel, std::string message, uint64_t task_id = 0) {
    Logger::instance().write(Level::Warn, channel, std::move(message), task_id);
}

/// @brief Convenience: debug record.
/// @param channel Channel.
/// @param message Safe text.
/// @param task_id Task context.
inline void debug(Channel channel, std::string message, uint64_t task_id = 0) {
    Logger::instance().write(Level::Debug, channel, std::move(message), task_id);
}

/// @brief Convenience: error record.
/// @param channel Channel.
/// @param message Safe text.
/// @param task_id Task context.
inline void error(Channel channel, std::string message, uint64_t task_id = 0) {
    Logger::instance().write(Level::Error, channel, std::move(message), task_id);
}

}  // namespace log
}  // namespace az
