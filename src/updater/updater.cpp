/// @file src/updater/updater.cpp
/// @brief Update-plan skeleton implementation (T7.3, FR-DEP-04).
///
/// The JSON reader below is deliberately narrow: the manifest schema is four
/// string fields with one nesting level, and the engine's generic JSON stack
/// is not public (the C ABI parses JobSpec documents only). When the real
/// manifest endpoint lands, this parser either grows or swaps — the contract
/// is the header, not this file.

#include "az/updater/updater.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <optional>
#include <system_error>

#include "az/pa/platform.h"
#include "az/tools/hash.h"

namespace az::updater {

namespace {

/// @brief Skip whitespace.
auto skip_ws(const std::string &text, std::size_t &pos) -> void {
  while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' ||
                               text[pos] == '\r' || text[pos] == '\n')) {
    ++pos;
  }
}

/// @brief Expect a literal char at pos.
auto expect(const std::string &text, std::size_t &pos, char c) -> bool {
  skip_ws(text, pos);
  if (pos < text.size() && text[pos] == c) {
    ++pos;
    return true;
  }
  return false;
}

/// @brief Read a JSON string literal. Only `\\` and `\"` escapes are handled
///        (manifest values are paths and hex digests); anything else refuses.
auto read_string(const std::string &text, std::size_t &pos)
    -> std::optional<std::string> {
  skip_ws(text, pos);
  if (pos >= text.size() || text[pos] != '"') {
    return std::nullopt;
  }
  ++pos;
  std::string out;
  while (pos < text.size() && text[pos] != '"') {
    if (text[pos] == '\\') {
      ++pos;
      if (pos >= text.size() || (text[pos] != '\\' && text[pos] != '"')) {
        return std::nullopt;
      }
      out.push_back(text[pos++]);
      continue;
    }
    out.push_back(text[pos++]);
  }
  if (pos >= text.size()) {
    return std::nullopt;
  }
  ++pos;  // closing quote
  return out;
}

/// @brief Read an object key: `"key":` — returns the key or nullopt.
auto read_key(const std::string &text, std::size_t &pos)
    -> std::optional<std::string> {
  auto key = read_string(text, pos);
  if (!key.has_value() || !expect(text, pos, ':')) {
    return std::nullopt;
  }
  return key;
}

/// @brief Bare file name: no separators, not empty, no traversal.
[[nodiscard]] auto valid_file_name(const std::string &name) -> bool {
  if (name.empty() || name.size() > 128) {
    return false;
  }
  return name.find_first_of("/\\") == std::string::npos && name != "." &&
         name != "..";
}

/// @brief Exactly 64 lowercase-or-uppercase hex chars.
[[nodiscard]] auto valid_digest(const std::string &digest) -> bool {
  if (digest.size() != 64) {
    return false;
  }
  return std::all_of(digest.begin(), digest.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
  });
}

/// @brief Lowercase a hex digest for comparison.
auto to_lower(std::string text) -> std::string {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return text;
}

/// @brief Stage one payload into the install dir and digest-check it.
///        Staged file `<name>.new` is left for the swap on success, removed
///        on failure.
auto stage_payload(const UpdateFile &file, const std::filesystem::path &install_dir)
    -> Refusal {
  const std::filesystem::path source{file.source};
  std::error_code ec;
  if (!std::filesystem::is_regular_file(source, ec)) {
    return Refusal::MissingPayload;
  }
  // Digest the declared source before touching the install dir.
  const auto digest = az::tools::hash_file(source.string(), az::tools::Digest::Sha256);
  if (!digest) {
    return Refusal::MissingPayload;
  }
  if (to_lower(digest.value()) != to_lower(file.sha256)) {
    return Refusal::BadDigest;
  }
  const auto staged = install_dir / (file.name + ".new");
  std::filesystem::copy_file(source, staged,
                             std::filesystem::copy_options::overwrite_existing,
                             ec);
  if (ec) {
    return Refusal::ApplyFailed;
  }
  // Re-verify what actually landed on disk (defense in depth).
  const auto landed = az::tools::hash_file(staged.string(), az::tools::Digest::Sha256);
  if (!landed || to_lower(landed.value()) != to_lower(file.sha256)) {
    std::filesystem::remove(staged, ec);
    return Refusal::BadDigest;
  }
  return Refusal::None;
}

/// @brief Swap staged payloads in and keep the replaced files as `*.old`.
///        Any failure rolls every already-swapped file back.
auto swap_in(const std::vector<UpdateFile> &files,
             const std::filesystem::path &install_dir) -> Refusal {
  std::error_code ec;
  std::vector<std::filesystem::path> swapped_old;
  std::vector<std::filesystem::path> applied;
  for (const auto &file : files) {
    const auto target = install_dir / file.name;
    const auto staged = install_dir / (file.name + ".new");
    const auto backup = install_dir / (file.name + ".old");
    std::filesystem::remove(backup, ec);
    if (std::filesystem::exists(target)) {
      std::filesystem::rename(target, backup, ec);
      if (ec) {
        break;  // target busy: roll back
      }
    }
    std::filesystem::rename(staged, target, ec);
    if (ec) {
      // Restore this target before failing wholesale.
      if (std::filesystem::exists(backup)) {
        std::filesystem::rename(backup, target, ec);
      }
      break;
    }
    swapped_old.push_back(backup);
    applied.push_back(target);
  }
  if (applied.size() != files.size()) {
    // Roll back: restore backups for every applied file, drop staged files.
    for (std::size_t i = applied.size(); i > 0; --i) {
      const auto &file = files[i - 1];
      const auto target = install_dir / file.name;
      const auto backup = install_dir / (file.name + ".old");
      std::error_code ec2;
      std::filesystem::rename(backup, target, ec2);
    }
    for (const auto &file : files) {
      std::error_code ec2;
      std::filesystem::remove(install_dir / (file.name + ".new"), ec2);
    }
    return Refusal::ApplyFailed;
  }
  // Success: staged files are gone (renamed); old copies removed.
  for (const auto &backup : swapped_old) {
    std::filesystem::remove(backup, ec);
  }
  return Refusal::None;
}

}  // namespace

