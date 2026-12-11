/// @file src/core/error.cpp
/// @brief Error code to slug table (codespec/ARCHITECTURE.md §5).

#include "az/error.h"

namespace az {

auto to_slug(AzErrorCode code) noexcept -> const char * {
    switch (code) {
    case AzErrorCode::Unknown:
        return "unknown";
    case AzErrorCode::CliOptionInvalid:
        return "cli-option-invalid";
    case AzErrorCode::CliOptionConflict:
        return "cli-option-conflict";
    case AzErrorCode::CliActionRequired:
        return "cli-action-required";
    case AzErrorCode::JobspecInvalid:
        return "jobspec-invalid";
    case AzErrorCode::FormatUnsupported:
        return "format-unsupported";
    case AzErrorCode::FormatCorrupt:
        return "format-corrupt";
    case AzErrorCode::FormatCorruptPartial:
        return "format-corrupt-partial";
    case AzErrorCode::PathEscapeDetected:
        return "path-escape-detected";
    case AzErrorCode::CryptoWrongPassword:
        return "crypto-wrong-password";
    case AzErrorCode::CryptoHeadEncrypted:
        return "crypto-head-encrypted";
    case AzErrorCode::CryptoWeak:
        return "crypto-weak";
    case AzErrorCode::IoVolumeMissing:
        return "io-volume-missing";
    case AzErrorCode::IoDiskFull:
        return "io-disk-full";
    case AzErrorCode::IoPathTooLong:
        return "io-path-too-long";
    case AzErrorCode::IoCloudPlaceholder:
        return "io-cloud-placeholder";
    case AzErrorCode::EngineNotImplemented:
        return "engine-not-implemented";
    case AzErrorCode::OutOfMemory:
        return "out-of-memory";
    case AzErrorCode::CancelledByUser:
        return "cancel-by-user";
    case AzErrorCode::RiskyEntry:
        return "risky-entry";
    }
    return "unknown";
}

}  // namespace az
