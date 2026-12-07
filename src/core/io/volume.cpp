/// @file src/core/io/volume.cpp
/// @brief Split-archive volumes: rolling writer, numbering probe, streaming reader.

#include "az/io/volume.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "az/io/path.h"
#include "az/io/stream.h"

namespace az::io {
namespace {

namespace fs = std::filesystem;

/// Bytes moved per copy step; the reader/writer below already buffer, this is the slice the
/// rollover check works on so a part boundary is never crossed by accident.
constexpr std::size_t AURORA_K_COPY_SLICE = std::size_t{64} * 1024;

auto ends_with_numeric(const std::string &path) -> bool {
    if (path.size() < 4 || path[path.size() - 4] != '.') {
        return false;
    }
    for (std::size_t i = path.size() - 3; i < path.size(); ++i) {
        if (std::isdigit(static_cast<unsigned char>(path[i])) == 0) {
            return false;
        }
    }
    return true;
}

auto digit_suffix(const std::string &path) -> unsigned {
    unsigned value = 0;
    for (std::size_t i = path.size() - 3; i < path.size(); ++i) {
        value = (value * 10) + static_cast<unsigned>(path[i] - '0');
    }
    return value;
}

auto part_path(const std::string &base, unsigned index) -> std::string {
    std::string suffix = std::to_string(index);
    while (suffix.size() < 3) {
        suffix.insert(suffix.begin(), '0');
    }
    return base + "." + suffix;
}

auto has_zip_extension(const std::string &path) -> bool {
    const fs::path native = to_path(path);
    std::string ext = to_utf8(native.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".zip";
}

/// @brief All `base.NNN` parts present on disk, sorted, with the numbering checked.
auto scan_parts(const std::string &base) -> Result<std::vector<std::string>> {
    const fs::path base_path = to_path(base);
    const fs::path parent = base_path.has_parent_path() ? base_path.parent_path() : fs::path{"."};
    const std::string stem = to_utf8(base_path.filename());
    std::vector<std::pair<unsigned, std::string>> numbered;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(parent, ec)) {
        if (ec) {
            break;
        }
        const std::string name = to_utf8(entry.path().filename());
        if (name.size() < stem.size() + 4 || !std::string_view(name).starts_with(stem) || name[stem.size()] != '.') {
            continue;
        }
        const std::string tail = name.substr(stem.size() + 1);
        if (tail.size() != 3) {
            continue;
        }
        bool digits = true;
        for (const char c : tail) {
            if (std::isdigit(static_cast<unsigned char>(c)) == 0) {
                digits = false;
                break;
            }
        }
        if (!digits) {
            continue;
        }
        numbered.emplace_back(digit_suffix(name), to_utf8(entry.path()));
    }
    if (numbered.empty()) {
        return Result<std::vector<std::string>>::success({});
    }
    std::sort(numbered.begin(), numbered.end());
    if (numbered.front().first != 1) {
        return Result<std::vector<std::string>>::failure(
            make_error(AzErrorCode::IoVolumeMissing, "io: volume set \"" + base + "\" starts at ." +
                                                         std::to_string(numbered.front().first),
                       "provide .001, or open the archive as a single file"));
    }
    for (std::size_t i = 1; i < numbered.size(); ++i) {
        if (numbered[i].first != numbered[i - 1].first + 1) {
            return Result<std::vector<std::string>>::failure(make_error(
                AzErrorCode::IoVolumeMissing,
                "io: volume " + part_path(base, numbered[i - 1].first + 1) + " is missing from the set",
                "restore the missing part, or re-create the archive"));
        }
    }
    std::vector<std::string> parts;
    parts.reserve(numbered.size());
    for (auto &item : numbered) {
        parts.push_back(std::move(item.second));
    }
    return Result<std::vector<std::string>>::success(std::move(parts));
}

auto total_bytes(const std::vector<std::string> &parts) -> std::uint64_t {
    std::uint64_t sum = 0;
    std::error_code ec;
    for (const auto &part : parts) {
        const auto size = fs::file_size(to_path(part), ec);
        if (!ec) {
            sum += static_cast<std::uint64_t>(size);
        }
        ec.clear();
    }
    return sum;
}

}  // namespace

auto split(const std::string &source, const std::string &base, const VolumeOptions &options) -> Result<VolumeSet> {
    if (options.naming == Naming::ZipDisks) {
        return Result<VolumeSet>::failure(make_error(
            AzErrorCode::FormatUnsupported, "io: multi-disk zip volumes are not produced",
            "zip needs per-disk offsets in its EOCD; that belongs to the container writer, not a byte split"));
    }
    if (options.volume_bytes == 0) {
        return Result<VolumeSet>::failure(make_error(AzErrorCode::JobspecInvalid, "io: volume size is zero",
                                                     "pass a positive volume size"));
    }
    if (has_zip_extension(base) || has_zip_extension(source)) {
        return Result<VolumeSet>::failure(make_error(
            AzErrorCode::FormatUnsupported, "io: zip cannot be split by bytes",
            "a byte-split zip is unreadable by other tools; zip volumes need disk-numbered writing"));
    }
    auto reader = FileReader::open(source);
    if (!reader) {
        return Result<VolumeSet>::failure(reader.error());
    }
    // Drop a stale tail from an earlier attempt so the set is exactly what this call wrote.
    auto existing = scan_parts(base);
    if (existing) {
        std::error_code ec;
        for (const auto &part : existing.value()) {
            fs::remove(to_path(part), ec);
            ec.clear();
        }
    }

    VolumeSet produced;
    std::unique_ptr<FileWriter> writer;
    std::vector<std::uint8_t> slice(AURORA_K_COPY_SLICE);
    std::size_t filled = 0;  // bytes held in `slice`
    std::size_t offset = 0;  // consumed prefix of `slice`
    unsigned index = 1;
    for (;;) {
        if (offset == filled) {
            offset = 0;
            std::size_t got = 0;
            auto read = reader.value()->read(slice.data(), slice.size(), got);
            if (!read) {
                return Result<VolumeSet>::failure(read.error());
            }
            filled = got;
            if (filled == 0) {
                break;  // source exhausted
            }
        }
        if (!writer) {
            const std::string part = part_path(base, index);
            auto created = FileWriter::create(part);
            if (!created) {
                return Result<VolumeSet>::failure(created.error());
            }
            writer = std::move(created.value());
            produced.parts.push_back(part);
        }
        const std::uint64_t room = options.volume_bytes - writer->position();
        const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(filled - offset, room));
        auto written = writer->write(std::span<const std::uint8_t>(slice).subspan(offset, take));
        if (!written) {
            return Result<VolumeSet>::failure(written.error());
        }
        offset += take;
        produced.bytes += take;
        if (writer->position() >= options.volume_bytes) {
            auto flushed = writer->flush();
            if (!flushed) {
                return Result<VolumeSet>::failure(flushed.error());
            }
            writer.reset();
            ++index;
        }
    }
    if (produced.parts.empty()) {
        // Empty source: one empty part keeps the set addressable instead of returning nothing.
        const std::string part = part_path(base, 1);
        auto created = FileWriter::create(part);
        if (!created) {
            return Result<VolumeSet>::failure(created.error());
        }
        writer = std::move(created.value());
        produced.parts.push_back(part);
    }
    if (writer) {
        auto flushed = writer->flush();
        if (!flushed) {
            return Result<VolumeSet>::failure(flushed.error());
        }
    }
    return Result<VolumeSet>::success(std::move(produced));
}

