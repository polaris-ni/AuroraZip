#pragma once

/// @file az/io/volume.h
/// @brief Split-archive volumes (01 §8 "分卷 ≥ 100", FR-FMT-02/06).
///
/// Two directions, one naming rule:
///  - **write**: an existing single archive is rolled into `name.001`, `name.002`, ... of a
///    fixed size (the 7z/`.001` convention, which is a plain byte split of the container);
///  - **read**: an entry point (either `name.001` or the base name that has a `.001`
///    sibling) is expanded to the ordered part list, and a gap in the numbering is reported
///    as `io-volume-missing` rather than silently truncating the archive.
///
/// `.z01`-style multi-disk zip is deliberately **not** produced or joined: a real split zip
/// carries per-disk offsets and disk numbers inside its EOCD, which only a container writer
/// can emit. Byte-splitting a zip would produce parts foreign tools read as corrupt, so this
/// layer refuses it instead of pretending (see TASK.md T1.13 notes).
///
/// Joining for the read side materialises one temporary file, because today's readers take
/// a path. That costs temporary space equal to the archive; a streaming `VolumeStream` into
/// the readers is the follow-up once they accept a byte source.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "az/error.h"
#include "az/format/archive.h"

namespace az::io {

/// @brief How parts are named on disk.
enum class Naming : std::uint8_t {
    Numeric = 0,  ///< `name.001`, `name.002`, ...
    ZipDisks,     ///< `name.z01` ... `name.zip` (not produced; reads refused)
};

/// @brief Split request.
struct VolumeOptions {
    std::uint64_t volume_bytes = 0;  ///< target part size; 0 = reject
    Naming naming = Naming::Numeric; ///< naming rule
};

/// @brief One volume set: ordered parts plus their total size.
struct VolumeSet {
    std::vector<std::string> parts;  ///< UTF-8 paths in disk order
    std::uint64_t bytes = 0;         ///< sum of the part sizes
};

/// @brief Split a single archive into numbered parts.
///
/// Existing `name.NNN` parts are removed first, so re-running a failed split cannot leave a
/// stale tail behind. Zip is refused: see the file comment.
///
/// @param source Single-file archive.
/// @param base Base path the parts are derived from (`a.7z` -> `a.7z.001`).
/// @param options Part size and naming.
/// @return The produced set, or FormatUnsupported / IoDiskFull.
[[nodiscard]] auto split(const std::string &source, const std::string &base, const VolumeOptions &options)
    -> Result<VolumeSet>;

/// @brief Expand an entry point into the ordered part list.
///
/// Accepts `a.7z.001` and `a.7z` (when `a.7z.001` exists). A single ordinary file comes back
/// as a one-part set, so callers can use this unconditionally. A numbering gap, or a
/// `.z01`/`.z02` entry point, is an error rather than a partial set.
///
/// @param entry Path the user opened.
/// @return Ordered set, or IoVolumeMissing / FormatUnsupported.
[[nodiscard]] auto discover(const std::string &entry) -> Result<VolumeSet>;

/// @brief Concatenate a set into one file.
/// @param volumes Set from `discover()` or `split()`.
/// @param target Destination path (truncated).
/// @return Result, IoVolumeMissing when a part disappeared.
[[nodiscard]] auto join(const VolumeSet &volumes, const std::string &target) -> Result<void>;

/// @brief Sequential reader across a volume set.
///
/// A part that vanishes mid-read surfaces as IoVolumeMissing on the read that needed it,
/// which is what lets the task layer name the missing volume instead of reporting a
/// mysteriously short archive.
class VolumeReader final : public format::ByteReader {
  public:
    VolumeReader(const VolumeReader &) = delete;
    auto operator=(const VolumeReader &) -> VolumeReader & = delete;
    VolumeReader(VolumeReader &&) = delete;
    auto operator=(VolumeReader &&) -> VolumeReader & = delete;
    ~VolumeReader() override;

    /// @brief Open the first part.
    /// @param volumes Ordered set.
    /// @return Reader, or IoVolumeMissing.
    [[nodiscard]] static auto open(const VolumeSet &volumes) -> Result<std::unique_ptr<VolumeReader>>;

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override;

    /// @brief Bytes handed out so far.
    /// @return Plain byte count.
    [[nodiscard]] auto bytes_done() const noexcept -> std::uint64_t { return consumed_; }

  private:
    explicit VolumeReader(VolumeSet volumes) : volumes_(std::move(volumes)) {}

    [[nodiscard]] auto advance() -> Result<void>;

    VolumeSet volumes_;
    std::size_t index_ = 0;
    std::unique_ptr<format::ByteReader> current_;
    std::uint64_t consumed_ = 0;
};

}  // namespace az::io
