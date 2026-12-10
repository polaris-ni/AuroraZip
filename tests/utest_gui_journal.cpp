/// @file tests/utest_gui_journal.cpp
/// @brief Crash-recovery journal round-trip and pruning (FR-GUI-11).

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "gui/journal.h"

namespace {

namespace fs = std::filesystem;

int failures = 0;

void expect(bool condition, const char *what) {
  if (!condition) {
    std::cerr << "FAIL: " << what << '\n';
    ++failures;
  }
}

auto work_dir() -> fs::path {
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path dir = fs::temp_directory_path() /
                       ("aurorazip-journal-test-" + std::to_string(stamp));
  fs::create_directories(dir);
  return dir;
}

void test_round_trip() {
  const fs::path dir = work_dir();
  expect(azgui::journal::write(dir, "100-1", "Add a.zip -> b.zip",
                               R"({"action":"add","archive":"b.zip"})"),
         "the first record is written");
  expect(azgui::journal::write(dir, "200-2", "Extract\nx.zip", R"({"action":"extract"})"),
         "the second record is written");

  const auto records = azgui::journal::scan(dir);
  expect(records.size() == 2, "both records are read back");
  if (records.empty()) {
    return;
  }
  // Newest key sorts first; its newline in the title was flattened.
  expect(records.front().title == "Extract x.zip", "the title is flattened");
  expect(records.front().json == R"({"action":"extract"})", "the JSON body survives");
  expect(records.back().title == "Add a.zip -> b.zip", "the older title survives");

  expect(azgui::journal::erase(records.front().file), "one record can be erased");
  expect(azgui::journal::scan(dir).size() == 1, "erasing removes exactly one");
  azgui::journal::erase_all(dir);
  expect(azgui::journal::scan(dir).empty(), "erase_all clears the directory");
  fs::remove_all(dir);
}

void test_rejects_garbage() {
  const fs::path dir = work_dir();
  std::ofstream{dir / "broken.azj"} << "not a journal record";
  std::ofstream{dir / "empty.azj"} << "AZJ1\ttitle\n";
  expect(azgui::journal::scan(dir).empty(), "malformed files are ignored");
  azgui::journal::erase_all(dir);
  expect(!fs::exists(dir / "broken.azj"), "cleanup also removes malformed files");
  fs::remove_all(dir);
}

} // namespace

int main() {
  test_round_trip();
  test_rejects_garbage();
  if (failures != 0) {
    std::cerr << failures << " journal test(s) failed\n";
    return 1;
  }
  std::cout << "journal tests passed\n";
  return 0;
}
