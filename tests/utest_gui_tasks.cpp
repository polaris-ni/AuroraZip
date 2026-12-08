/// @file tests/utest_gui_tasks.cpp
/// @brief Task-centre arithmetic: speed window, ETA, formatting, phase gates
///        (03-gui.md §5, FR-GUI-05).

#include <cstdio>

#include "gui/task_model.h"

namespace {

int g_failures = 0;

void expect(bool condition, const char *what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
  }
}

void expect_text(const std::string &actual, const char *expected,
                 const char *what) {
  if (actual != expected) {
    std::fprintf(stderr, "FAIL: %s (got '%s', want '%s')\n", what,
                 actual.c_str(), expected);
    ++g_failures;
  }
}

void test_unknown_total() {
  azgui::ProgressTracker tracker;
  tracker.sample(120.0, -1.0, 0.0);
  tracker.sample(240.0, -1.0, 1.0);
  const auto info = tracker.info();
  expect(!info.known, "negative total stays indeterminate");
  expect(azgui::progress_percent(info) == -1,
         "indeterminate progress has no percent");
  expect(info.eta_seconds == -1, "indeterminate progress has no ETA");
  expect(info.speed > 0.0, "speed still tracks unknown-total work");
}

void test_progress_and_eta() {
  azgui::ProgressTracker tracker;
  tracker.sample(0.0, 1000.0, 0.0);
  tracker.sample(500.0, 1000.0, 1.0);
  auto info = tracker.info();
  expect(info.known && info.fraction > 0.49 && info.fraction < 0.51,
         "half done is 0.5");
  expect(info.speed > 490.0 && info.speed < 510.0,
         "one-second sample gives 500 units/s");
  expect(info.eta_seconds == 1, "half remaining at 500/s is one second");
  expect(azgui::progress_percent(info) == 50, "percent rounds to 50");

  tracker.sample(1000.0, 1000.0, 2.0);
  info = tracker.info();
  expect(info.eta_seconds == 0, "complete task has zero ETA");
  expect(azgui::progress_percent(info) == 100, "complete task is 100%");
}

void test_backwards_resets() {
  azgui::ProgressTracker tracker;
  tracker.sample(900.0, 1000.0, 0.0);
  tracker.sample(950.0, 1000.0, 1.0);
  expect(tracker.info().speed > 0.0, "forward progress builds speed");
  tracker.sample(10.0, 500.0, 2.0);
  const auto info = tracker.info();
  expect(info.speed == 0.0, "backwards done resets the speed window");
  expect(info.done == 10.0 && info.total == 500.0,
         "reset keeps the newest sample");
}

void test_formatting() {
  expect_text(azgui::format_bytes(0.0), "0 B", "zero bytes");
  expect_text(azgui::format_bytes(1023.0), "1023 B", "sub-KiB stays bytes");
  expect_text(azgui::format_bytes(1024.0), "1.0 KiB", "KiB boundary");
  expect_text(azgui::format_bytes(1024.0 * 1024.0 * 18.4), "18.4 MiB",
              "MiB with one decimal");
  expect_text(azgui::format_bytes(1024.0 * 1024.0 * 1024.0 * 4.0), "4.0 GiB",
              "GiB with one decimal");
  expect_text(azgui::format_eta(-1), "", "unknown ETA is empty");
  expect_text(azgui::format_eta(41), "0:41", "seconds format");
  expect_text(azgui::format_eta(600), "10:00", "minute format");
  expect_text(azgui::format_eta(3661), "1:01:01", "hour format");
}

void test_phase_gates() {
  expect(azgui::task_can_pause(azgui::TaskPhase::Running),
         "running can pause");
  expect(azgui::task_can_pause(azgui::TaskPhase::Paused),
         "paused can resume");
  expect(!azgui::task_can_pause(azgui::TaskPhase::Queued),
         "queued cannot pause");
  expect(azgui::task_can_cancel(azgui::TaskPhase::Queued),
         "queued can be cancelled");
  expect(azgui::task_can_cancel(azgui::TaskPhase::Cancelling),
         "cancelling stays cancellable");
  expect(!azgui::task_can_cancel(azgui::TaskPhase::Succeeded),
         "done has no cancel");
  expect_text(azgui::task_phase_label(azgui::TaskPhase::Succeeded), "Done",
              "done label");
}

} // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
  test_unknown_total();
  test_progress_and_eta();
  test_backwards_resets();
  test_formatting();
  test_phase_gates();
  if (g_failures == 0) {
    std::printf("utest_gui_tasks: all checks passed\n");
  }
  return g_failures;
}