auto discover(const std::string &entry) -> Result<VolumeSet> {
    const fs::path native = to_path(entry);
    std::string extension = to_utf8(native.extension());
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (extension.size() == 4 && extension[0] == '.' && extension[1] == 'z' &&
        std::isdigit(static_cast<unsigned char>(extension[2])) != 0 &&
        std::isdigit(static_cast<unsigned char>(extension[3])) != 0) {
        return Result<VolumeSet>::failure(make_error(
            AzErrorCode::FormatUnsupported, "io: multi-disk zip entry points are not readable yet",
            "our zip reader has no per-disk offset support; open the archive as one file"));
    }

    std::string base = entry;
    if (ends_with_numeric(entry)) {
        base = entry.substr(0, entry.size() - 4);  // strip ".NNN"
    }
    auto parts = scan_parts(base);
    if (!parts) {
        return Result<VolumeSet>::failure(parts.error());
    }
    if (parts.value().empty() && ends_with_numeric(entry)) {
        return Result<VolumeSet>::failure(make_error(AzErrorCode::IoVolumeMissing,
                                                     "io: no volume set found for \"" + entry + "\"",
                                                     "check that the .001 part exists"));
    }
    if (parts.value().empty()) {
        VolumeSet single;
        single.parts.push_back(entry);
        std::error_code ec;
        const auto size = fs::file_size(native, ec);
        if (!ec) {
            single.bytes = static_cast<std::uint64_t>(size);
        }
        return Result<VolumeSet>::success(std::move(single));
    }
    VolumeSet set;
    set.parts = std::move(parts.value());
    set.bytes = total_bytes(set.parts);
    return Result<VolumeSet>::success(std::move(set));
}

