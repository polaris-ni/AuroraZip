#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>

namespace azgui {

/// @brief Theme policy persisted by the settings center.
enum class ThemeMode : int {
  System = 0, ///< follow the OS light/dark state
  Light = 1,  ///< always light
  Dark = 2,   ///< always dark
};

/// @brief UI language policy; applied on the next launch until T5.10 lands.
enum class LocaleMode : int {
  System = 0,      ///< OS UI language
  English = 1,     ///< en
  Chinese = 2,     ///< zh-Hans-CN
  Traditional = 3, ///< zh-Hant-TW
  Japanese = 4,    ///< ja
  Korean = 5,      ///< ko
};

/// @brief What the app should do after a successful task.
enum class CompleteAction : int {
  None = 0,    ///< stay open
  OpenFolder = 1,
  Exit = 2,
  Sleep = 3,
  Shutdown = 4,
};

/// @brief Extraction destination policy mirroring `AzExtractMode`.
enum class ExtractMode : int {
  Smart = 0,
  Here = 1,
  NamedDir = 2,
  Flat = 3,
};

/// @brief Entry-conflict policy mirroring `AzOverwrite`.
enum class ConflictPolicy : int {
  Ask = 0,
  Skip = 1,
  Overwrite = 2,
  KeepBoth = 3,
  KeepNewer = 4,
};

/// @brief Every user preference owned by the settings center (T5.9, FR-GUI-07).
struct AppSettings {
  // General
  bool reopen_last = true;       ///< open the last successful archive on launch
  bool confirm_close = true;     ///< ask before closing with running tasks

  // Theme & language
  ThemeMode theme = ThemeMode::System;
  LocaleMode locale = LocaleMode::System;
  std::string accent{"#3B82F6"};
  bool reduce_motion = false;
  bool dense_rows = false;

  // Compress defaults
  int level = 5;                 ///< 0..9
  int format = 0;                ///< WizardFormat: zip/7z/tar/zstd
  bool solid = false;
  int threads = 0;               ///< 0 = all physical cores, 1..256
  bool utf8_names = true;

  // Extract defaults
  ExtractMode extract_mode = ExtractMode::Smart;
  ConflictPolicy conflict = ConflictPolicy::Ask;
  bool preserve_timestamps = true;
  bool open_folder = false;

  // Associations / context menu bit masks, bit 0..5 per format/item.
  std::int32_t assoc_mask = 0x3F;
  std::int32_t context_mask = 0x0F;

  // Advanced
  std::string temp_dir;          ///< empty = system temp
  CompleteAction complete = CompleteAction::None;
  bool telemetry = false;

  // Security (T2.5, FR-SEC-04/08; 05 §2/§5)
  bool risk_warn = true;         ///< scan entries for executable payloads before extracting
  bool scan_before_extract = false; ///< run Windows Defender on the archive before extracting
  bool remember_passwords = false; ///< keep archive passwords in the DPAPI vault (05 §6)
  std::string risk_extra;        ///< extra risky extensions, e.g. "xyz, foo"
  std::string risk_allowed;      ///< exemptions from the builtin risky list, e.g. "lnk"
};

/// @brief Clamp every enum/integer to its supported range.
/// @param value Settings to sanitize.
/// @return A copy with out-of-range values replaced by safe defaults.
[[nodiscard]] auto sanitize_settings(AppSettings value) -> AppSettings;

/// @brief Flatten settings into string key/value pairs for Preferences.
/// @param value Settings snapshot.
/// @return Map keyed by stable dotted keys (`ui.theme`, `compress.level`, ...).
[[nodiscard]] auto settings_to_map(const AppSettings &value)
    -> std::unordered_map<std::string, std::string>;

/// @brief Parse settings from a string key/value map.
/// @param map Values previously produced by `settings_to_map`.
/// @param fallback Defaults applied when a key is missing or malformed.
/// @return Sanitized settings snapshot.
[[nodiscard]] auto settings_from_map(
    const std::unordered_map<std::string, std::string> &map,
    const AppSettings &fallback) -> AppSettings;

} // namespace azgui
