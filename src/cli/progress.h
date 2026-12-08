/// @file src/cli/progress.h
/// @brief `--progress` bar and `--log` event recording for CLI tasks (FR-CLI-07).

#pragma once

#include <chrono>

#include "az/az_api.h"

namespace az::cli {

/// @brief Whether stderr is an interactive terminal (auto progress needs this).
auto stderr_is_terminal() -> bool;

/// @brief Engine-event callback that paints a throttled bar and appends log records.
///
/// The callback runs on an engine thread, so the object owns no GUI state and writes
/// only to stderr / the logger. `--json` and `-q` keep the bar off; the log sink is
/// independent and still receives one line per relevant event.
class ProgressReporter {
  public:
    /// @param bar Paint a textual bar on stderr.
    /// @param log_events Append every event to the shared logger.
    ProgressReporter(bool bar, bool log_events);

    /// @brief C callback trampoline.
    static void on_event(const az_event_info *event, void *user);

    /// @brief Close the bar line after the task returns.
    void finish();

  private:
    void handle(const az_event_info &event);
    void paint(double done, double total, const char *item);

    bool bar_ = false;
    bool log_events_ = false;
    bool painted_ = false;
    std::chrono::steady_clock::time_point last_paint_{};
};

}  // namespace az::cli
