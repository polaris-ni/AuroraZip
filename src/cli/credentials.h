/// @file src/cli/credentials.h
/// @brief Password acquisition for the CLI: file, inline (warned) and no-echo prompt
///        (FR-CLI-04, codespec/specification/02-cli.md §6).

#pragma once

#include <memory>
#include <string>

#include "az/crypto/password.h"

namespace az::cli {

/// @brief Load a password file (one trailing CRLF/LF is stripped, 64 KiB cap).
/// @param path File path.
/// @param out Receives a SecureBuffer on success.
/// @param error Human-readable failure detail.
/// @return true when the buffer is ready.
auto load_password_file(const std::string &path, std::shared_ptr<SecureBuffer> &out, std::string &error) -> bool;

/// @brief Prompt on the controlling terminal with echo disabled.
///
/// Falls back to a plain line read when stdin is redirected; the fallback is the only
/// path where the secret can be visible on screen, so callers keep the prompt on stderr.
/// @param out Receives a SecureBuffer on success.
/// @param error Human-readable failure detail.
/// @return true when the buffer is ready.
auto prompt_password(std::shared_ptr<SecureBuffer> &out, std::string &error) -> bool;

}  // namespace az::cli
