#pragma once

/// @file az/format/format.h
/// @brief Container (archive format) registry, product-owned.
///
/// The framework ships no container semantics (no central directory, no entries, no
/// encryption, no volumes), so AuroraZip owns this layer entirely (codespec/DESIGN.md
/// AZ-DES-03, specification/01 §2).

#include <cstdint>
#include <string>
#include <vector>

#include "az/error.h"

namespace az::format {

/// @brief Container identifiers, one row of SPEC.md appendix A.
enum class Format : int {
    Unknown = 0,
    Zip,      ///< read + write
    SevenZip, ///< read + write
    Tar,      ///< read + write
    Gzip,     ///< read + write (single stream container)
    BZip2,
    Xz,
    Zstd,
    Lz4,
    Brotli,
    Cab,
    Iso,
    Wim,
    Esd,
    Chm,       ///< decode only
    Vhd,       ///< decode only
    Rar4,      ///< decode only, unRAR licence (SPEC.md table 3-4)
    Rar5,      ///< decode only, unRAR licence
    Rpm,       ///< decode only: lead/headers + cpio payload (TASK.md T1.6)
    Deb,       ///< decode only: ar wrapper around control/data tarballs (TASK.md T1.6)
    Cpio,      ///< decode only: newc/crc/odc record stream (TASK.md T1.6)
    Ar,        ///< decode only: member list, also the `.deb`/`.a` base (TASK.md T1.6)
    Msi,       ///< decode only: CFB compound file streams (TASK.md T1.6 third batch)
};

/// @brief What a container supports, so the CLI/GUI can pre-check options (AZ-CORE-02).
struct Caps {
    bool can_create = false;      ///< a writer exists (RAR never does, invariant in type)
    bool can_extract = false;     ///< a reader exists
    bool can_encrypt = false;     ///< supports an encryption layer
    bool encrypts_names = false;  ///< supports header/name encryption
    bool solid = false;           ///< supports solid blocks
    bool volumes = false;         ///< supports split archives
    const char *extension = "";   ///< canonical extension without the dot
};

/// @brief Classify a file from its leading bytes.
///
/// Sniff order follows codespec/specification/01 §2: magic number first, extension as
/// the fallback. `header` may be shorter than a full magic sequence.
/// @param header First bytes of the file (may be empty).
/// @param path_hint File name used only for the extension fallback.
/// @return Detected format, Format::Unknown when nothing matches.
[[nodiscard]] auto probe(const std::vector<uint8_t> &header, const std::string &path_hint) -> Format;

/// @brief Capability record for a format.
/// @param format Format to query.
/// @return Caps; all-false for Format::Unknown.
[[nodiscard]] auto caps_of(Format format) noexcept -> const Caps &;

/// @brief Canonical slug of a format ("7z", "zip", ...).
/// @param format Format to name.
/// @return Stable lowercase slug.
[[nodiscard]] auto slug(Format format) noexcept -> const char *;

/// @brief Resolve a slug (as given by `-f/--format`).
/// @param name Slug text.
/// @param out Format written on success.
/// @return false for an unknown slug.
auto from_slug(const std::string &name, Format &out) noexcept -> bool;

/// @brief Whether a container can be created by this product.
///
/// Structural constraint: RAR and Rar5 report false because no writer entry exists in
/// the registry (01 §2, 05 §1) -- callers cannot "try and see".
/// @param format Format to check.
/// @return true when a writer is registered.
auto can_create(Format format) noexcept -> bool;

/// @brief Validate that a JobSpec format name is create-capable.
/// @param slug Format name from the command line (empty = infer).
/// @return Success, or FormatUnsupported naming the readable-but-not-writable format.
[[nodiscard]] auto ensure_creatable(const std::string &format_name) -> Result<void>;

/// @brief Validate that a format name is extract-capable (AZ-CORE-02 read side).
///
/// The symmetric guard of `ensure_creatable`: used before a task is scheduled so a
/// never-readable format reports `format-unsupported` (exit 7) instead of surfacing a
/// pipeline gap. Unknown and empty names pass through -- the extension fallback and
/// probe own that decision.
/// @param format_name Format name from the command line (empty = infer).
/// @return Success, or FormatUnsupported for a create-only format.
[[nodiscard]] auto ensure_extractable(const std::string &format_name) -> Result<void>;

}  // namespace az::format
