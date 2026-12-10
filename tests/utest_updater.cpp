/// @file tests/utest_updater.cpp
/// @brief Update-plan skeleton tests (T7.3, FR-DEP-04).
///
/// Payload staging/swap runs against temp directories; digests use the real
/// az::tools SHA-256. The enterprise-policy refusal (Refusal::Disabled) is
/// asserted only for the default "no policy key" machine state — flipping the
/// HKLM key requires an administrator and is an installer-matrix check.

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include <windows.h>

#include "az/pa/platform.h"
#include "az/tools/hash.h"
#include "az/updater/updater.h"
#include "az/version.h"

namespace {

int failures = 0;

void expect(bool condition, const std::string &what) {
  if (!condition) {
    std::cerr << "FAIL: " << what << '\n';
    ++failures;
  }
}

auto temp_dir(const char *name) -> std::filesystem::path {
  wchar_t base[MAX_PATH];
  GetTempPathW(MAX_PATH, base);
  const auto dir = std::filesystem::path{base} / "azupd-utest" / name;
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  return dir;
}

auto write_file(const std::filesystem::path &file, const std::string &body) {
  std::ofstream out(file, std::ios::binary);
  out << body;
}

/// Build a manifest around one payload: sha256 is computed from the body.
/// Path separators are JSON-escaped (the updater accepts `\\`/`\"` only).
auto make_manifest(const std::string &version, const std::string &name,
                   const std::filesystem::path &payload) -> std::string {
  const auto digest =
      az::tools::hash_file(payload.string(), az::tools::Digest::Sha256);
  std::string source = payload.string();
  std::string escaped;
  for (const char c : source) {
    if (c == '\\') {
      escaped += "\\\\";
    } else {
      escaped.push_back(c);
    }
  }
  return "{\"version\":\"" + version + "\",\"files\":[{\"name\":\"" + name +
         "\",\"sha256\":\"" + (digest ? digest.value() : "")
         + "\",\"source\":\"" + escaped + "\"}]}";
}

}  // namespace

auto main() -> int {
  using az::updater::parse_manifest;
  using az::updater::Refusal;
  using az::updater::run_update;

  // --- manifest parsing: accepted shape and mandatory-field rejection ---
  {
    const auto [ok, refusal] =
        parse_manifest("{\"version\":\"0.1.1\",\"files\":[]}");
    expect(refusal == Refusal::None, "empty file list parses");
    expect(ok.version == "0.1.1", "version field parsed");
  }
  {
    const auto [bad, refusal] = parse_manifest("{\"files\":[]}");
    expect(refusal == Refusal::BadManifest, "missing version refused");
    expect(bad.version.empty(), "refused manifest yields nothing");
  }
  {
    const auto r1 = parse_manifest("{\"version\":\"1\",\"files\":[{}]}").second;
    expect(r1 == Refusal::BadManifest, "file entry without fields refused");
    const auto r2 =
        parse_manifest("{\"version\":\"1\",\"files\":[{\"name\":\"../x\","
                       "\"sha256\":\""
                       + std::string(64, 'a') +
                       "\",\"source\":\"C:/x\"}]}")
            .second;
    expect(r2 == Refusal::BadManifest, "traversal file name refused");
    const auto r3 =
        parse_manifest("{\"version\":\"1\",\"files\":[{\"name\":\"a.exe\","
                       "\"sha256\":\"zz\",\"source\":\"C:/x\"}]}")
            .second;
    expect(r3 == Refusal::BadManifest, "malformed digest refused");
    const auto r4 = parse_manifest("{\"version\":\"1\",\"weird\":1}").second;
    expect(r4 == Refusal::BadManifest, "unknown manifest key refused");
  }

  // --- policy default: no HKLM key on this machine means "not managed" ---
  expect(!az::pa::policy_disables_updates(),
         "updates policy defaults to not-managed");
  expect(!az::pa::policy_disables_telemetry(),
         "telemetry policy defaults to not-managed");

  // --- full run: same version is a no-op ---
  {
    const auto source = temp_dir("src-current");
    const auto install = temp_dir("install-current");
    write_file(source / "payload.bin", "hello");
    write_file(install / "payload.bin", "hello");
    const auto manifest = make_manifest(az::version_string(), "payload.bin",
                                        source / "payload.bin");
    expect(run_update(manifest, az::version_string(), install) ==
               Refusal::Current,
           "equal version refuses as Current");
  }

  // --- full run: success path replaces the file and cleans staging ---
  {
    const auto source = temp_dir("src-ok");
    const auto install = temp_dir("install-ok");
    write_file(source / "payload.bin", "NEW CONTENT");
    write_file(install / "payload.bin", "old content");
    const auto manifest =
        make_manifest("9.9.9", "payload.bin", source / "payload.bin");
    expect(run_update(manifest, az::version_string(), install) == Refusal::None,
           "valid update applies");
    std::ifstream in(install / "payload.bin", std::ios::binary);
    std::string body{std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>()};
    expect(body == "NEW CONTENT", "payload replaced");
    expect(!std::filesystem::exists(install / "payload.bin.new"),
           "staging file consumed");
    expect(!std::filesystem::exists(install / "payload.bin.old"),
           "backup file cleaned");
  }

  // --- digest mismatch: nothing is touched ---
  {
    const auto source = temp_dir("src-bad");
    const auto install = temp_dir("install-bad");
    write_file(source / "payload.bin", "EVIL");
    write_file(install / "payload.bin", "old content");
    std::string source_escaped;
    for (const char c : (source / "payload.bin").string()) {
      source_escaped += (c == '\\') ? "\\\\" : std::string(1, c);
    }
    std::string manifest =
        "{\"version\":\"9.9.9\",\"files\":[{\"name\":\"payload.bin\","
        "\"sha256\":\"";
    manifest += std::string(64, '0');
    manifest += "\",\"source\":\"" + source_escaped + "\"}]}";
    expect(run_update(manifest, az::version_string(), install) ==
               Refusal::BadDigest,
           "digest mismatch refused");
    std::ifstream in(install / "payload.bin", std::ios::binary);
    std::string body{std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>()};
    expect(body == "old content", "installed file untouched on digest failure");
    expect(!std::filesystem::exists(install / "payload.bin.new"),
           "staging cleaned on digest failure");
  }

  // --- missing payload source refused before any swap ---
  {
    const auto install = temp_dir("install-missing");
    write_file(install / "payload.bin", "old content");
    std::string missing_escaped;
    for (const char c : (install / "does-not-exist.bin").string()) {
      missing_escaped += (c == '\\') ? "\\\\" : std::string(1, c);
    }
    std::string manifest =
        "{\"version\":\"9.9.9\",\"files\":[{\"name\":\"payload.bin\","
        "\"sha256\":\"";
    manifest += std::string(64, 'a');
    manifest += "\",\"source\":\"" + missing_escaped + "\"}]}";
    expect(run_update(manifest, az::version_string(), install) ==
               Refusal::MissingPayload,
           "missing payload refused");
    expect(std::filesystem::exists(install / "payload.bin"),
           "installed file still present");
  }

  if (failures == 0) {
    std::cout << "utest_updater: all checks passed\n";
    return 0;
  }
  std::cerr << "utest_updater: " << failures << " failure(s)\n";
  return 1;
}
