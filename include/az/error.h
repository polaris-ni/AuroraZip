#pragma once

/// @file az/error.h
/// @brief Engine error codes and structured error value (codespec/ARCHITECTURE.md §5).
///
/// The engine has a single failure channel: `Result<T>`. No exception crosses the
/// `azapi` boundary. Codes are slug-ified for logs, CLI stderr and JSON output.

#include <string>
#include <variant>

namespace az {

/// @brief Engine error codes (single source of truth; slugs are frozen contracts).
enum class AzErrorCode : int {
    Unknown = 0,
    CliOptionInvalid,        ///< command-line grammar rejected (exit 7)
    CliOptionConflict,       ///< mutually exclusive options both given (exit 7)
    CliActionRequired,       ///< no action command found (exit 7)
    JobspecInvalid,          ///< JobSpec fails schema validation (exit 7)
    FormatUnsupported,       ///< format has no path for this operation
    FormatCorrupt,           ///< archive structure damaged
    FormatCorruptPartial,    ///< damaged but partially recoverable (exit 1)
    PathEscapeDetected,      ///< sanitize_path refused the entry name
    CryptoWrongPassword,     ///< content key check failed
    CryptoHeadEncrypted,     ///< names unavailable without a password
    CryptoWeak,              ///< ZipCrypto-class weak encryption read
    IoVolumeMissing,         ///< split volume neighbour not found
    IoDiskFull,              ///< pre-flight space check failed
    IoPathTooLong,           ///< path exceeds the supported limit
    IoCloudPlaceholder,      ///< a cloud placeholder would have to hydrate before reading
    EngineNotImplemented,    ///< skeleton stage: capability not built yet
    OutOfMemory,             ///< dict x threads over allocation (exit 8)
    CancelledByUser,         ///< user cancel (exit 255)
    RiskyEntry,              ///< entry would run code when opened (FR-SEC-08 warning, exit 1)
};

/// @brief Stable slug for an error code (used in logs, events and JSON).
/// @param code Error code to translate.
/// @return Lowercase kebab-case slug; never null.
const char *to_slug(AzErrorCode code) noexcept;

/// @brief Structured error with a repair hint (mirrors the framework convention).
struct Error {
    AzErrorCode code = AzErrorCode::Unknown;  ///< machine-readable code
    std::string message;                      ///< human-readable description
    std::string suggestion;                   ///< optional fix hint for the user
    std::string where;                        ///< "file:line" of the origin, if known
};

/// @brief Build an error from a code plus message.
/// @param code Error code.
/// @param message Human-readable detail.
/// @param suggestion Repair hint (may be empty).
/// @return Populated Error value.
[[nodiscard]] inline auto make_error(AzErrorCode code, std::string message, std::string suggestion = {}) -> Error {
    Error e;
    e.code = code;
    e.message = std::move(message);
    e.suggestion = std::move(suggestion);
    return e;
}

/// @brief Value-or-error carrier; the only failure channel in the engine.
/// @tparam T Success payload type.
template <typename T>
class Result {
  public:
    /// @brief Success constructor.
    /// @param value Payload value (moved in).
    explicit Result(T value) : data_(std::move(value)) {}
    /// @brief Failure constructor.
    /// @param err Structured error.
    explicit Result(Error err) : data_(std::move(err)) {}

    /// @brief Whether the result holds a value.
    /// @return true on success.
    [[nodiscard]] auto ok() const noexcept -> bool { return std::holds_alternative<T>(data_); }
    /// @brief Boolean view of ok().
    /// @return true on success.
    explicit operator bool() const noexcept { return ok(); }
    /// @brief Success payload.
    /// @return Const reference to the stored value.
    /// @note Undefined behaviour when ok() is false; check first.
    [[nodiscard]] auto value() const noexcept -> const T & { return std::get<T>(data_); }
    /// @brief Success payload (mutable view).
    /// @return Reference to the stored value.
    [[nodiscard]] auto value() noexcept -> T & { return std::get<T>(data_); }
    /// @brief Failure detail.
    /// @return Const reference to the stored error.
    /// @note Undefined behaviour when ok() is true.
    [[nodiscard]] auto error() const noexcept -> const Error & { return std::get<Error>(data_); }

    /// @brief Named success factory.
    /// @param value Payload.
    /// @return Result holding the value.
    [[nodiscard]] static auto success(T value) -> Result<T> { return Result<T>(std::move(value)); }
    /// @brief Named failure factory.
    /// @param err Structured error.
    /// @return Result holding the error.
    [[nodiscard]] static auto failure(Error err) -> Result<T> { return Result<T>(std::move(err)); }

  private:
    std::variant<T, Error> data_;
};

/// @brief Value-less specialization for operations that only succeed or fail.
template <>
class Result<void> {
  public:
    Result() noexcept = default;
    /// @brief Failure constructor.
    /// @param err Structured error.
    explicit Result(Error err) : ok_(false), err_(std::move(err)) {}

    /// @brief Whether the operation succeeded.
    /// @return true on success.
    [[nodiscard]] auto ok() const noexcept -> bool { return ok_; }
    /// @brief Boolean view of ok().
    /// @return true on success.
    explicit operator bool() const noexcept { return ok_; }
    /// @brief Failure detail.
    /// @return Const reference to the stored error.
    [[nodiscard]] auto error() const noexcept -> const Error & { return err_; }

    /// @brief Named success factory.
    /// @return Result in the success state.
    [[nodiscard]] static auto success() -> Result<void> { return Result<void>{}; }
    /// @brief Named failure factory.
    /// @param err Structured error.
    /// @return Result holding the error.
    [[nodiscard]] static auto failure(Error err) -> Result<void> { return Result<void>(std::move(err)); }

  private:
    bool ok_ = true;
    Error err_;
};

}  // namespace az
