#pragma once

/// @file az/format/archive.h
/// @brief Container read/write abstraction (codespec/specification/01 §2, AZ-CORE-01).
///
/// Every container (zip, 7z, tar, ...) implements these two interfaces. The pipeline
/// above (task scheduling, progress, overwrite policy) only ever sees them, which is
/// what keeps format work independent from the CLI/GUI/Shell paths (invariant I-2).
///
/// `DecompressSink` follows AZ-CORE-01 as the object handed back by `open_entry`: it is
/// the delivery channel for one entry's decompressed bytes, read pull-style so the
/// caller controls buffering, progress accounting and the cancel check at block
/// boundaries (ARCHITECTURE.md §3.1).
///
/// Password handling is by `PasswordRef` only: the engine never copies password storage,
/// and containers that take no password ignore the reference (05 §4).

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "az/crypto/password.h"
#include "az/error.h"
#include "az/format/format.h"

namespace az::format {

/// @brief What one archive entry represents.
enum class EntryKind : int {
    File = 0,  ///< regular file
    Directory, ///< directory member
    Symlink,   ///< symbolic link (target stored in `link_target`)
    Other,     ///< fifo, socket, device node, ...
};

/// @brief Metadata for a single entry, both directions.
///
/// Sizes are `int64_t` throughout the engine so archives past 4 GB and ZIP64 cases stay
/// representable (01 §8). Paths are UTF-8 with '/' separators; the write side must have
/// produced them through `sanitize_path()` (invariant I-5, landed in TASK.md T2.2).
struct EntryInfo {
    std::string path;              ///< UTF-8 entry name, '/' separated, no drive letter
    /// Container declared these name bytes UTF-8 (zip general-purpose bit 11, tar PAX
    /// `path=`, every 7z name after the UTF-16LE conversion). Readers set it; the
    /// codepage layer trusts it before any heuristic (01 §7).
    bool name_utf8 = false;
    EntryKind kind = EntryKind::File;
    int64_t size = -1;             ///< uncompressed bytes; -1 when unknown before reading
    int64_t packed_size = -1;      ///< stored bytes; -1 when unknown
    uint32_t crc32 = 0;            ///< payload checksum, valid when `has_crc`
    bool has_crc = false;
    uint64_t mtime = 0;            ///< modification time, Unix seconds UTC
    uint32_t mode = 0;             ///< POSIX permission bits when the container carries them
    uint32_t win_attributes = 0;   ///< Windows FILE_ATTRIBUTE_* bits when the container carries them
    /// Self-relative Windows SECURITY_DESCRIPTOR (DACL + owner/group), empty when absent.
    /// zip carries it in the Info-ZIP "SD" extra field (0x4453); restore is best-effort.
    std::string ntfs_acl;
    std::string codec;             ///< per-entry codec slug; empty = stored
    std::string link_target;       ///< symlink target, empty for other kinds
    bool encrypted = false;        ///< entry payload is encrypted
    bool header_encrypted = false; ///< name/metadata unavailable without a password
};

/// @brief Whole-archive facts, the data source for `-i/--info` and the repair tool.
struct ArchiveMeta {
    Format format = Format::Unknown;
    int64_t total_size = -1;   ///< sum of uncompressed sizes; -1 when not scanned
    int64_t packed_size = -1;  ///< stored bytes of payload
    uint64_t entry_count = 0;
    bool solid = false;            ///< entries share compression state
    bool encrypted_names = false;  ///< header/name encryption in use
    bool volumes = false;          ///< part of a split set
    std::string comment;           ///< archive comment slot (FR-TOOL-07)
    bool truncated = false;        ///< structure ended early; see FormatCorruptPartial
    /// The index was rebuilt by scanning entry headers because the container's own
    /// directory was unreadable (FR-TOOL-04). The listing is then what the scan could
    /// prove, not what the writer recorded, and callers must say so in their reports.
    bool index_rebuilt = false;
};

/// @brief Pull source over one entry's decompressed bytes.
///
/// `read()` returns decoded plaintext, never compressed bytes, so nothing above this
/// layer needs codec knowledge. Implementations validate the entry checksum in
/// `finish()` and report `FormatCorrupt` from there.
class DecompressSink {
  public:
    virtual ~DecompressSink() = default;

    /// @brief Produce up to `want` plaintext bytes.
    /// @param out Destination buffer of at least `want` bytes.
    /// @param want Bytes requested.
    /// @param got Written byte count on success; 0 means end of entry.
    /// @return Result, FormatCorrupt on damaged payload.
    virtual auto read(uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> = 0;

    /// @brief Drain the remainder, then validate the entry checksum.
    /// @return Result; CryptoWrongPassword when a password was wrong for this entry.
    virtual auto finish() -> Result<void> = 0;

    /// @brief Bytes delivered so far.
    /// @return Running plaintext count for progress accounting.
    [[nodiscard]] virtual auto bytes_done() const noexcept -> uint64_t = 0;
};

/// @brief Read side of a container: enumerate, then extract entry by entry.
class IArchiveReader {
  public:
    virtual ~IArchiveReader() = default;