auto join(const VolumeSet &volumes, const std::string &target) -> Result<void> {
    auto writer = FileWriter::create(target);
    if (!writer) {
        return Result<void>::failure(writer.error());
    }
    std::vector<std::uint8_t> slice(AURORA_K_COPY_SLICE);
    for (const auto &part : volumes.parts) {
        auto reader = FileReader::open(part);
        if (!reader) {
            return Result<void>::failure(make_error(AzErrorCode::IoVolumeMissing,
                                                    "io: volume \"" + part + "\" cannot be opened",
                                                    "restore the missing part, or re-create the archive"));
        }
        for (;;) {
            std::size_t got = 0;
            auto read = reader.value()->read(slice.data(), slice.size(), got);
            if (!read) {
                return Result<void>::failure(read.error());
            }
            if (got == 0) {
                break;
            }
            auto written = writer.value()->write(std::span<const std::uint8_t>(slice).first(got));
            if (!written) {
                return Result<void>::failure(written.error());
            }
        }
    }
    return writer.value()->flush();
}

VolumeReader::~VolumeReader() = default;

auto VolumeReader::open(const VolumeSet &volumes) -> Result<std::unique_ptr<VolumeReader>> {
    if (volumes.parts.empty()) {
        return Result<std::unique_ptr<VolumeReader>>::failure(
            make_error(AzErrorCode::IoVolumeMissing, "io: empty volume set", "list at least one part"));
    }
    std::unique_ptr<VolumeReader> reader(new VolumeReader(volumes));
    auto opened = FileReader::open(reader->volumes_.parts.front());
    if (!opened) {
        return Result<std::unique_ptr<VolumeReader>>::failure(make_error(
            AzErrorCode::IoVolumeMissing, "io: volume \"" + reader->volumes_.parts.front() + "\" cannot be opened",
            "restore the first volume"));
    }
    reader->current_ = std::move(opened.value());
    return Result<std::unique_ptr<VolumeReader>>::success(std::move(reader));
}

auto VolumeReader::advance() -> Result<void> {
    while (index_ + 1 < volumes_.parts.size()) {
        ++index_;
        auto opened = FileReader::open(volumes_.parts[index_]);
        if (!opened) {
            return Result<void>::failure(make_error(AzErrorCode::IoVolumeMissing,
                                                    "io: volume \"" + volumes_.parts[index_] + "\" is missing",
                                                    "restore the missing part, or re-create the archive"));
        }
        current_ = std::move(opened.value());
        return Result<void>::success();
    }
    current_.reset();
    return Result<void>::success();
}

auto VolumeReader::read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> {
    got = 0;
    const std::span<std::uint8_t> destination(out, want);
    while (got < want && current_ != nullptr) {
        std::size_t part_got = 0;
        auto read = current_->read(destination.subspan(got, want - got).data(), want - got, part_got);
        if (!read) {
            return read;
        }
        got += part_got;
        if (part_got == 0) {
            auto next = advance();
            if (!next) {
                return next;
            }
        }
    }
    consumed_ += got;
    return Result<void>::success();
}

}  // namespace az::io
