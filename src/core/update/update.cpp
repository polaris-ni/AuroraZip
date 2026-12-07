/// @file src/core/update/update.cpp
/// @brief Archive update modes: add / update / sync / delete / copy (FR-CMP-09, 01 §3.2).
///
/// One write path serves every container: the new archive is built in a sibling
/// temporary file and swapped in at the end (see az/update.h for why zip does not take
/// the in-place shortcut here). Reads of the old archive and of copy sources go through
/// the registry, so this file knows nothing about container internals.

#include "az/update.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "az/format/registry.h"

namespace az::update {
namespace {

using format::EntryInfo;
using format::EntryKind;
using format::Format;
using format::FormatRegistry;
using format::IArchiveReader;
using format::IArchiveWriter;

/// Probe window: covers every magic number in `format::probe` (tar's sits at 257).
constexpr std::size_t AURORA_K_PROBE_BYTES = 512;
/// Sentinel for "this existing entry is not replaced by an input".
constexpr std::size_t AURORA_K_NO_INDEX = static_cast<std::size_t>(-1);

/// @brief Containers that hold a real entry list; single-stream formats hold one member.
bool supports_update(Format value) {
    return value == Format::Zip || value == Format::SevenZip || value == Format::Tar;
}

/// @brief First bytes of a file, empty when it cannot be read.
auto read_header(const std::string &path) -> std::vector<std::uint8_t> {
    std::vector<std::uint8_t> header;
    std::FILE *file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return header;
    }
    header.resize(AURORA_K_PROBE_BYTES);
    const std::size_t got = std::fread(header.data(), 1, header.size(), file);
    std::fclose(file);
    header.resize(got);
    return header;
}

/// @brief Canonical entry name: '/', relative, no "." / ".." components.
///
/// T2.2 will centralise path sanitising; until then an update must not be able to inject
/// an absolute or escaping name into an archive it rewrites.
auto normalize_name(const std::string &raw) -> Result<std::string> {
    if (raw.empty()) {
        return Result<std::string>::failure(
            make_error(AzErrorCode::PathEscapeDetected, "update: empty entry name", "give a relative entry name"));
    }
    std::string text = raw;
    std::replace(text.begin(), text.end(), '\\', '/');
    if (text.front() == '/') {
        return Result<std::string>::failure(
            make_error(AzErrorCode::PathEscapeDetected, "update: absolute entry name \"" + raw + "\"",
                       "entry names are stored relative to the archive root"));
    }
    if (text.size() >= 2 && text[1] == ':' && std::isalpha(static_cast<unsigned char>(text[0])) != 0) {
        return Result<std::string>::failure(
            make_error(AzErrorCode::PathEscapeDetected, "update: drive-letter entry name \"" + raw + "\"",
                       "strip the drive prefix before adding (FR-CMP-10)"));
    }
    std::string normalized;
    std::size_t start = 0;
    for (;;) {
        const std::size_t slash = text.find('/', start);
        const std::size_t end = slash == std::string::npos ? text.size() : slash;
        const std::string component = text.substr(start, end - start);
        if (component == "..") {
            return Result<std::string>::failure(
                make_error(AzErrorCode::PathEscapeDetected, "update: entry name \"" + raw + "\" escapes the archive root",
                           "remove the \"..\" component"));
        }
        if (!component.empty() && component != ".") {
            if (!normalized.empty()) {
                normalized.push_back('/');
            }
            normalized += component;
        }
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    if (normalized.empty()) {
        return Result<std::string>::failure(
            make_error(AzErrorCode::PathEscapeDetected, "update: entry name \"" + raw + "\" reduces to nothing"));
    }
    return Result<std::string>::success(std::move(normalized));
}

/// @brief Delete matching: the exact name, or anything under a named directory.
bool matches_name(const std::string &entry, const std::vector<std::string> &names) {
    return std::ranges::any_of(names, [&entry](const std::string &name) {
        if (entry == name) {
            return true;
        }
        return entry.size() > name.size() && entry.starts_with(name) && entry[name.size()] == '/';
    });
}

auto process_id() -> long {
#ifdef _WIN32
    return static_cast<long>(_getpid());
#else
    return static_cast<long>(getpid());
#endif
}

/// @brief Sibling temporary path; same directory so the swap stays atomic.
auto temp_path_for(const std::string &archive) -> std::string {
    static std::atomic<unsigned> counter{0};
    return archive + ".tmp-" + std::to_string(process_id()) + "-" + std::to_string(counter.fetch_add(1));
}

/// @brief Removes the temporary file unless the swap succeeded.
class TempFile {
  public:
    TempFile(const TempFile &) = delete;
    auto operator=(const TempFile &) -> TempFile & = delete;
    TempFile(TempFile &&) = delete;
    auto operator=(TempFile &&) -> TempFile & = delete;

    explicit TempFile(std::string path) : path_(std::move(path)) {}

    ~TempFile() {
        if (armed_) {
            std::remove(path_.c_str());
        }
    }

    [[nodiscard]] auto path() const -> const std::string & { return path_; }
    void release() { armed_ = false; }

  private:
    std::string path_;
    bool armed_ = true;
};

/// @brief Atomically replace `target` with `source`, both on the same volume.
auto replace_file(const std::string &source, const std::string &target) -> Result<void> {
#ifdef _WIN32
    const auto widen = [](const std::string &text) -> std::wstring {
        if (text.empty()) {
            return {};
        }
        const int needed =
            ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
        if (needed <= 0) {
            return {};
        }
        std::wstring wide(static_cast<std::size_t>(needed), L'\0');
        ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), wide.data(), needed);
        return wide;
    };
    const std::wstring from = widen(source);
    const std::wstring to = widen(target);
    if (from.empty() || to.empty() ||
        ::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        return Result<void>::failure(make_error(AzErrorCode::IoDiskFull, "update: cannot replace \"" + target + "\"",
                                               "close any program holding the archive open"));
    }
    return Result<void>::success();
#else
    if (std::rename(source.c_str(), target.c_str()) != 0) {
        return Result<void>::failure(make_error(AzErrorCode::IoDiskFull, "update: cannot replace \"" + target + "\"",
                                               "check the directory permissions"));
    }
    return Result<void>::success();
#endif
}

