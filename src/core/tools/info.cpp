/// @file src/core/tools/info.cpp
/// @brief Archive facts and the comment slot (FR-TOOL-07, 01 §10).

#include "az/tools/info.h"

#include <filesystem>
#include <string>
#include <system_error>
#include <utility>

#include "az/format/registry.h"
#include "az/format/zip.h"
#include "az/io/archive.h"
#include "az/io/path.h"

namespace az::tools {
namespace {

namespace fs = std::filesystem;

}  // namespace

auto inspect(const std::string &path, format::Format format) -> Result<Info> {
    auto opened = io::open_archive(path, format);
    if (!opened) {
        return Result<Info>::failure(opened.error());
    }
    auto meta = opened.value().reader->meta();
    if (!meta) {
        return Result<Info>::failure(meta.error());
    }
    auto listed = opened.value().reader->list();
    if (!listed) {
        return Result<Info>::failure(listed.error());
    }
    Info info;
    info.path = opened.value().path;
    info.format = opened.value().format;
    info.meta = std::move(meta.value());
    std::error_code ec;
    const auto size = fs::file_size(io::to_path(opened.value().path), ec);
    if (!ec) {
        info.file_size = static_cast<std::int64_t>(size);
    }
    for (const auto &entry : listed.value()) {
        switch (entry.kind) {
        case format::EntryKind::File:
            ++info.entries.files;
            break;
        case format::EntryKind::Directory:
            ++info.entries.directories;
            break;
        case format::EntryKind::Symlink:
            ++info.entries.links;
            break;
        case format::EntryKind::Other:
            ++info.entries.others;
            break;
        }
    }
    return Result<Info>::success(std::move(info));
}

auto read_comment(const std::string &path, format::Format format) -> Result<std::string> {
    auto opened = io::open_archive(path, format);
    if (!opened) {
        return Result<std::string>::failure(opened.error());
    }
    auto meta = opened.value().reader->meta();
    if (!meta) {
        return Result<std::string>::failure(meta.error());
    }
    return Result<std::string>::success(meta.value().comment);
}

auto write_comment(const std::string &path, std::string_view comment) -> Result<void> {
    format::Format detected = format::Format::Unknown;
    std::string open_path = path;
    {
        // Scope the reader so the file is closed before the patch opens it for update.
        auto opened = io::open_archive(path, format::Format::Unknown);
        if (!opened) {
            return Result<void>::failure(opened.error());
        }
        if (opened.value().joined != nullptr) {
            return Result<void>::failure(make_error(
                AzErrorCode::FormatUnsupported, "zip: cannot edit the comment of a volume set",
                "join the parts into one archive first"));
        }
        detected = opened.value().format;
        open_path = opened.value().path;
    }
    if (detected != format::Format::Zip) {
        return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                std::string{"archive comments are only writable for zip, not "} +
                                                    format::slug(detected),
                                                "7z and tar have no archive comment field"));
    }
    return format::zip::set_comment(open_path, comment);
}

}  // namespace az::tools