auto parse_manifest(const std::string &document)
    -> std::pair<UpdateManifest, Refusal> {
  UpdateManifest manifest;
  std::size_t pos = 0;
  skip_ws(document, pos);
  if (!expect(document, pos, '{')) {
    return {manifest, Refusal::BadManifest};
  }
  bool saw_version = false;
  skip_ws(document, pos);
  if (pos < document.size() && document[pos] == '}') {
    return {manifest, Refusal::BadManifest};  // empty object: no version
  }
  while (true) {
    const auto key = read_key(document, pos);
    if (!key.has_value()) {
      return {manifest, Refusal::BadManifest};
    }
    if (*key == "version") {
      const auto value = read_string(document, pos);
      if (!value.has_value() || value->empty()) {
        return {manifest, Refusal::BadManifest};
      }
      manifest.version = *value;
      saw_version = true;
    } else if (*key == "files") {
      if (!expect(document, pos, '[')) {
        return {manifest, Refusal::BadManifest};
      }
      skip_ws(document, pos);
      if (pos < document.size() && document[pos] == ']') {
        ++pos;
      } else {
        while (true) {
          if (!expect(document, pos, '{')) {
            return {manifest, Refusal::BadManifest};
          }
          UpdateFile file;
          bool saw_name = false;
          bool saw_digest = false;
          bool saw_source = false;
          while (true) {
            const auto fkey = read_key(document, pos);
            if (!fkey.has_value()) {
              return {manifest, Refusal::BadManifest};
            }
            auto value = read_string(document, pos);
            if (!value.has_value()) {
              return {manifest, Refusal::BadManifest};
            }
            if (*fkey == "name") {
              file.name = *value;
              saw_name = true;
            } else if (*fkey == "sha256") {
              file.sha256 = *value;
              saw_digest = true;
            } else if (*fkey == "source") {
              file.source = *value;
              saw_source = true;
            } else if (*fkey == "url") {
              // Skeleton ignores the remote URL; `source` drives local staging.
            } else {
              return {manifest, Refusal::BadManifest};
            }
            if (expect(document, pos, ',')) {
              continue;
            }
            break;
          }
          if (!expect(document, pos, '}')) {
            return {manifest, Refusal::BadManifest};
          }
          if (!saw_name || !saw_digest || !saw_source ||
              !valid_file_name(file.name) || !valid_digest(file.sha256)) {
            return {manifest, Refusal::BadManifest};
          }
          manifest.files.push_back(std::move(file));
          if (expect(document, pos, ',')) {
            continue;
          }
          break;
        }
        if (!expect(document, pos, ']')) {
          return {manifest, Refusal::BadManifest};
        }
      }
    } else {
      return {manifest, Refusal::BadManifest};  // unknown keys refused
    }
    if (expect(document, pos, ',')) {
      continue;
    }
    break;
  }
  if (!expect(document, pos, '}') || !saw_version) {
    return {manifest, Refusal::BadManifest};
  }
  return {manifest, Refusal::None};
}

auto run_update(const std::string &manifest_text,
                const std::string &current_version,
                const std::filesystem::path &install_dir) -> Refusal {
  if (az::pa::policy_disables_updates()) {
    return Refusal::Disabled;
  }
  auto [manifest, refusal] = parse_manifest(manifest_text);
  if (refusal != Refusal::None) {
    return refusal;
  }
  if (manifest.version == current_version) {
    return Refusal::Current;
  }
  if (!std::filesystem::is_directory(install_dir)) {
    return Refusal::ApplyFailed;
  }
  // Stage + digest-check everything before touching any installed file.
  for (const auto &file : manifest.files) {
    const auto staged = stage_payload(file, install_dir);
    if (staged != Refusal::None) {
      std::error_code ec;
      for (const auto &done : manifest.files) {
        std::filesystem::remove(install_dir / (done.name + ".new"), ec);
      }
      return staged;
    }
  }
  return swap_in(manifest.files, install_dir);
}

auto refusal_label(Refusal refusal) noexcept -> const char * {
  switch (refusal) {
  case Refusal::None:
    return "updated";
  case Refusal::Disabled:
    return "updates-disabled-by-policy";
  case Refusal::Current:
    return "already-current";
  case Refusal::BadManifest:
    return "bad-manifest";
  case Refusal::BadDigest:
    return "digest-mismatch";
  case Refusal::MissingPayload:
    return "payload-missing";
  case Refusal::ApplyFailed:
    return "apply-failed";
  }
  return "unknown";
}

}  // namespace az::updater
