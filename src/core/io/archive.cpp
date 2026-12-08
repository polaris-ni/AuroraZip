/// @file src/core/io/archive.cpp
/// @brief Open one archive for reading, joining volume sets (01 §6/§8).

#include "az/io/archive.h"

#include <cstdio>
#include <filesystem>
#include <utility>
#include <vector>

#include "az/format/registry.h"
#include "az/io/path.h"
#include "az/io/volume.h"

namespace az::io {
namespace {

constexpr std::size_t AURORA_K_PROBE_BYTES = 4096;

namespace fs = std::filesystem;

/// @brief First bytes of a file, empty when it cannot be read.
auto read_header(const std::string &path) -> std::vector<std::uint8_t> {
    std::vector<std::uint8_t> header;
    const fs::path file_path = to_path(path);
#ifdef _WIN32
    std::FILE *file = nullptr;
    if (::_wfopen_s(&file, file_path.c_str(), L"rb") != 0) {
        return header;
    }
#else
    std::FILE *file = std::fopen(file_path.c_str(), "rb");
#endif
    if (file == nullptr) {
        return header;
    }
    header.resize(AURORA_K_PROBE_BYTES);
    const std::size_t got = std::fread(header.data(), 1, header.size(), file);
    std::fclose(file);
    header.resize(got);
    return header;
}

}  // namespace

auto open_archive(const std::string &archive, format::Format format, std::uint64_t task_id, bool recover_index,
                  PasswordRef password) -> Result<OpenedArchive> {
    auto discovered = discover(archive);
    if (!discovered) {
        return Result<OpenedArchive>::failure(discovered.error());
    }
    OpenedArchive out;
    std::string open_path = archive;
    if (discovered.value().parts.size() > 1) {
        auto temp = TempDir::create(temp_root(), task_id);
        if (!temp) {
            return Result<OpenedArchive>::failure(temp.error());
        }
        out.joined = std::move(temp.value());
        open_path = out.joined->path() + "/joined";
        auto joined = join(discovered.value(), open_path);
        if (!joined) {
            return Result<OpenedArchive>::failure(joined.error());
        }
    }
    if (format == format::Format::Unknown) {
        format = format::probe(read_header(open_path), open_path);
    }
    if (format == format::Format::Unknown) {
        return Result<OpenedArchive>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                         "cannot identify the container of \"" + archive + "\"",
                                                         "pass -f/--format or check the file extension"));
    }
    format::OpenOptions options;
    options.path = open_path;
    options.recover_index = recover_index;
    options.password = password;
    auto reader = format::FormatRegistry::instance().open_reader(format, options);
    if (!reader) {
        return Result<OpenedArchive>::failure(reader.error());
    }
    out.reader = std::move(reader.value());
    out.format = format;
    out.path = open_path;
    return Result<OpenedArchive>::success(std::move(out));
}

}  // namespace az::io
