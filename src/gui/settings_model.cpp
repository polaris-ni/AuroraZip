#include "gui/settings_model.h"

#include <algorithm>
#include <charconv>
#include <optional>
#include <string_view>

namespace azgui {
namespace {

/// @brief Read one integer from the map, falling back when missing/invalid.
auto read_int(const std::unordered_map<std::string, std::string> &map,
              const std::string &key, int fallback) -> int {
  const auto it = map.find(key);
  if (it == map.end()) {
    return fallback;
  }
  int value = fallback;
  const auto *begin = it->second.data();
  const auto *end = begin + it->second.size();
  const auto parsed = std::from_chars(begin, end, value);
  return parsed.ec == std::errc{} ? value : fallback;
}

/// @brief Read one boolean (`"1"` / `"true"` are true).
auto read_bool(const std::unordered_map<std::string, std::string> &map,
               const std::string &key, bool fallback) -> bool {
  const auto it = map.find(key);
  if (it == map.end()) {
    return fallback;
  }
  return it->second == "1" || it->second == "true";
}

/// @brief Read one string, falling back when the key is absent.
auto read_string(const std::unordered_map<std::string, std::string> &map,
                 const std::string &key, const std::string &fallback)
    -> std::string {
  const auto it = map.find(key);
  return it == map.end() ? fallback : it->second;
}

/// @brief Whether the accent looks like `#RRGGBB`.
auto valid_accent(std::string_view text) -> bool {
  if (text.size() != 7 || text.front() != '#') {
    return false;
  }
  for (std::size_t i = 1; i < text.size(); ++i) {
    const char ch = text[i];
    const bool digit = ch >= '0' && ch <= '9';
    const bool lower = ch >= 'a' && ch <= 'f';
    const bool upper = ch >= 'A' && ch <= 'F';
    if (!digit && !lower && !upper) {
      return false;
    }
  }
  return true;
}

/// @brief Store a bool as `1`/`0`.
auto bool_text(bool value) -> std::string { return value ? "1" : "0"; }

} // namespace

auto sanitize_settings(AppSettings value) -> AppSettings {
  value.theme = static_cast<ThemeMode>(
      std::clamp(static_cast<int>(value.theme), 0, 2));
  value.locale = static_cast<LocaleMode>(
      std::clamp(static_cast<int>(value.locale), 0, 5));
  value.level = std::clamp(value.level, 0, 9);
  value.format = std::clamp(value.format, 0, 3);
  value.threads = std::clamp(value.threads, 0, 256);
  value.extract_mode = static_cast<ExtractMode>(
      std::clamp(static_cast<int>(value.extract_mode), 0, 3));
  value.conflict = static_cast<ConflictPolicy>(
      std::clamp(static_cast<int>(value.conflict), 0, 4));
  value.assoc_mask = std::clamp<std::int32_t>(value.assoc_mask, 0, 0x3F);
  value.context_mask = std::clamp<std::int32_t>(value.context_mask, 0, 0x0F);
  value.complete = static_cast<CompleteAction>(
      std::clamp(static_cast<int>(value.complete), 0, 4));
  if (!valid_accent(value.accent)) {
    value.accent = "#3B82F6";
  }
  return value;
}

auto settings_to_map(const AppSettings &value)
    -> std::unordered_map<std::string, std::string> {
  const auto s = sanitize_settings(value);
  std::unordered_map<std::string, std::string> map;
  map["general.reopen_last"] = bool_text(s.reopen_last);
  map["general.confirm_close"] = bool_text(s.confirm_close);
  map["ui.theme"] = std::to_string(static_cast<int>(s.theme));
  map["ui.locale"] = std::to_string(static_cast<int>(s.locale));
  map["ui.accent"] = s.accent;
  map["ui.reduce_motion"] = bool_text(s.reduce_motion);
  map["ui.dense_rows"] = bool_text(s.dense_rows);
  map["compress.level"] = std::to_string(s.level);
  map["compress.format"] = std::to_string(s.format);
  map["compress.solid"] = bool_text(s.solid);
  map["compress.threads"] = std::to_string(s.threads);
  map["compress.utf8_names"] = bool_text(s.utf8_names);
  map["extract.mode"] = std::to_string(static_cast<int>(s.extract_mode));
  map["extract.conflict"] = std::to_string(static_cast<int>(s.conflict));
  map["extract.preserve_timestamps"] = bool_text(s.preserve_timestamps);
  map["extract.open_folder"] = bool_text(s.open_folder);
  map["shell.assoc_mask"] = std::to_string(s.assoc_mask);
  map["shell.context_mask"] = std::to_string(s.context_mask);
  map["advanced.temp_dir"] = s.temp_dir;
  map["advanced.complete"] = std::to_string(static_cast<int>(s.complete));
  map["advanced.telemetry"] = bool_text(s.telemetry);
  map["security.risk_warn"] = bool_text(s.risk_warn);
  map["security.scan_before_extract"] = bool_text(s.scan_before_extract);
  map["security.remember_passwords"] = bool_text(s.remember_passwords);
  map["security.risk_extra"] = s.risk_extra;
  map["security.risk_allowed"] = s.risk_allowed;
  return map;
}

auto settings_from_map(const std::unordered_map<std::string, std::string> &map,
                       const AppSettings &fallback) -> AppSettings {
  AppSettings value = fallback;
  value.reopen_last =
      read_bool(map, "general.reopen_last", value.reopen_last);
  value.confirm_close =
      read_bool(map, "general.confirm_close", value.confirm_close);
  value.theme = static_cast<ThemeMode>(read_int(
      map, "ui.theme", static_cast<int>(value.theme)));
  value.locale = static_cast<LocaleMode>(read_int(
      map, "ui.locale", static_cast<int>(value.locale)));
  value.accent = read_string(map, "ui.accent", value.accent);
  value.reduce_motion =
      read_bool(map, "ui.reduce_motion", value.reduce_motion);
  value.dense_rows = read_bool(map, "ui.dense_rows", value.dense_rows);
  value.level = read_int(map, "compress.level", value.level);
  value.format = read_int(map, "compress.format", value.format);
  value.solid = read_bool(map, "compress.solid", value.solid);
  value.threads = read_int(map, "compress.threads", value.threads);
  value.utf8_names = read_bool(map, "compress.utf8_names", value.utf8_names);
  value.extract_mode = static_cast<ExtractMode>(read_int(
      map, "extract.mode", static_cast<int>(value.extract_mode)));
  value.conflict = static_cast<ConflictPolicy>(read_int(
      map, "extract.conflict", static_cast<int>(value.conflict)));
  value.preserve_timestamps = read_bool(map, "extract.preserve_timestamps",
                                        value.preserve_timestamps);
  value.open_folder = read_bool(map, "extract.open_folder", value.open_folder);
  value.assoc_mask = read_int(map, "shell.assoc_mask", value.assoc_mask);
  value.context_mask = read_int(map, "shell.context_mask", value.context_mask);
  value.temp_dir = read_string(map, "advanced.temp_dir", value.temp_dir);
  value.complete = static_cast<CompleteAction>(read_int(
      map, "advanced.complete", static_cast<int>(value.complete)));
  value.telemetry = read_bool(map, "advanced.telemetry", value.telemetry);
  value.risk_warn = read_bool(map, "security.risk_warn", value.risk_warn);
  value.scan_before_extract =
      read_bool(map, "security.scan_before_extract", value.scan_before_extract);
  value.remember_passwords = read_bool(map, "security.remember_passwords", value.remember_passwords);
  value.risk_extra = read_string(map, "security.risk_extra", value.risk_extra);
  value.risk_allowed = read_string(map, "security.risk_allowed", value.risk_allowed);
  return sanitize_settings(value);
}

} // namespace azgui
