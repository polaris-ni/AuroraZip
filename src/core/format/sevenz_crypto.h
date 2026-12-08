#pragma once

/// @file src/core/format/sevenz_crypto.h
/// @brief Self-owned 7z header parsing and AES-256 decryption (TASK.md T2.1 batch 2).
///
/// The linked 7z SDK C decoder (`7zDec.c`) has no AES entry: `SzArEx_Open` fails when
/// the header itself is encrypted, and `SzArEx_Extract` fails on encrypted folders. The
/// engine therefore parses the 7z header itself, removes only the AES step, and hands
/// the remaining coder chain back to the SDK. This header is internal to
/// `src/core/format` and is not part of the installed surface.

#include <string>

#include "az/crypto/password.h"
#include "az/error.h"

namespace az::format::sevenzip {

/// @brief Outcome of preparing an encrypted 7z archive for the SDK decoder.
struct CryptoPrep {
    /// Temporary archive that replaces the original for SDK parsing; empty when the
    /// original is already readable (compressed-but-not-encrypted headers decode fine in
    /// the SDK).
    std::string copy_path;
    bool header_encrypted = false;   ///< names/metadata sat behind AES
    bool content_encrypted = false;  ///< at least one main folder was AES coded
};

/// @brief Write an SDK-readable temporary archive when AES blocks the C decoder.
///
/// Only the AES steps are undone here: an encrypted header is decrypted and its
/// LZMA/LZMA2/Copy stage decoded into a plain header, and every encrypted main folder
/// has its pack stream decrypted in place. The rewritten header keeps the remaining
/// coders (LZMA2/PPMD/BCJ2/...) and all FilesInfo/SubStreamsInfo bytes, so the SDK still
/// performs the actual decompression.
/// @param path Archive path.
/// @param password Password reference, null when the caller supplied none.
/// @return Prep outcome; `CryptoHeadEncrypted` when a header needs a missing password,
///         `CryptoWrongPassword` when it does not decode with the supplied one,
///         `FormatUnsupported` for folder graphs this path does not rewrite (BCJ2+AES).
auto prepare_encrypted_copy(const std::string &path, PasswordRef password) -> Result<CryptoPrep>;

}  // namespace az::format::sevenzip
