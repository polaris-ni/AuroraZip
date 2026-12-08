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
