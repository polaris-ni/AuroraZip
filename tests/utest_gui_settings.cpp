#include "gui/settings_model.h"

#include <cstdio>
#include <filesystem>
#include <unordered_map>

#include "aurora/preferences/preferences.h"

namespace au = aurora;

namespace {

/// @brief Assertion helper mirrored from the other GUI model tests.
auto expect(bool condition, const char *message) -> bool {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
  }
  return condition;
}

/// @brief Defaults survive an empty map and clamp invalid values.
auto test_defaults_and_clamp() -> int {
  int failed = 0;
  const azgui::AppSettings defaults;
  const auto from_empty = azgui::settings_from_map({}, defaults);
  failed += !expect(from_empty.level == 5, "default level stays 5");
  failed += !expect(from_empty.conflict == azgui::ConflictPolicy::Ask,
                    "conflict defaults to ask");
  failed += !expect(from_empty.theme == azgui::ThemeMode::System,
                    "theme defaults to system");

  azgui::AppSettings broken;
  broken.theme = static_cast<azgui::ThemeMode>(9);
  broken.locale = static_cast<azgui::LocaleMode>(-2);
  broken.level = 99;
  broken.threads = 999;
  broken.assoc_mask = 0x7F;
  broken.context_mask = -1;
  broken.complete = static_cast<azgui::CompleteAction>(9);
  broken.accent = "blue";
  const auto fixed = azgui::sanitize_settings(broken);
  failed += !expect(fixed.theme == azgui::ThemeMode::Dark, "theme clamped");
  failed += !expect(fixed.locale == azgui::LocaleMode::System, "locale clamped");
  failed += !expect(fixed.level == 9, "level clamped");
  failed += !expect(fixed.threads == 256, "threads clamped");
  failed += !expect(fixed.assoc_mask == 0x3F, "assoc mask clamped");
  failed += !expect(fixed.context_mask == 0, "context mask clamped");
  failed += !expect(fixed.complete == azgui::CompleteAction::Shutdown,
                    "completion clamped");
  failed += !expect(fixed.accent == "#3B82F6", "bad accent falls back");
  return failed;
}

/// @brief Every field survives a map round-trip unchanged.
auto test_round_trip() -> int {
  azgui::AppSettings input;
  input.reopen_last = false;
  input.confirm_close = false;
  input.theme = azgui::ThemeMode::Dark;
  input.locale = azgui::LocaleMode::Chinese;
  input.accent = "#123ABC";
  input.reduce_motion = true;
  input.dense_rows = true;
  input.level = 9;
  input.format = 3;
  input.solid = true;
  input.threads = 12;
  input.utf8_names = false;
  input.extract_mode = azgui::ExtractMode::NamedDir;
  input.conflict = azgui::ConflictPolicy::KeepBoth;
  input.preserve_timestamps = false;
  input.open_folder = true;
  input.assoc_mask = 0x2A;
  input.context_mask = 0x05;
  input.temp_dir = "D:/temp/az";
  input.complete = azgui::CompleteAction::Exit;
  input.telemetry = true;
  input.scan_before_extract = true;

  const auto map = azgui::settings_to_map(input);
  const auto output = azgui::settings_from_map(map, azgui::AppSettings{});
  int failed = 0;
  failed += !expect(output.reopen_last == input.reopen_last, "reopen_last");
  failed += !expect(output.confirm_close == input.confirm_close, "confirm_close");
  failed += !expect(output.theme == input.theme, "theme");
  failed += !expect(output.locale == input.locale, "locale");
  failed += !expect(output.accent == input.accent, "accent");
  failed += !expect(output.reduce_motion == input.reduce_motion, "reduce_motion");
  failed += !expect(output.dense_rows == input.dense_rows, "dense_rows");
  failed += !expect(output.level == input.level, "level");
  failed += !expect(output.format == input.format, "format");
  failed += !expect(output.solid == input.solid, "solid");
  failed += !expect(output.threads == input.threads, "threads");
  failed += !expect(output.utf8_names == input.utf8_names, "utf8_names");
  failed += !expect(output.extract_mode == input.extract_mode, "extract_mode");
  failed += !expect(output.conflict == input.conflict, "conflict");
  failed += !expect(output.preserve_timestamps == input.preserve_timestamps,
                    "preserve_timestamps");
  failed += !expect(output.open_folder == input.open_folder, "open_folder");
  failed += !expect(output.assoc_mask == input.assoc_mask, "assoc_mask");
  failed += !expect(output.context_mask == input.context_mask, "context_mask");
  failed += !expect(output.temp_dir == input.temp_dir, "temp_dir");
  failed += !expect(output.complete == input.complete, "complete");
  failed += !expect(output.telemetry == input.telemetry, "telemetry");
  failed += !expect(output.scan_before_extract == input.scan_before_extract,
                    "scan_before_extract");
  return failed;
}

/// @brief Settings survive an actual Preferences file round-trip.
auto test_preferences_round_trip() -> int {
  namespace fs = std::filesystem;
  const fs::path file =
      fs::temp_directory_path() / "aurorazip-settings-test.json";
  std::error_code ec;
  fs::remove(file, ec);
  {
    auto prefs = au::preferences::Preferences::at(file);
    for (const auto &[key, value] : azgui::settings_to_map(azgui::AppSettings{})) {
      prefs.set(key, value);
    }
    prefs.set("ui.theme", std::string{"2"});
    prefs.set("compress.level", std::string{"9"});
    prefs.set("extract.conflict", std::string{"3"});
    if (!prefs.flush()) {
      return 1;
    }
  }
  auto reloaded = au::preferences::Preferences::at(file);
  std::unordered_map<std::string, std::string> map;
  for (const auto &[key, value] : azgui::settings_to_map(azgui::AppSettings{})) {
    map[key] = reloaded.get<std::string>(key, value);
  }
  const auto settings =
      azgui::settings_from_map(map, azgui::AppSettings{});
  int failed = 0;
  failed += !expect(settings.theme == azgui::ThemeMode::Dark, "theme persisted");
  failed += !expect(settings.level == 9, "level persisted");
  failed += !expect(settings.conflict == azgui::ConflictPolicy::KeepBoth,
                    "conflict persisted");
  std::remove((file.string() + ".lock").c_str());
  return failed;
}

} // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
  int failed = 0;
  failed += test_defaults_and_clamp();
  failed += test_round_trip();
  failed += test_preferences_round_trip();
  if (failed == 0) {
    std::printf("settings model: all assertions passed\n");
  }
  return failed == 0 ? 0 : 1;
}
