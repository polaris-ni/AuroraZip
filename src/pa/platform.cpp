/// @file src/pa/platform.cpp
/// @brief Platform abstraction facade, Windows implementation (04 §5, T6.5).
///
/// The engine never calls OS APIs directly; it goes through this facade so the
/// macOS / Linux implementations (TASK.md M3) can be dropped in unchanged.
/// The header documents what belongs here versus what lives in the engine's
/// io layer or in aurora.

#include "az/pa/platform.h"

#include <string>

#include "az/crypto/cipher.h"

#ifdef _WIN32
// clang-format off
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dpapi.h>
// clang-format on
#endif

namespace az::pa {

auto current_os() noexcept -> Os {
#if defined(_WIN32)
    return Os::Windows;
#elif defined(__APPLE__)
    return Os::MacOS;
#elif defined(__linux__)
    return Os::Linux;
#else
    return Os::Unknown;
#endif
}

auto os_label() -> std::string {
    switch (current_os()) {
    case Os::Windows:
        return "windows";
    case Os::MacOS:
        return "macos";
    case Os::Linux:
        return "linux";
    case Os::Unknown:
        break;
    }
    return "unknown";
}

auto fill_random(unsigned char *out, std::size_t length) -> Result<void> {
    if (out == nullptr) {
        return Result<void>::failure(make_error(AzErrorCode::Unknown, "null destination buffer"));
    }
    // The entropy source lives on az_core (05 §1); this entry point is the public name the
    // platform layer and the C ABI expose, so callers outside the engine still get the same
    // CSPRNG instead of a second implementation (TASK.md T2.4).
    return crypto::fill_random(out, length);
}

#ifdef _WIN32

auto physical_memory_bytes() -> std::uint64_t {
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status) == 0) {
        return 0;
    }
    return static_cast<std::uint64_t>(status.ullTotalPhys);
}

/// @brief Run one DPAPI call and copy the LOCAL-allocated blob into a vector.
[[nodiscard]] auto dpapi_call(bool protect, const std::vector<std::uint8_t> &input,
                              const std::vector<std::uint8_t> &entropy)
    -> Result<std::vector<std::uint8_t>> {
    DATA_BLOB in{};
    in.pbData = const_cast<BYTE *>(input.data());
    in.cbData = static_cast<DWORD>(input.size());
    DATA_BLOB entropy_blob{};
    DATA_BLOB *entropy_arg = nullptr;
    if (!entropy.empty()) {
        entropy_blob.pbData = const_cast<BYTE *>(entropy.data());
        entropy_blob.cbData = static_cast<DWORD>(entropy.size());
        entropy_arg = &entropy_blob;
    }
    DATA_BLOB out{};
    const BOOL ok = protect ? CryptProtectData(&in, L"AuroraZip", entropy_arg, nullptr, nullptr, 0, &out)
                            : CryptUnprotectData(&in, nullptr, entropy_arg, nullptr, nullptr, 0, &out);
    if (ok == 0) {
        const DWORD error = GetLastError();
        return Result<std::vector<std::uint8_t>>::failure(make_error(
            AzErrorCode::Unknown, "dpapi call failed (win32 error " + std::to_string(error) + ")",
            "the blob may be corrupt, foreign, or the entropy may differ"));
    }
    std::vector<std::uint8_t> bytes(out.pbData, out.pbData + out.cbData);
    LocalFree(out.pbData);
    return Result<std::vector<std::uint8_t>>::success(std::move(bytes));
}

auto dpapi_protect(const std::vector<std::uint8_t> &plaintext,
                   const std::vector<std::uint8_t> &entropy) -> Result<std::vector<std::uint8_t>> {
    // CryptProtectData rejects zero-length blobs; an empty secret stays empty.
    if (plaintext.empty()) {
        return Result<std::vector<std::uint8_t>>::success(std::vector<std::uint8_t>{});
    }
    return dpapi_call(true, plaintext, entropy);
}

auto dpapi_unprotect(const std::vector<std::uint8_t> &ciphertext,
                     const std::vector<std::uint8_t> &entropy) -> Result<std::vector<std::uint8_t>> {
    if (ciphertext.empty()) {
        return Result<std::vector<std::uint8_t>>::success(std::vector<std::uint8_t>{});
    }
    return dpapi_call(false, ciphertext, entropy);
}

#else  // POSIX placeholder (M3: Keychain / libsecret)

auto physical_memory_bytes() -> std::uint64_t {
    return 0;  // M3: sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE)
}

auto dpapi_protect(const std::vector<std::uint8_t> &plaintext,
                   const std::vector<std::uint8_t> &entropy) -> Result<std::vector<std::uint8_t>> {
    static_cast<void>(plaintext);
    static_cast<void>(entropy);
    return Result<std::vector<std::uint8_t>>::failure(make_error(
        AzErrorCode::EngineNotImplemented, "os secret store is a macOS/Linux M3 deliverable"));
}

auto dpapi_unprotect(const std::vector<std::uint8_t> &ciphertext,
                     const std::vector<std::uint8_t> &entropy) -> Result<std::vector<std::uint8_t>> {
    static_cast<void>(ciphertext);
    static_cast<void>(entropy);
    return Result<std::vector<std::uint8_t>>::failure(make_error(
        AzErrorCode::EngineNotImplemented, "os secret store is a macOS/Linux M3 deliverable"));
}

#endif

/// @brief Read one enterprise policy DWORD under Policies\AuroraZip.
///
/// Only HKLM (machine administrators own policy); a missing key or value
/// means "not managed" and yields false. Policy may restrict only.
[[nodiscard]] auto policy_flag(const char *value_name) noexcept -> bool {
#if defined(_WIN32)
  DWORD data = 0;
  DWORD size = sizeof(data);
  const LSTATUS status = RegGetValueA(
      HKEY_LOCAL_MACHINE, "SOFTWARE\\Policies\\AuroraZip", value_name,
      RRF_RT_REG_DWORD, nullptr, &data, &size);
  return status == ERROR_SUCCESS && data != 0;
#else
  (void)value_name;
  return false;
#endif
}

auto policy_disables_updates() noexcept -> bool { return policy_flag("DisableUpdates"); }

auto policy_disables_telemetry() noexcept -> bool { return policy_flag("DisableTelemetry"); }

}  // namespace az::pa
