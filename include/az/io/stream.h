#pragma once

/// @file az/io/stream.h
/// @brief Buffered sequential file I/O for the pipeline (01 §6: 4 MB buffer, read-ahead).
///
/// Containers stay free of buffering policy: a `ByteReader` handed to a writer, or a plain
/// `write()` sink used by the volume splitter, pulls through this layer instead of touching
/// `std::fwrite` in small pieces. The buffer size is a single constant so the memory budget
/// (NFR-PER) has one place to change.

#include <cstddef>
#include <cstdint>
#include <span>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "az/error.h"
#include "az/format/archive.h"

namespace az::io {

/// @brief Sequential buffer size for reads and writes (01 §6).
inline constexpr std::size_t kBufferBytes = 4U * 1024U * 1024U;

/// @brief Buffered sequential reader over one file.
///
/// Satisfies `format::ByteReader`, so it plugs into `IArchiveWriter::add` without any
/// container knowing that the bytes arrive through a 4 MB window.
class FileReader final : public format::ByteReader {
  public:
    FileReader(const FileReader &) = delete;
    auto operator=(const FileReader &) -> FileReader & = delete;
    FileReader(FileReader &&) = delete;
    auto operator=(FileReader &&) -> FileReader & = delete;
    ~FileReader() override;

    /// @brief Open a file for sequential reading.
    /// @param path UTF-8 path.
    /// @return Reader, or IoDiskFull when the file cannot be opened.
    [[nodiscard]] static auto open(const std::string &path) -> Result<std::unique_ptr<FileReader>>;

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override;

    /// @brief Plaintext bytes handed out so far.
    /// @return Byte count.
    [[nodiscard]] auto bytes_read() const noexcept -> std::uint64_t { return consumed_; }

    /// @brief Underlying file size when known, -1 otherwise.
    /// @return Size in bytes.
    [[nodiscard]] auto size() const noexcept -> std::int64_t { return size_; }

  private:
    FileReader(std::FILE *file, std::int64_t size);

    std::FILE *file_ = nullptr;
    std::int64_t size_ = -1;
    std::uint64_t consumed_ = 0;
    std::vector<std::uint8_t> buffer_;
    std::size_t begin_ = 0;
    std::size_t end_ = 0;
};

/// @brief Convenience factory: the buffered reader as the container-facing interface.
/// @param path UTF-8 path.
/// @return Reader or the open error.
[[nodiscard]] auto open_reader(const std::string &path) -> Result<std::unique_ptr<format::ByteReader>>;

/// @brief Buffered sequential writer over one file.
///
/// Used by the volume splitter and by any future direct-to-target path; `position()` keeps
/// the rollover decision exact even though bytes sit in the buffer.
class FileWriter final {
  public:
    FileWriter(const FileWriter &) = delete;
    auto operator=(const FileWriter &) -> FileWriter & = delete;
    FileWriter(FileWriter &&) = delete;
    auto operator=(FileWriter &&) -> FileWriter & = delete;
    ~FileWriter();

    /// @brief Create/truncate a file for sequential writing.
    /// @param path UTF-8 path.
    /// @return Writer, or IoDiskFull when the file cannot be created.
    [[nodiscard]] static auto create(const std::string &path) -> Result<std::unique_ptr<FileWriter>>;

    /// @brief Append bytes.
    /// @param data Source bytes (a view, so callers never do pointer arithmetic).
    /// @return Result, IoDiskFull when the write fails.
    [[nodiscard]] auto write(std::span<const std::uint8_t> data) -> Result<void>;

    /// @brief Push the buffer to disk and flush the OS cache.
    /// @return Result, IoDiskFull on failure.
    [[nodiscard]] auto flush() -> Result<void>;

    /// @brief Bytes accepted so far (including buffered ones).
    /// @return Byte count.
    [[nodiscard]] auto position() const noexcept -> std::uint64_t { return written_; }

  private:
    FileWriter(std::FILE *file);

    [[nodiscard]] auto drain() -> Result<void>;

    std::FILE *file_ = nullptr;
    std::uint64_t written_ = 0;
    std::vector<std::uint8_t> buffer_;
    std::size_t buffered_ = 0;
};

/// @brief Open a file in binary read mode with the native long-path rules applied.
/// @param path UTF-8 path.
/// @return FILE* or nullptr.
[[nodiscard]] auto open_for_read(const std::string &path) -> std::FILE *;

/// @brief Create/truncate a file in binary write mode with the native long-path rules.
/// @param path UTF-8 path.
/// @return FILE* or nullptr.
[[nodiscard]] auto open_for_write(const std::string &path) -> std::FILE *;

/// @brief Open an existing file for binary update (no truncation, no creation).
/// @param path UTF-8 path.
/// @return FILE* or nullptr.
[[nodiscard]] auto open_for_update(const std::string &path) -> std::FILE *;

}  // namespace az::io
