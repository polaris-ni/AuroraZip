/// @file utest_vault.cpp
/// @brief 密码库（FR-SEC-06）往返与容错。
#include "az/pa/vault.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

int g_failures = 0;

void check(bool ok, const char *what) {
  if (!ok) {
    std::printf("FAIL %s\n", what);
    ++g_failures;
  }
}

auto read_text(const std::filesystem::path &p) -> std::string {
  std::ifstream in(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

int main() {
#if !defined(_WIN32)
  std::printf("utest_vault: skipped (DPAPI is Windows-only)\n");
  return 0;
#else
  const auto dir = std::filesystem::temp_directory_path() / "az_vault_test";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  const auto file = dir / "vault.json";

  az::pa::Vault vault(file);
  auto loaded = vault.load();
  check(static_cast<bool>(loaded) && !loaded.value(), "missing file loads as empty");

  vault.set("photos.zip", "hunter2-alpha");
  vault.set("backup.7z", "correct horse battery");
  vault.set("photos.zip", "hunter2-beta");  // 同名覆盖
  check(vault.size() == 2, "set replaces instead of duplicating");
  check(vault.find("photos.zip").value_or("") == "hunter2-beta", "find returns latest secret");
  check(!vault.find("absent.zip").has_value(), "find misses unknown archive");

  auto saved = vault.save();
  check(static_cast<bool>(saved), "save succeeds");
  const std::string cipher_text = read_text(file);
  check(cipher_text.find("hunter2-beta") == std::string::npos, "plaintext never hits the file");
  check(cipher_text.find("\"data\":\"") != std::string::npos, "file carries the data field");

  az::pa::Vault reopened(file);
  auto again = reopened.load();
  check(static_cast<bool>(again) && again.value(), "existing file loads");
  check(reopened.size() == 2, "entries survive a round trip");
  check(reopened.find("backup.7z").value_or("") == "correct horse battery", "secret survives");
  check(reopened.erase("photos.zip"), "erase hits");
  check(!reopened.erase("photos.zip"), "erase misses after removal");
  check(static_cast<bool>(reopened.save()), "save after erase succeeds");
  az::pa::Vault third(file);
  check(static_cast<bool>(third.load()), "third load succeeds");
  check(third.size() == 1, "erase persisted");

  {
    std::ofstream broken(file, std::ios::binary | std::ios::trunc);
    broken << "not a vault\n";
  }
  az::pa::Vault bad(file);
  check(!static_cast<bool>(bad.load()), "garbage file is rejected");

  std::filesystem::remove_all(dir, ec);
  if (g_failures != 0) {
    std::printf("%d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("utest_vault: all checks passed\n");
  return 0;
#endif
}
