/// @file src/gui/task_model.h
/// @brief Task-centre display model: sliding speed/ETA and row formatting
///        (codespec/specification/03-gui.md §5, FR-GUI-05).
///
/// Pure data: no aurora and no azapi dependency, so the arithmetic is unit
/// tested without a GUI.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace azgui {

/// @brief One task's lifecycle as the dock presents it.
enum class TaskPhase : std::uint8_t {
  Queued = 0,
  Running,
  Paused,
  Cancelling,
  Succeeded,
  Failed,
  Cancelled,
};

/// @brief Progress snapshot derived from samples.
struct ProgressInfo {
  double done = 0.0;          ///< completed work (bytes when the engine says so)
  double total = 0.0;         ///< denominator; <= 0 means unknown
  double speed = 0.0;         ///< sliding average, work units per second
  bool known = false;         ///< total > 0, so a percentage can be drawn
  double fraction = 0.0;      ///< 0..1 when known, else 0
  int eta_seconds = -1;       ///< -1 when unknown
};

/// @brief Sliding-window speed and ETA for one running task.
///
/// Samples are timestamped by the caller so the arithmetic is deterministic in
/// tests. A window of 8 samples keeps the readout steady without lagging a
/// whole task behind; a backwards jump (a new entry or a reset counter) starts
/// a fresh window instead of producing negative speed.
class ProgressTracker {
public:
  /// @brief Construct with a bounded sample window.
  /// @param capacity Maximum retained samples (0 is normalised to 1).
  explicit ProgressTracker(std::size_t capacity = 8);

  /// @brief Drop all samples and the last speed.
  void reset();

  /// @brief Add one observation.
  /// @param done Completed work at this instant.
  /// @param total Denominator at this instant; <= 0 means unknown.
  /// @param now_seconds Monotonic seconds from any fixed origin.
  void sample(double done, double total, double now_seconds);

  /// @brief Current derived values.
  /// @return Snapshot with speed/ETA; ETA is -1 when it cannot be estimated.
  [[nodiscard]] auto info() const -> ProgressInfo;

private:
  std::size_t capacity_;
  std::vector<double> times_;
  std::vector<double> done_;
  double total_ = 0.0;
  double last_speed_ = 0.0;
};

/// @brief One per-entry error or warning kept for the report panel.
struct FailureItem {
  std::string entry;   ///< archive entry or destination path
  int code = 0;        ///< az_error_code value (0 = unknown)
  std::string message; ///< engine detail (ASCII-safe)
  bool warning = false; ///< true for AZ_EVENT_WARNING, false for AZ_EVENT_ERROR
};

/// @brief Zero-loss aggregator behind the task report panel (FR-EXT-10).
///
/// Every error/warning event is appended in arrival order; nothing is deduplicated
/// or capped, so a 1000-entry batch keeps 1000 rows. The panel and the exported
/// log both read this one vector.
class FailureAggregator {
public:
  /// @brief Append one per-entry error.
  /// @param entry Entry/path context.
  /// @param code az_error_code value.
  /// @param message Engine detail.
  void add_error(std::string entry, int code, std::string message);

  /// @brief Append one per-entry warning.
  /// @param entry Entry/path context.
  /// @param code az_error_code value.
  /// @param message Engine detail.
  void add_warning(std::string entry, int code, std::string message);

  /// @brief Record one successfully written entry.
  void note_success();

  /// @brief Drop all rows and counters.
  void clear();

  /// @brief All retained rows in arrival order.
  [[nodiscard]] auto items() const -> const std::vector<FailureItem> &;

  /// @brief Number of retained errors.
  [[nodiscard]] auto error_count() const -> std::size_t;

  /// @brief Number of retained warnings.
  [[nodiscard]] auto warning_count() const -> std::size_t;

  /// @brief Number of entries the engine reported as written.
  [[nodiscard]] auto succeeded() const -> std::uint64_t;

  /// @brief Overwrite the success counter (sink snapshot hand-off).
  /// @param value Episodes/files the engine finished.
  void set_succeeded(std::uint64_t value);

  /// @brief Whether the task ended with at least one error.
  [[nodiscard]] auto partial() const -> bool;

  /// @brief Render the rows as a plain-text diagnostic log.
  /// @param header First line (task title / archive path).
  /// @return UTF-8 text; one row per line, errors and warnings tagged.
  [[nodiscard]] auto export_text(const std::string &header) const -> std::string;

private:
  std::vector<FailureItem> items_;
  std::uint64_t succeeded_ = 0;
};

/// @brief Percentage for the progress bar: 0..100 when known, -1 otherwise.
/// @param info Snapshot.
/// @return Rounded percentage or -1 for indeterminate.
[[nodiscard]] auto progress_percent(const ProgressInfo &info) -> int;

/// @brief Human byte count using binary units (B / KiB / MiB / GiB).
/// @param bytes Byte count; negative values clamp to 0.
/// @return Compact ASCII string, e.g. `18.4 MiB`.
[[nodiscard]] auto format_bytes(double bytes) -> std::string;

/// @brief Human duration as `m:ss` or `h:mm:ss`.
/// @param seconds Remaining seconds; negative returns an empty string.
/// @return Compact ASCII string, e.g. `0:41`.
[[nodiscard]] auto format_eta(int seconds) -> std::string;

/// @brief Localised-free phase label used by the dock (ASCII literal).
/// @param phase Lifecycle value.
/// @return Stable English label (`Running`, `Queued`, ...).
[[nodiscard]] auto task_phase_label(TaskPhase phase) -> const char *;

/// @brief Whether the dock offers Pause (running) or Resume (paused).
/// @param phase Lifecycle value.
/// @return true for Running/Paused.
[[nodiscard]] auto task_can_pause(TaskPhase phase) -> bool;

/// @brief Whether the dock offers Cancel (queued/running/paused/cancelling).
/// @param phase Lifecycle value.
/// @return true while the task is not terminal.
[[nodiscard]] auto task_can_cancel(TaskPhase phase) -> bool;

} // namespace azgui
