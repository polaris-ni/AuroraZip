/// @file src/core/io/stream.cpp
/// @brief Buffered sequential file I/O (01 §6).

#include "az/io/stream.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <span>

#include "az/io/path.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace az::io {
namespace {

#ifdef _WIN32
/// @brief UTF-8 path to the wide form `_wfopen` needs, long-path prefix included.
auto wide_path(const std::string &path) -> std::wstring {
    const std::string prefixed = extended(path);
    if (prefixed.empty()) {
        return {};
    }
    const int needed =
        ::MultiByteToWideChar(CP_UTF8, 0, prefixed.c_str(), static_cast<int>(prefixed.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, prefixed.c_str(), static_cast<int>(prefixed.size()), wide.data(), needed);
    return wide;
}
#endif

}  // namespace

auto open_for_read(const std::string &path) -> std::FILE * {
#ifdef _WIN32
    const std::wstring wide = wide_path(path);
    return wide.empty() ? nullptr : ::_wfopen(wide.c_str(), L"rb");
#else
    return std::fopen(extended(path).c_str(), "rb");
#endif
}

auto open_for_update(const std::string &path) -> std::FILE * {
#ifdef _WIN32
    const std::wstring wide = wide_path(path);
    return wide.empty() ? nullptr : ::_wfopen(wide.c_str(), L"r+b");
#else
    return std::fopen(extended(path).c_str(), "r+b");
#endif
}

auto open_for_write(const std::string &path) -> std::FILE * {
#ifdef _WIN32
    const std::wstring wide = wide_path(path);
    return wide.empty() ? nullptr : ::_wfopen(wide.c_str(), L"wb");
#else
    return std::fopen(extended(path).c_str(), "wb");
#endif
}

FileReader::FileReader(std::FILE *file, std::int64_t size) : file_(file), size_(size), buffer_(kBufferBytes) {}

FileReader::~FileReader() {
    if (file_ != nullptr) {
        std::fclose(file_);
    }
}

auto FileReader::open(const std::string &path) -> Result<std::unique_ptr<FileReader>> {
    std::FILE *file = open_for_read(path);
    if (file == nullptr) {
        return Result<std::unique_ptr<FileReader>>::failure(
            make_error(AzErrorCode::IoDiskFull, "io: cannot open \"" + path + "\" for reading",
                       "check that the file exists and is readable"));
    }
    std::int64_t size = -1;
    if (::fseek(file, 0, SEEK_END) == 0) {
        const long tell = ::ftell(file);
        if (tell >= 0) {
            size = static_cast<std::int64_t>(tell);
        }
        (void)::fseek(file, 0, SEEK_SET);
    }
    return Result<std::unique_ptr<FileReader>>::success(std::unique_ptr<FileReader>(new FileReader(file, size)));
}

auto FileReader::read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> {
    got = 0;
    const std::span<std::uint8_t> destination(out, want);
    while (got < want) {
        if (begin_ == end_) {
            end_ = std::fread(buffer_.data(), 1, buffer_.size(), file_);
            begin_ = 0;
            if (end_ == 0) {
                if (std::ferror(file_) != 0) {
                    return Result<void>::failure(
                        make_error(AzErrorCode::IoDiskFull, "io: read failed on the source file",
                                   "check the file and the volume it lives on"));
                }
                break;  // clean EOF
            }
        }
        const std::size_t take = std::min(want - got, end_ - begin_);
        std::memcpy(destination.subspan(got, take).data(), &buffer_[begin_], take);
        begin_ += take;
        got += take;
    }
    consumed_ += got;
    return Result<void>::success();
}

auto open_reader(const std::string &path) -> Result<std::unique_ptr<format::ByteReader>> {
    auto opened = FileReader::open(path);
    if (!opened) {
        return Result<std::unique_ptr<format::ByteReader>>::failure(opened.error());
    }
    std::unique_ptr<format::ByteReader> reader = std::move(opened.value());
    return Result<std::unique_ptr<format::ByteReader>>::success(std::move(reader));
}

FileWriter::FileWriter(std::FILE *file) : file_(file), buffer_(kBufferBytes) {}

FileWriter::~FileWriter() {
    // Destructors must not throw (bugprone-exception-escape): a short write here is already
    // past the point where a caller could act on it, so the bytes are dropped silently.
    if (file_ != nullptr) {
        if (buffered_ != 0) {
            (void)std::fwrite(buffer_.data(), 1, buffered_, file_);
            buffered_ = 0;
        }
        std::fclose(file_);
    }
}

auto FileWriter::create(const std::string &path) -> Result<std::unique_ptr<FileWriter>> {
    std::FILE *file = open_for_write(path);
    if (file == nullptr) {
        return Result<std::unique_ptr<FileWriter>>::failure(
            make_error(AzErrorCode::IoDiskFull, "io: cannot create \"" + path + "\"",
                       "check the destination directory and free space"));
    }
    return Result<std::unique_ptr<FileWriter>>::success(std::unique_ptr<FileWriter>(new FileWriter(file)));
}

auto FileWriter::drain() -> Result<void> {
    if (buffered_ == 0) {
        return Result<void>::success();
    }
    if (std::fwrite(buffer_.data(), 1, buffered_, file_) != buffered_) {
        return Result<void>::failure(
            make_error(AzErrorCode::IoDiskFull, "io: write failed", "free space on the destination volume"));
    }
    buffered_ = 0;
    return Result<void>::success();
}

auto FileWriter::write(std::span<const std::uint8_t> data) -> Result<void> {
    std::size_t at = 0;
    while (at < data.size()) {
        if (buffered_ == buffer_.size()) {
            if (auto flushed = drain(); !flushed) {
                return flushed;
            }
        }
        const std::size_t take = std::min(data.size() - at, buffer_.size() - buffered_);
        std::memcpy(&buffer_[buffered_], &data[at], take);
        buffered_ += take;
        at += take;
    }
    written_ += data.size();
    return Result<void>::success();
}

auto FileWriter::flush() -> Result<void> {
    if (auto flushed = drain(); !flushed) {
        return flushed;
    }
    if (std::fflush(file_) != 0) {
        return Result<void>::failure(
            make_error(AzErrorCode::IoDiskFull, "io: flush failed", "free space on the destination volume"));
    }
    return Result<void>::success();
}

}  // namespace az::io