/// @brief Writer-side source over an existing archive entry's plaintext.
class SinkReader final : public format::ByteReader {
  public:
    SinkReader(const SinkReader &) = delete;
    auto operator=(const SinkReader &) -> SinkReader & = delete;
    SinkReader(SinkReader &&) = delete;
    auto operator=(SinkReader &&) -> SinkReader & = delete;

    explicit SinkReader(format::DecompressSink &sink) : sink_(&sink) {}
    ~SinkReader() override = default;

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        if (failure_.has_value()) {
            return Result<void>::failure(*failure_);
        }
        auto result = sink_->read(out, want, got);
        if (!result) {
            failure_ = result.error();
            return result;
        }
        return Result<void>::success();
    }

    [[nodiscard]] auto bytes_done() const -> std::uint64_t { return sink_->bytes_done(); }

  private:
    format::DecompressSink *sink_;
    std::optional<Error> failure_;
};

/// @brief Writer-side source over one file on disk.
class FileReader final : public format::ByteReader {
  public:
    FileReader(const FileReader &) = delete;
    auto operator=(const FileReader &) -> FileReader & = delete;
    FileReader(FileReader &&) = delete;
    auto operator=(FileReader &&) -> FileReader & = delete;

    explicit FileReader(const std::string &path) : file_(std::fopen(path.c_str(), "rb")) {}

    ~FileReader() override {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
    }

    [[nodiscard]] auto is_open() const -> bool { return file_ != nullptr; }

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        got = std::fread(out, 1, want, file_);
        bytes_read_ += got;
        if (got < want && std::ferror(file_) != 0) {
            return Result<void>::failure(
                make_error(AzErrorCode::IoDiskFull, "update: read failed on the input file", "check the file is readable"));
        }
        return Result<void>::success();
    }

    [[nodiscard]] auto bytes_done() const -> std::uint64_t { return bytes_read_; }

  private:
    std::FILE *file_ = nullptr;
    std::uint64_t bytes_read_ = 0;
};

/// @brief Payload-free entry (directories) handed to a writer.
auto write_empty(IArchiveWriter &writer, const EntryInfo &info) -> Result<std::uint64_t> {
    auto empty = format::make_memory_reader({});
    auto added = writer.add(info, *empty);
    if (!added) {
        return Result<std::uint64_t>::failure(added.error());
    }
    return Result<std::uint64_t>::success(0);
}

