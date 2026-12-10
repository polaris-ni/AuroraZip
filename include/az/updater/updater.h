#pragma once

/// @file az/updater/updater.h
/// @brief Update-plan skeleton for `aurorazip-updater.exe` (T7.3, FR-DEP-04).
///
/// Skeleton scope (the manifest endpoint is undecided, see 04 §6.4):
/// - The manifest is JSON read from a local path; HTTPS fetch and Authenticode
///   signature enforcement land with the real endpoint (signing is part of the
///   release gate, table 8-2).
/// - The SHA-256 digest of every payload file is verified before anything is
///   swapped (double verification: digest now, Authenticode with the endpoint).
/// - Application is transactional per install dir: payloads are staged, the
///   replaced files are renamed to `*.old`, and any failure rolls the swap back.
///
/// Policy: when `pa::policy_disables_updates()` is set, `plan_update` refuses
/// to run regardless of the manifest (FR-DEP-04 enterprise gate).

#include <az/error.h>

#include <filesystem>
#include <string>
#include <vector>

namespace az::updater {

/// @brief One payload file declared by the manifest.
struct UpdateFile {
  std::string name;    ///< file name inside the install dir (no subpaths)
  std::string sha256;  ///< expected lowercase hex digest of the payload
  std::string source;  ///< payload source path (skeleton: local file)
};

/// @brief Parsed manifest.
struct UpdateManifest {
  std::string version;             ///< target product version ("0.1.1")
  std::vector<UpdateFile> files;   ///< payload list; empty manifest = no-op
};

/// @brief Why an update plan was refused (exit mapping lives in the exe shell).
enum class Refusal : std::uint8_t {
  None = 0,        ///< plan accepted
  Disabled,        ///< enterprise policy disables updates
  Current,         ///< manifest version equals the running product version
  BadManifest,     ///< unparsable / missing mandatory fields / bad shape
  BadDigest,       ///< a payload failed the declared SHA-256 digest
  MissingPayload,  ///< a payload source file is missing or unreadable
  ApplyFailed,     ///< staging/swap failed (rolled back)
};

/// @brief Parse a manifest document.
///
/// Accepted shape: `{"version":"1.2.3","files":[{"name":..., "sha256":...,
/// "source":...}]}`. `name` must be a bare file name (no separators) and
/// `sha256` a 64-char hex string; anything else is `BadManifest`.
/// @param document Raw JSON text.
/// @return Manifest, or Refusal::BadManifest (manifest stays empty).
[[nodiscard]] auto parse_manifest(const std::string &document)
    -> std::pair<UpdateManifest, Refusal>;

/// @brief Build the update plan and, when accepted, apply it.
///
/// Every payload is copied to a staged path and digest-checked first; only
/// when all payloads pass are the installed files swapped (rename dance with
/// rollback). A manifest whose version equals @p current_version is a no-op
/// (Refusal::Current).
/// @param manifest_text Raw manifest JSON.
/// @param current_version Product version string of the running build.
/// @param install_dir Directory whose files get replaced.
/// @return Final refusal reason (None on success).
[[nodiscard]] auto run_update(const std::string &manifest_text,
                              const std::string &current_version,
                              const std::filesystem::path &install_dir)
    -> Refusal;

/// @brief Human-readable refusal label (exit-code mapping lives in the exe).
[[nodiscard]] auto refusal_label(Refusal refusal) noexcept -> const char *;

}  // namespace az::updater
