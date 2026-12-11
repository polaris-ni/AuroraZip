#include "az/exit_map.h"

namespace az {

auto exit_for(AzErrorCode code) -> AzExit {
    switch (code) {
    case AzErrorCode::CliOptionInvalid:
    case AzErrorCode::CliOptionConflict:
    case AzErrorCode::CliActionRequired:
    case AzErrorCode::JobspecInvalid:
        return AzExit::CommandLine;
    case AzErrorCode::FormatCorruptPartial:
    case AzErrorCode::CryptoWeak:
    case AzErrorCode::RiskyEntry:
        return AzExit::Warning;
    case AzErrorCode::OutOfMemory:
        return AzExit::OutOfMemory;
    case AzErrorCode::CancelledByUser:
        return AzExit::Cancelled;
    case AzErrorCode::Unknown:
    case AzErrorCode::FormatUnsupported:
    case AzErrorCode::FormatCorrupt:
    case AzErrorCode::PathEscapeDetected:
    case AzErrorCode::CryptoWrongPassword:
    case AzErrorCode::CryptoHeadEncrypted:
    case AzErrorCode::IoVolumeMissing:
    case AzErrorCode::IoDiskFull:
    case AzErrorCode::IoPathTooLong:
    case AzErrorCode::IoCloudPlaceholder:
    case AzErrorCode::EngineNotImplemented:
        return AzExit::Fatal;
    }
    return AzExit::Fatal;  // new codes must opt into a class explicitly
}

auto exit_for(const Error &error) -> AzExit {
    return exit_for(error.code);
}

auto exit_name(AzExit exit) -> std::string_view {
    switch (exit) {
    case AzExit::Ok:
        return "ok";
    case AzExit::Warning:
        return "warning";
    case AzExit::Fatal:
        return "fatal";
    case AzExit::CommandLine:
        return "command-line";
    case AzExit::OutOfMemory:
        return "out-of-memory";
    case AzExit::Cancelled:
        return "cancelled";
    }
    return "unknown";
}

}  // namespace az
