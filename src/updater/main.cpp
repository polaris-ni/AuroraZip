/// @file src/updater/main.cpp
/// @brief aurorazip-updater.exe skeleton shell (T7.3, FR-DEP-04).
///
/// usage: aurorazip-updater.exe --install-dir <dir> --manifest <path>
///
/// Skeleton scope: the manifest is read from a local path; the HTTPS fetch,
/// Authenticode enforcement and the endpoint land with the real update
/// service (04 §6.4, FR-DEP-04). Exit codes: 0 updated / no-op, 1 argument
/// error, 2 manifest error, 3 digest failure, 4 payload missing, 5 apply
/// failure (rolled back), 6 disabled by policy.

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>

#include "az/pa/platform.h"
#include "az/updater/updater.h"
#include "az/version.h"

namespace {

auto read_text_file(const std::filesystem::path &path, std::string &out) -> bool {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return false;
  }
  out.assign(std::istreambuf_iterator<char>(in),
             std::istreambuf_iterator<char>());
  return true;
}

}  // namespace

auto main(int argc, char **argv) -> int {
  std::filesystem::path install_dir;
  std::filesystem::path manifest_path;
  for (int i = 1; i + 1 < argc; i += 2) {
    if (std::strcmp(argv[i], "--install-dir") == 0) {
      install_dir = argv[i + 1];
    } else if (std::strcmp(argv[i], "--manifest") == 0) {
      manifest_path = argv[i + 1];
    } else {
      std::fprintf(stderr, "unknown argument: %s\n", argv[i]);
      return 1;
    }
  }
  if (install_dir.empty() || manifest_path.empty()) {
    std::fprintf(stderr,
                 "usage: aurorazip-updater.exe --install-dir <dir> --manifest <path>\n");
    return 1;
  }

  std::string document;
  if (!read_text_file(manifest_path, document)) {
    std::fprintf(stderr, "cannot read manifest: %s\n", manifest_path.string().c_str());
    return 2;
  }

  const az::updater::Refusal result =
      az::updater::run_update(document, az::version_string(), install_dir);
  const int exit_code = [&] {
    switch (result) {
    case az::updater::Refusal::None:
    case az::updater::Refusal::Current:
      return 0;
    case az::updater::Refusal::Disabled:
      return 6;
    case az::updater::Refusal::BadManifest:
      return 2;
    case az::updater::Refusal::BadDigest:
      return 3;
    case az::updater::Refusal::MissingPayload:
      return 4;
    case az::updater::Refusal::ApplyFailed:
      return 5;
    }
    return 5;
  }();
  std::printf("auroraupdater: %s\n", az::updater::refusal_label(result));
  return exit_code;
}
