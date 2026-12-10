#pragma once

/// @file az/pa/platform.h
/// @brief Platform abstraction facade (codespec/specification/04 §5, ARCHITECTURE §1).
///
/// The engine never calls OS APIs directly; it goes through this facade so the
/// macOS / Linux implementations (TASK.md M3) can be dropped in unchanged.
/// Scope actually owned here (2026-12, TASK.md T6.5): OS detection, CSPRNG
/// forwarding, a physical-memory probe, and DPAPI protect/unprotect for the
/// future password vault (05 §6). What deliberately lives elsewhere:
/// - timestamps / permissions: `std::filesystem` in the engine (cross-platform);
/// - cloud placeholders: `az::io::path` (`io-cloud-placeholder`, T1.13);
/// - user notifications: aurora `NotificationCenter` (GUI-side).

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "az/error.h"

namespace az::pa {

/// @brief Operating system family.
enum class Os : int {
  Windows = 0, ///< Microsoft Windows (shipping target)
  MacOS = 1,   ///< Apple macOS (M3)
  Linux = 2,   ///< Linux (M3)
  Unknown = 3, ///< unrecognized platform
};

/// @brief Detect the current OS family at run time.
/// @return OS label.
[[nodiscard]] auto current_os() noexcept -> Os;

/// @brief Human-readable OS label used in diagnostics banners.
/// @return "windows" / "macos" / "linux" / "unknown".
[[nodiscard]] auto os_label() -> std::string;

/// @brief Fill a buffer with cryptographically strong random bytes.
///
/// Forwards to `crypto::fill_random` (az_core): Windows `BCryptGenRandom`,
/// POSIX kernel entropy. No entropy means a hard failure, never a user-space
/// PRNG fallback (SRS §3.4).
/// @param out Destination buffer.
/// @param length Byte count.
/// @return Success, or an error when no entropy source is reachable.
[[nodiscard]] auto fill_random(unsigned char *out, std::size_t length) -> Result<void>;

/// @brief Total physical memory in bytes (dictionary sizing hint, FR-CMP-02).
/// @return Byte count, or 0 when unavailable.
[[nodiscard]] auto physical_memory_bytes() -> std::uint64_t;

/// @brief Protect bytes with the OS user-scoped secret store.
///
/// Windows: DPAPI `CryptProtectData` (user domain, optional additional
/// entropy). The ciphertext is bound to the current user profile; it cannot be
/// decrypted on another machine or by another user. This is the storage
/// primitive for the password vault (05 §6); callers must never persist
/// plaintext secrets. macOS/Linux are M3 deliverables (Keychain/libsecret) and
/// currently return `EngineNotImplemented`.
/// @param plaintext Bytes to protect (may be empty).
/// @param entropy Optional extra entropy mixed into the key derivation; the
///        same value must be passed to dpapi_unprotect.
/// @return Ciphertext (possibly empty for empty input), or an error.
[[nodiscard]] auto dpapi_protect(const std::vector<std::uint8_t> &plaintext,
                                 const std::vector<std::uint8_t> &entropy = {})
    -> Result<std::vector<std::uint8_t>>;

/// @brief Reverse dpapi_protect under the same user profile.
/// @param ciphertext Bytes produced by dpapi_protect.
/// @param entropy The extra entropy used when protecting (may be empty).
/// @return Plaintext, or an error when the blob is corrupt, foreign, or the
///         entropy differs.
[[nodiscard]] auto dpapi_unprotect(const std::vector<std::uint8_t> &ciphertext,
                                   const std::vector<std::uint8_t> &entropy = {})
    -> Result<std::vector<std::uint8_t>>;

/// @brief Whether the enterprise policy disables automatic updates (FR-DEP-04).
///
/// Reads `HKLM\SOFTWARE\Policies\AuroraZip\DisableUpdates` (DWORD, nonzero =
/// disabled). A missing key or value means "not managed" and returns false —
/// enterprise policy can only ever restrict, never enable (ARCH §7).
[[nodiscard]] auto policy_disables_updates() noexcept -> bool;

/// @brief Whether the enterprise policy disables telemetry/analytics.
///
/// Same mechanism with `DisableTelemetry` (FR-DEP-06); when set, the runtime
/// telemetry gate stays closed regardless of the user preference.
[[nodiscard]] auto policy_disables_telemetry() noexcept -> bool;

}  // namespace az::pa
