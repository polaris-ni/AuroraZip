/// @file tests/utest_pa.cpp
/// @brief Platform facade unit tests (TASK.md T6.5).
///
/// DPAPI round-trips run under the current user profile; corrupt/foreign blobs
/// and wrong entropy must fail. CSPRNG checks live on az_core; here we only
/// assert the facade forwards without degrading.

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "az/pa/platform.h"

namespace {

int failures = 0;

void expect(bool condition, const char *what) {
  if (!condition) {
    std::cerr << "FAIL: " << what << '\n';
    ++failures;
  }
}

auto as_bytes(const std::string &text) -> std::vector<std::uint8_t> {
  return {text.begin(), text.end()};
}

auto as_string(const std::vector<std::uint8_t> &bytes) -> std::string {
  return {bytes.begin(), bytes.end()};
}

} // namespace

auto main() -> int {
  expect(az::pa::os_label() == "windows", "OS label identifies windows");
  expect(az::pa::current_os() == az::pa::Os::Windows, "OS family detects windows");
  expect(az::pa::physical_memory_bytes() > 0, "physical memory probe returns a value");

  unsigned char first[32] = {};
  unsigned char second[32] = {};
  expect(az::pa::fill_random(first, sizeof(first)).ok(), "CSPRNG fills the first buffer");
  expect(az::pa::fill_random(second, sizeof(second)).ok(), "CSPRNG fills the second buffer");
  expect(std::memcmp(first, second, sizeof(first)) != 0, "two CSPRNG draws differ");

  // DPAPI round-trip with additional entropy (the vault pattern, 05 §6).
  const std::string secret = "archive-password-42";
  const std::vector<std::uint8_t> entropy = as_bytes("aurorazip/vault/v1");
  auto sealed = az::pa::dpapi_protect(as_bytes(secret), entropy);
  expect(sealed.ok(), "dpapi_protect succeeds");
  if (sealed.ok()) {
    expect(!sealed.value().empty() && sealed.value() != as_bytes(secret),
           "the ciphertext differs from the plaintext");
    auto opened = az::pa::dpapi_unprotect(sealed.value(), entropy);
    expect(opened.ok() && as_string(opened.value()) == secret, "round-trip restores the secret");

    auto wrong_entropy = az::pa::dpapi_unprotect(sealed.value(), as_bytes("other"));
    expect(!wrong_entropy.ok(), "mismatched entropy refuses to decrypt");

    auto corrupt = sealed.value();
    if (!corrupt.empty()) {
      corrupt[corrupt.size() / 2] ^= 0xFF;
    }
    auto broken = az::pa::dpapi_unprotect(corrupt, entropy);
    expect(!broken.ok(), "a corrupted blob refuses to decrypt");
  }

  // Empty-input symmetry.
  auto empty_sealed = az::pa::dpapi_protect({});
  expect(empty_sealed.ok(), "dpapi_protect accepts empty input");
  if (empty_sealed.ok()) {
    auto empty_opened = az::pa::dpapi_unprotect(empty_sealed.value(), entropy);
    // The empty round-trip uses no entropy on both sides.
    auto empty_opened_plain = az::pa::dpapi_unprotect(empty_sealed.value(), {});
    expect((empty_opened.ok() && empty_opened.value().empty()) ||
               (empty_opened_plain.ok() && empty_opened_plain.value().empty()),
           "empty input round-trips");
  }

  // Secure erase (FR-SEC-07): overwrite + truncate + delete, idempotent.
  {
    std::error_code ec;
    const auto dir = std::filesystem::temp_directory_path() / "az_pa_erase";
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);
    const auto file = dir / "scratch.bin";
    {
      std::ofstream out(file, std::ios::binary | std::ios::trunc);
      const std::string payload(150 * 1024, 'S');  // spans a 64 KiB chunk boundary
      out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }
    expect(std::filesystem::exists(file), "erase fixture is written");
    expect(az::pa::secure_erase(file).ok(), "secure_erase succeeds");
    expect(!std::filesystem::exists(file), "secure_erase removes the file");
    expect(az::pa::secure_erase(file).ok(), "erasing a missing file is a no-op success");
    std::filesystem::remove_all(dir, ec);
  }

  if (failures != 0) {
    std::cerr << failures << " pa test(s) failed\n";
    return 1;
  }
  std::cout << "pa facade passed\n";
  return 0;
}