    /// @brief All entries in archive order.
    /// @return Entry metadata list, or FormatCorrupt when the structure is unreadable.
    virtual auto list() -> Result<std::vector<EntryInfo>> = 0;

    /// @brief Open one entry for reading.
    /// @param idx Index into the `list()` result.
    /// @param password Password reference, null when the archive is not encrypted.
    /// @return Sink delivering plaintext, or JobspecInvalid for an out-of-range index.
    virtual auto open_entry(std::size_t idx, const PasswordRef &password) -> Result<std::unique_ptr<DecompressSink>> = 0;

    /// @brief Whole-archive facts.
    /// @return Meta, or an error when the archive header is damaged.
    [[nodiscard]] virtual auto meta() const -> Result<ArchiveMeta> = 0;

    /// @brief Whether this container can rebuild a damaged index (FR-TOOL-04).
    ///
    /// Reported honestly: containers that cannot promise recovery say false, so the
    /// repair tool never overstates what it can do (01 §10).
    /// @return true when a repair path exists.
    [[nodiscard]] virtual auto supports_repair() const -> bool { return false; }
};

/// @brief Byte source handed to the writer by the caller (file, buffer, ...).
///
/// The writer pulls, which lets the io layer keep a 4 MB ring buffer and a cancel check
/// without the container knowing where bytes come from (01 §6).
class ByteReader {
  public:
    virtual ~ByteReader() = default;

    /// @brief Fill up to `want` bytes from the source.
    /// @param out Destination buffer of at least `want` bytes.
    /// @param want Bytes requested.
    /// @param got Written byte count; 0 means end of source.
    /// @return Result carrying the underlying read error.
    virtual auto read(uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> = 0;
};

/// @brief Settings for creating an archive, the subset a container needs up front.
struct CreateOptions {
    int level = 5;             ///< 0-9, mapped by the container to its own scale
    std::string codec;         ///< requested codec slug, empty = container default
    std::string comment;       ///< archive comment slot, may be empty
    bool store_mtime = true;   ///< FR-CMP-06
    std::string volume_size;   ///< split size spec, empty = no volumes (01 §8)
    bool solid = true;         ///< share one compression block across entries (01 §3.2)
    std::size_t solid_block = 0; ///< entries per solid block, 0 = one block for all
    int threads = 0;           ///< encode-stage workers, 0 = hardware cores (FR-CMP-04)
    std::size_t dict_size = 0; ///< explicit dictionary bytes; 0 = container default;
                               ///< accepted range 64 KiB..1 GiB (FR-CMP-02)
    /// Content-encryption password, null = plaintext archive (T2.1).
    ///
    /// Only containers with a real cipher accept it: zip writes WinZip AE-1 (AES-256,
    /// HMAC-SHA1); 7z writes AES-256 in CBC mode over every pack stream. Formats whose
    /// encrypted writer has not landed yet reject a non-null reference instead of
    /// producing an archive the user believes is encrypted (05 §1).
    PasswordRef password = nullptr;
    /// Encrypt the 7z header as well, hiding names and metadata (`-mhe=on`).
    ///
    /// Requires `password`; containers without header encryption ignore it (zip names
    /// stay in the clear, AE only protects payload). 7z stores its header as an
    /// AES-encrypted, LZMA-compressed stream (kEncodedHeader).
    bool encrypt_header = false;
};

/// @brief Write side of a container.
///
/// There is deliberately no RAR implementation of this interface anywhere in the
/// product: the registry has no writer factory for RAR4/RAR5, so "create a RAR" cannot
/// be expressed even by mistake (01 §2, 05 §1, AGENTS.md rule 7).
class IArchiveWriter {
  public:
    virtual ~IArchiveWriter() = default;

    /// @brief Append one entry, pulling its payload from `source`.
    /// @param info Entry metadata; `path` must already be sanitized.
    /// @param source Payload bytes; ignored for directory and symlink kinds.
    /// @return Result, IoDiskFull when the target cannot be written.
    virtual auto add(const EntryInfo &info, ByteReader &source) -> Result<void> = 0;

    /// @brief Write the closing structure and flush.
    ///
    /// Must be called exactly once; a writer that never reached `finish()` leaves an
    /// archive the pipeline treats as failed rather than silently partial.
    /// @return Result, FormatCorrupt when the container trailer cannot be emitted.
    virtual auto finish() -> Result<void> = 0;
};

/// @brief In-memory `ByteReader`, used by tests and small payloads.
/// @param data Bytes to expose (copied).
/// @return Reader over the buffer.
[[nodiscard]] auto make_memory_reader(std::vector<uint8_t> data) -> std::unique_ptr<ByteReader>;

/// @brief Read an entry to completion, collecting plaintext.
///
/// Convenience for callers that hold the whole payload in memory (small files, unit
/// tests). The pipeline streams instead, so it never needs this (01 §6).
/// @param sink Sink to drain; left exhausted.
/// @param out Destination buffer, cleared first.
/// @return Result from reading and finishing, carrying the sink's checksum verdict.
auto drain_to_vector(DecompressSink &sink, std::vector<uint8_t> &out) -> Result<void>;

}  // namespace az::format