/// @brief Copy one existing entry through a writer, validating its checksum on the way.
auto write_from_entry(IArchiveWriter &writer, const EntryInfo &info, IArchiveReader &reader, std::size_t index)
    -> Result<std::uint64_t> {
    if (info.kind == EntryKind::Directory) {
        return write_empty(writer, info);
    }
    auto sink = reader.open_entry(index, nullptr);
    if (!sink) {
        return Result<std::uint64_t>::failure(sink.error());
    }
    SinkReader source(*sink.value());
    auto added = writer.add(info, source);
    if (!added) {
        return Result<std::uint64_t>::failure(added.error());
    }
    auto verified = sink.value()->finish();
    if (!verified) {
        return Result<std::uint64_t>::failure(verified.error());
    }
    return Result<std::uint64_t>::success(source.bytes_done());
}

/// @brief Metadata carried from a filesystem input into the archive.
auto entry_info_from(const Input &input) -> EntryInfo {
    EntryInfo info;
    info.path = input.name;
    info.kind = input.kind;
    info.size = input.size;
    info.mtime = input.mtime;
    info.mode = input.mode_bits;
    info.link_target = input.link_target;
    return info;
}

/// @brief Write a filesystem input (file, directory or symlink).
auto write_from_input(IArchiveWriter &writer, const Input &input) -> Result<std::uint64_t> {
    const EntryInfo info = entry_info_from(input);
    if (input.kind == EntryKind::Directory) {
        return write_empty(writer, info);
    }
    if (input.kind == EntryKind::Symlink) {
        std::vector<std::uint8_t> target(input.link_target.begin(), input.link_target.end());
        auto source = format::make_memory_reader(std::move(target));
        auto added = writer.add(info, *source);
        if (!added) {
            return Result<std::uint64_t>::failure(added.error());
        }
        return Result<std::uint64_t>::success(static_cast<std::uint64_t>(input.link_target.size()));
    }
    FileReader source(input.path);
    if (!source.is_open()) {
        return Result<std::uint64_t>::failure(make_error(AzErrorCode::IoDiskFull,
                                                        "update: cannot open input \"" + input.path + "\"",
                                                        "check the path and the read permission"));
    }
    auto added = writer.add(info, source);
    if (!added) {
        return Result<std::uint64_t>::failure(added.error());
    }
    return Result<std::uint64_t>::success(source.bytes_done());
}

/// @brief One opened copy source: reader plus its name index.
struct SourceArchive {
    std::unique_ptr<IArchiveReader> reader;
    std::vector<EntryInfo> entries;
    std::map<std::string, std::size_t> index;
};

/// @brief Opens each copy source once, no matter how many entries come from it.
class SourceCache {
  public:
    auto get(const std::string &path) -> Result<SourceArchive *> {
        const auto found = archives_.find(path);
        if (found != archives_.end()) {
            return Result<SourceArchive *>::success(found->second.get());
        }
        const std::vector<std::uint8_t> header = read_header(path);
        const Format format = format::probe(header, path);
        if (format == Format::Unknown) {
            return Result<SourceArchive *>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                              "update: cannot identify the source archive \"" + path + "\"",
                                                              "check the file and its extension"));
        }
        format::OpenOptions options;
        options.path = path;
        auto opened = FormatRegistry::instance().open_reader(format, options);
        if (!opened) {
            return Result<SourceArchive *>::failure(opened.error());
        }
        auto source = std::make_unique<SourceArchive>();
        source->reader = std::move(opened.value());
        auto listed = source->reader->list();
        if (!listed) {
            return Result<SourceArchive *>::failure(listed.error());
        }
        source->entries = std::move(listed.value());
        for (std::size_t i = 0; i < source->entries.size(); ++i) {
            source->index.emplace(source->entries[i].path, i);
        }
        SourceArchive *raw = source.get();
        archives_.emplace(path, std::move(source));
        return Result<SourceArchive *>::success(raw);
    }

  private:
    std::map<std::string, std::unique_ptr<SourceArchive>> archives_;
};

