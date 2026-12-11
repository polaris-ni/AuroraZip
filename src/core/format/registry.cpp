/// @file src/core/format/registry.cpp
/// @brief Format registry with the structural writer gate (codespec/specification/01 §2).

#include "az/format/registry.h"

#include <algorithm>
#include <utility>

namespace az::format {

auto FormatRegistry::instance() -> FormatRegistry & {
    static FormatRegistry singleton;
    return singleton;
}

auto FormatRegistry::register_reader(Format format, ReaderFactory factory) -> Result<void> {
    if (!factory) {
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "null reader factory",
                                                "register a callable that returns a reader"));
    }
    // caps is the frozen contract; registering a reader for a decode-forbidden format
    // would make the capability report lie, so it is rejected here.
    if (!caps_of(format).can_extract) {
        return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                std::string{"format \""} + slug(format) + "\" is not extractable",
                                                "only register readers for formats marked readable"));
    }
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &[served, existing] : readers_) {
        if (served == format) {
            existing = std::move(factory);  // replace, so re-init after reset() is idempotent
            return Result<void>::success();
        }
    }
    readers_.emplace_back(format, std::move(factory));
    return Result<void>::success();
}

auto FormatRegistry::register_writer(Format format, WriterFactory factory) -> Result<void> {
    if (!factory) {
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "null writer factory",
                                                "register a callable that returns a writer"));
    }
    // The RAR gate. caps.can_create is false for Rar4/Rar5 and for every decode-only
    // container, and no code path can reach here claiming otherwise without also
    // changing the frozen table in format.cpp (01 §2, AGENTS.md rule 7).
    if (!caps_of(format).can_create) {
        return Result<void>::failure(
            make_error(AzErrorCode::FormatUnsupported,
                       std::string{"format \""} + slug(format) + "\" cannot be created by this product",
                       "RAR creation is out of scope (licence); choose 7z, zip or tar"));
    }
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &[served, existing] : writers_) {
        if (served == format) {
            existing = std::move(factory);
            return Result<void>::success();
        }
    }
    writers_.emplace_back(format, std::move(factory));
    return Result<void>::success();
}

auto FormatRegistry::has_reader(Format format) const -> bool {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::any_of(readers_.begin(), readers_.end(),
                       [format](const auto &entry) { return entry.first == format; });
}

auto FormatRegistry::has_writer(Format format) const -> bool {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::any_of(writers_.begin(), writers_.end(),
                       [format](const auto &entry) { return entry.first == format; });
}

auto FormatRegistry::open_reader(Format format, const OpenOptions &options) const
    -> Result<std::unique_ptr<IArchiveReader>> {
    ReaderFactory factory;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto &entry : readers_) {
            if (entry.first == format) {
                factory = entry.second;
                break;
            }
        }
    }
    if (!factory) {
        const std::string name{slug(format)};
        if (!caps_of(format).can_extract) {
            return Result<std::unique_ptr<IArchiveReader>>::failure(
                make_error(AzErrorCode::FormatUnsupported, "format \"" + name + "\" cannot be extracted",
                           "supported for extraction: 7z, zip, tar, gz, bz2, xz, zst, cab, iso, cpio, ar, rpm, deb, rar"));
        }
        return Result<std::unique_ptr<IArchiveReader>>::failure(
            make_error(AzErrorCode::FormatUnsupported, "no reader registered for \"" + name + "\"",
                       "the container implementation for this format has not landed yet"));
    }
    if (options.path.empty()) {
        return Result<std::unique_ptr<IArchiveReader>>::failure(
            make_error(AzErrorCode::JobspecInvalid, "empty archive path", "pass -a <archive>"));
    }
    return factory(options);
}

auto FormatRegistry::create_writer(Format format, const std::string &path, const CreateOptions &options) const
    -> Result<std::unique_ptr<IArchiveWriter>> {
    WriterFactory factory;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto &entry : writers_) {
            if (entry.first == format) {
                factory = entry.second;
                break;
            }
        }
    }
    if (!factory) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::FormatUnsupported,
                       std::string{"cannot create \""} + slug(format) + "\": no writer registered",
                       "supported for creation: 7z, zip, tar, gz, bz2, xz, zst, lz4"));
    }
    if (path.empty()) {
        return Result<std::unique_ptr<IArchiveWriter>>::failure(
            make_error(AzErrorCode::JobspecInvalid, "empty archive path", "pass -a <archive>"));
    }
    return factory(path, options);
}

auto FormatRegistry::readable_formats() const -> std::vector<std::string> {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> out;
    out.reserve(readers_.size());
    for (const auto &entry : readers_) {
        out.emplace_back(slug(entry.first));
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

auto FormatRegistry::writable_formats() const -> std::vector<std::string> {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> out;
    out.reserve(writers_.size());
    for (const auto &entry : writers_) {
        out.emplace_back(slug(entry.first));
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

void FormatRegistry::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    readers_.clear();
    writers_.clear();
}

namespace sevenzip {
void register_container();
void register_writer();
}  // namespace sevenzip

namespace zip {
void register_container();
void register_writer();
}  // namespace zip

namespace tar {
void register_container();
void register_writer();
}  // namespace tar

namespace gzip {
void register_container();
void register_writer();
}  // namespace gzip

namespace bzip2 {
void register_container();
void register_writer();
}  // namespace bzip2

namespace xz {
void register_container();
void register_writer();
}  // namespace xz

namespace zstd {
void register_container();
void register_writer();
}  // namespace zstd

namespace cab {
void register_container();
}  // namespace cab

namespace rpm {
void register_container();
}  // namespace rpm

namespace deb {
void register_container();
}  // namespace deb

namespace cpio {
void register_container();
}  // namespace cpio

namespace ar {
void register_container();
}  // namespace ar

namespace iso {
void register_container();
}  // namespace iso

namespace msi {
void register_container();
}  // namespace msi

namespace chm {
void register_container();
}  // namespace chm

namespace wim {
void register_container();
}  // namespace wim

namespace rar {
void register_container();
}  // namespace rar

void register_builtin_containers() {
    // Container implementations arrive in TASK.md T1.3-T1.7 (7z first, then zip, tar,
    // the decode-only set). The 7z/zip/tar containers and the gz/bz2/xz/zst
    // single-stream pair land with T1.3-T1.5; each register_* is a no-op when its
    // sources are not linked, so the pipeline reports format-unsupported truthfully
    // instead of writing or reading a partial file.
    sevenzip::register_container();
    sevenzip::register_writer();
    zip::register_container();
    zip::register_writer();
    tar::register_container();
    tar::register_writer();
    gzip::register_container();
    gzip::register_writer();
    bzip2::register_container();
    bzip2::register_writer();
    xz::register_container();
    xz::register_writer();
    zstd::register_container();
    zstd::register_writer();
    // Read-only package/container set (TASK.md T1.6): no writer exists for any of them,
    // and the capability table says so, so a create request is refused before this point.
    cab::register_container();
    rpm::register_container();
    deb::register_container();
    iso::register_container();
    cpio::register_container();
    ar::register_container();
    msi::register_container();
    chm::register_container();
    wim::register_container();
    // RAR4/RAR5 read through the vendor's unRAR decoder; no writer exists (AGENTS rule 7).
    rar::register_container();
}

}  // namespace az::format
