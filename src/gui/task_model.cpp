/// @file src/gui/task_model.cpp
/// @brief Task-centre arithmetic and formatting (03-gui.md §5, FR-GUI-05).

#include "gui/task_model.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace azgui {

ProgressTracker::ProgressTracker(std::size_t capacity)
    : capacity_(capacity == 0 ? 1 : capacity) {}

void ProgressTracker::reset() {
  times_.clear();
  done_.clear();
  total_ = 0.0;
  last_speed_ = 0.0;
}

void ProgressTracker::sample(double done, double total, double now_seconds) {
  // A backwards done means the engine started a new entry or reset its
  // counter; keeping the old baseline would fabricate a negative speed.
  if (!done_.empty() && done < done_.back()) {
    reset();
  }
  if (done_.empty()) {
    times_.push_back(now_seconds);
    done_.push_back(done);
  } else {
    const double dt = now_seconds - times_.back();
    if (dt > 0.0) {
      const double delta = done - done_.back();
      const double instant = delta > 0.0 ? delta / dt : 0.0;
      // Blend one new observation into the window average by recomputing it
      // from the retained endpoints; a single short frame cannot spike the
      // readout for long.
      times_.push_back(now_seconds);
      done_.push_back(done);
      if (times_.size() > capacity_) {
        times_.erase(times_.begin());
        done_.erase(done_.begin());
      }
      const double span = times_.back() - times_.front();
      last_speed_ = span > 0.0 ? (done_.back() - done_.front()) / span
                               : instant;
    } else {
      // Same timestamp: keep the newest value, no speed update.
      done_.back() = done;
    }
  }
  total_ = total;
  if (!done_.empty() && times_.size() > 1) {
    const double span = times_.back() - times_.front();
    if (span > 0.0) {
      last_speed_ = std::max(0.0, (done_.back() - done_.front()) / span);
    }
  }
}

auto ProgressTracker::info() const -> ProgressInfo {
  ProgressInfo out;
  out.done = done_.empty() ? 0.0 : done_.back();
  out.total = total_;
  out.speed = last_speed_;
  out.known = total_ > 0.0;
  if (out.known) {
    out.fraction = std::clamp(out.done / total_, 0.0, 1.0);
  }
  if (out.known && out.done >= total_) {
    out.eta_seconds = 0;
  } else if (out.known && out.speed > 0.5) {
    const double remaining = (total_ - out.done) / out.speed;
    if (remaining < 359999.0) {
      out.eta_seconds = static_cast<int>(std::ceil(remaining));
    }
  }
  return out;
}

auto progress_percent(const ProgressInfo &info) -> int {
  if (!info.known) {
    return -1;
  }
  return static_cast<int>(std::lround(info.fraction * 100.0));
}

auto format_bytes(double bytes) -> std::string {
  constexpr double kKib = 1024.0;
  constexpr double kMib = kKib * 1024.0;
  constexpr double kGib = kMib * 1024.0;
  if (!(bytes > 0.0)) {
    return "0 B";
  }
  char buffer[32] = {};
  if (bytes >= kGib) {
    std::snprintf(buffer, sizeof(buffer), "%.1f GiB", bytes / kGib);
  } else if (bytes >= kMib) {
    std::snprintf(buffer, sizeof(buffer), "%.1f MiB", bytes / kMib);
  } else if (bytes >= kKib) {
    std::snprintf(buffer, sizeof(buffer), "%.1f KiB", bytes / kKib);
  } else {
    std::snprintf(buffer, sizeof(buffer), "%.0f B", bytes);
  }
  return buffer;
}

auto format_eta(int seconds) -> std::string {
  if (seconds < 0) {
    return {};
  }
  char buffer[32] = {};
  if (seconds >= 3600) {
    const int h = seconds / 3600;
    const int m = (seconds % 3600) / 60;
    const int s = seconds % 60;
    std::snprintf(buffer, sizeof(buffer), "%d:%02d:%02d", h, m, s);
  } else {
    const int m = seconds / 60;
    const int s = seconds % 60;
    std::snprintf(buffer, sizeof(buffer), "%d:%02d", m, s);
  }
  return buffer;
}

auto task_phase_label(TaskPhase phase) -> const char * {
  switch (phase) {
  case TaskPhase::Queued:
    return "Queued";
  case TaskPhase::Running:
    return "Running";
  case TaskPhase::Paused:
    return "Paused";
  case TaskPhase::Cancelling:
    return "Cancelling";
  case TaskPhase::Succeeded:
    return "Done";
  case TaskPhase::Failed:
    return "Failed";
  case TaskPhase::Cancelled:
    return "Cancelled";
  }
  return "Unknown";
}

auto task_can_pause(TaskPhase phase) -> bool {
  return phase == TaskPhase::Running || phase == TaskPhase::Paused;
}

auto task_can_cancel(TaskPhase phase) -> bool {
  return phase == TaskPhase::Queued || phase == TaskPhase::Running ||
         phase == TaskPhase::Paused || phase == TaskPhase::Cancelling;
}

} // namespace azgui
