/// @file src/core/version.cpp
/// @brief Version string implementation. Platform is derived at compile time from
///        predefined macros only inside this file (engine stays platform-agnostic).

#include "az/version.h"

namespace az {

namespace {

[[nodiscard]] auto platform_label() noexcept -> const char * {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

}  // namespace

auto version_string() -> std::string {
#ifdef AZ_VERSION
    return AZ_VERSION;
#else
    return "0.1.0";
#endif
}

auto build_banner() -> std::string {
    std::string out{kProduct};
    out += ' ';
    out += version_string();
    out += " (";
    out += platform_label();
    out += ')';
    return out;
}

}  // namespace az
