/// @file src/pa/platform.cpp
/// @brief Platform abstraction stub (codespec/specification/04 §5).
///
/// The engine never calls OS APIs directly; it goes through this façade so the
/// macOS / Linux implementations (TASK.md T9.4) can be dropped in unchanged.

#include <cstddef>
#include <string>

#include "az/error.h"

namespace az::pa {

/// @brief Operating system family label.
enum class Os : int { Windows, MacOS, Linux, Unknown };

/// @brief Detect the current OS family at run time.
/// @return OS label.
[[nodiscard]] auto current_os() noexcept -> Os;

/// @brief Human-readable OS label used in diagnostics banners.
/// @return "windows" / "macos" / "linux" / "unknown".
[[nodiscard]] auto os_label() -> std::string;

/// @brief Fill a buffer with cryptographically strong random bytes.
///
/// Windows uses BCryptGenRandom; the POSIX path reads the system entropy source.
/// @param out Destination buffer.
/// @param length Byte count.
/// @return Success, or an error when no entropy source is reachable.
[[nodiscard]] auto fill_random(unsigned char *out, std::size_t length) -> Result<void>;

/// @brief Total physical memory in bytes (dictionary sizing hint, FR-CMP-02).
/// @return Byte count, or 0 when unavailable.
[[nodiscard]] auto physical_memory_bytes() -> std::size_t;

}  // namespace az::pa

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
#if defined(_WIN32)
    // BCryptGenRandom is the approved CSPRNG entry point (SPEC.md table 3-4).
    // Linked via the bcrypt import library; wired up with the crypto module.
    return Result<void>::failure(
        make_error(AzErrorCode::EngineNotImplemented, "CSPRNG bridge lands with TASK.md T2.4"));
#else
    return Result<void>::failure(
        make_error(AzErrorCode::EngineNotImplemented, "POSIX entropy bridge lands with TASK.md T9.4"));
#endif
}

auto physical_memory_bytes() -> std::size_t {
    // Memory probe belongs to the pre-flight checker (TASK.md T1.8).
    return 0;
}

}  // namespace az::pa