/// @brief Write a copy input: destination name, source metadata, source payload.
auto write_copy_input(IArchiveWriter &writer, const Input &input, SourceCache &cache) -> Result<std::uint64_t> {
    auto source = cache.get(input.from_archive);
    if (!source) {
        return Result<std::uint64_t>::failure(source.error());
    }
    const auto found = source.value()->index.find(input.from_name);
    if (found == source.value()->index.end()) {
        return Result<std::uint64_t>::failure(make_error(
            AzErrorCode::JobspecInvalid,
            "update: \"" + input.from_name + "\" is not in the source archive \"" + input.from_archive + "\"",
            "list the source archive and pick an existing entry"));
    }
    EntryInfo info = source.value()->entries[found->second];
    info.path = input.name;
    return write_from_entry(writer, info, *source.value()->reader, found->second);
}

auto write_input(IArchiveWriter &writer, const Input &input, SourceCache &cache) -> Result<std::uint64_t> {
    if (!input.from_archive.empty()) {
        return write_copy_input(writer, input, cache);
    }
    if (input.kind != EntryKind::Directory && input.path.empty()) {
        return Result<std::uint64_t>::failure(make_error(
            AzErrorCode::JobspecInvalid, "update: input \"" + input.name + "\" has no source path",
            "give the file to read, or name a source archive for copy mode"));
    }
    return write_from_input(writer, input);
}

/// @brief Update decides by newer mtime; a kind change always wins.
bool newer_or_other_kind(const Input &input, const EntryInfo &existing) {
    return input.kind != existing.kind || input.mtime > existing.mtime;
}

/// @brief Sync mirrors: replace whenever the input is not the same entry.
bool differs(const Input &input, const EntryInfo &existing) {
    if (input.kind != existing.kind || input.mtime != existing.mtime) {
        return true;
    }
    return input.size >= 0 && existing.size != input.size;
}

/// @brief Resolve the container: explicit request first, then the existing header.
auto resolve_format(const Request &request, bool archive_exists) -> Result<Format> {
    const std::vector<std::uint8_t> header = archive_exists ? read_header(request.archive) : std::vector<std::uint8_t>{};
    const Format probed = format::probe(header, request.archive);
    if (request.format != Format::Unknown) {
        if (probed != Format::Unknown && probed != request.format) {
            return Result<Format>::failure(make_error(
                AzErrorCode::JobspecInvalid,
                std::string{"update: the target archive is "} + format::slug(probed) + ", not " + format::slug(request.format),
                "drop -f/--format or name the right container"));
        }
        return Result<Format>::success(request.format);
    }
    if (probed == Format::Unknown) {
        return Result<Format>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                  "update: cannot infer the archive format from \"" + request.archive + "\"",
                                                  "pass -f/--format"));
    }
    return Result<Format>::success(probed);
}

}  // namespace

auto apply(const Request &request) -> Result<Report> {
    if (request.archive.empty()) {
        return Result<Report>::failure(
            make_error(AzErrorCode::JobspecInvalid, "update: no target archive", "name the archive to update"));
    }

    bool archive_exists = false;
    {
        // fopen keeps one path-encoding convention with the containers (UTF-8 argv).
        std::FILE *probe_file = std::fopen(request.archive.c_str(), "rb");
        if (probe_file != nullptr) {
            archive_exists = true;
            std::fclose(probe_file);
        }
    }

    auto resolved = resolve_format(request, archive_exists);
    if (!resolved) {
        return Result<Report>::failure(resolved.error());
    }
    const Format format = resolved.value();
    if (!supports_update(format)) {
        return Result<Report>::failure(
            make_error(AzErrorCode::FormatUnsupported,
                       std::string{"update: "} + format::slug(format) + " holds a single member, so entry editing does not apply",
                       "update modes work on zip, 7z and tar archives"));
    }
    if (!archive_exists && request.mode != Mode::Add && request.mode != Mode::Copy) {
        return Result<Report>::failure(make_error(AzErrorCode::JobspecInvalid,
                                                  "update: \"" + request.archive + "\" does not exist",
                                                  "only add and copy create a new archive"));
    }

    // Normalise every destination name once; the same rule guards delete patterns.
    std::vector<Input> inputs = request.inputs;
    for (Input &input : inputs) {
        if (input.name.empty() && !input.from_name.empty()) {
            input.name = input.from_name;
        }
        auto normalized = normalize_name(input.name);
        if (!normalized) {
            return Result<Report>::failure(normalized.error());
        }
        input.name = std::move(normalized.value());
    }
    std::vector<std::string> names;
    names.reserve(request.names.size());
    for (const std::string &name : request.names) {
        auto normalized = normalize_name(name);
        if (!normalized) {
            return Result<Report>::failure(normalized.error());
        }
        names.push_back(std::move(normalized.value()));
    }
    if (request.mode == Mode::Delete && names.empty()) {
        return Result<Report>::failure(
            make_error(AzErrorCode::JobspecInvalid, "delete: no entry names given", "pass the entries or directories to remove"));
    }

    // Later duplicates win, mirroring the CLI's last-wins option rule.
    std::map<std::string, std::size_t> winner;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        winner[inputs[i].name] = i;
    }

    std::unique_ptr<IArchiveReader> original;
    std::vector<EntryInfo> existing;
    if (archive_exists) {
        format::OpenOptions options;
        options.path = request.archive;
        auto opened = FormatRegistry::instance().open_reader(format, options);
        if (!opened) {
            return Result<Report>::failure(opened.error());
        }
        original = std::move(opened.value());
        auto listed = original->list();
        if (!listed) {
            return Result<Report>::failure(listed.error());
        }
        existing = std::move(listed.value());
    }

    Report report;
    std::vector<char> keep(existing.size(), 1);
    std::vector<std::size_t> replacement(existing.size(), AURORA_K_NO_INDEX);
    std::vector<char> matched(inputs.size(), 0);
    for (std::size_t i = 0; i < existing.size(); ++i) {
        const bool drop = (request.mode == Mode::Sync && !winner.contains(existing[i].path)) ||
                          (request.mode == Mode::Delete && matches_name(existing[i].path, names));
        if (drop) {
            keep[i] = 0;
        }
        if (keep[i] == 0) {
            ++report.removed;
            continue;
        }
        const auto found = winner.find(existing[i].path);
        if (found == winner.end()) {
            continue;
        }
        const Input &input = inputs[found->second];
        matched[found->second] = 1;
        bool replace = false;
        switch (request.mode) {
        case Mode::Add:
        case Mode::Copy:
            replace = true;
            break;
        case Mode::Update:
            replace = newer_or_other_kind(input, existing[i]);
            break;
        case Mode::Sync:
            replace = differs(input, existing[i]);
            break;
        case Mode::Delete:
            break;
        }
        if (replace) {
            replacement[i] = found->second;
            ++report.replaced;
        }
    }

    const std::string temp = temp_path_for(request.archive);
    TempFile temp_guard(temp);
    SourceCache sources;
    {
        auto created = FormatRegistry::instance().create_writer(format, temp, request.create);
        if (!created) {
            return Result<Report>::failure(created.error());
        }
        IArchiveWriter &writer = *created.value();

        // Existing order is preserved; replaced entries keep their original position.
        for (std::size_t i = 0; i < existing.size(); ++i) {
            if (keep[i] == 0) {
                continue;
            }
            auto written = replacement[i] == AURORA_K_NO_INDEX
                               ? write_from_entry(writer, existing[i], *original, i)
                               : write_input(writer, inputs[replacement[i]], sources);
            if (!written) {
                return Result<Report>::failure(written.error());
            }
            report.bytes_written += written.value();
            if (replacement[i] == AURORA_K_NO_INDEX) {
                ++report.kept;
            }
        }
        if (request.mode != Mode::Delete) {
            // New names go after the surviving entries, in input order.
            for (std::size_t i = 0; i < inputs.size(); ++i) {
                if (matched[i] != 0 || winner[inputs[i].name] != i) {
                    continue;
                }
                auto written = write_input(writer, inputs[i], sources);
                if (!written) {
                    return Result<Report>::failure(written.error());
                }
                report.bytes_written += written.value();
                ++report.added;
            }
        }
        auto finished = writer.finish();
        if (!finished) {
            return Result<Report>::failure(finished.error());
        }
        created.value().reset();  // closes the temporary file before the swap
    }

    sources = SourceCache{};  // release copy readers (Windows keeps replaced files locked)
    original.reset();         // release the old archive before replacing it
    auto swapped = replace_file(temp, request.archive);
    if (!swapped) {
        return Result<Report>::failure(swapped.error());
    }
    temp_guard.release();
    return Result<Report>::success(report);
}

}  // namespace az::update
