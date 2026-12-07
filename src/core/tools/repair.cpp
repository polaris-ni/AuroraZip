/// @file src/core/tools/repair.cpp
/// @brief Index recovery into a new archive (FR-TOOL-04, 01 §10).
///
/// Two passes over the recovered listing keep the output honest and the memory bounded:
///  - verify: decode every entry into a discard counter and let `finish()` validate the
///    checksum, recording failures by entry index; only verified entries are eligible;
///  - write: re-open the verified entries and feed the decoded stream straight into the
///    container writer through a `ByteReader` adapter, so no payload is buffered here
///    (the writer owns its own per-entry buffer).
///
/// Re-opening instead of buffering means a 3 GB entry costs the same memory as a 3 KB one;
/// the price is one extra decode of the recovered data, which is what "verify before
/// writing" costs anywhere.

#include "az/tools/repair.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "az/format/archive.h"
#include "az/format/registry.h"
#include "az/io/archive.h"

namespace az::tools {
namespace {

constexpr std::size_t AURORA_K_BLOCK_BYTES = std::size_t{64} * 1024;

void emit(EventStream *stream, AzEventKind kind, std::uint64_t task_id, double done, double total,
          const std::string &item, AzErrorCode code, const std::string &message) {
    if (stream == nullptr) {
        return;
    }
    AzEvent event;
    event.kind = kind;
    event.task_id = task_id;
    event.done = done;
    event.total = total;
    event.item = item;
    event.code = code;
    event.message = message;
    stream->emit(event);
}

/// @brief Append one failure with its entry index.
void record(RepairReport &report, std::uint64_t index, const std::string &entry, AzErrorCode code,
            const std::string &message) {
    report.failures.push_back(RepairFailure{.index = index, .entry = entry, .code = code, .message = message});
}

/// @brief `format::ByteReader` over one entry's decoded stream.
///
/// The writer pulls; this forwards. Errors from the sink surface as a failed `add()`,
/// which the caller treats as fatal because the output is already partially written.
class SinkReader final : public format::ByteReader {
  public:
    explicit SinkReader(format::DecompressSink *sink) : sink_(sink) {}

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        return sink_->read(out, want, got);
    }

  private:
    format::DecompressSink *sink_;  ///< not owned; the reader's sink outlives the writer call
};

/// @brief Removes the output archive unless the run committed it.
class OutputGuard final {
  public:
    explicit OutputGuard(std::string path) : path_(std::move(path)) {}
    OutputGuard(const OutputGuard &) = delete;
    auto operator=(const OutputGuard &) -> OutputGuard & = delete;
    OutputGuard(OutputGuard &&) = delete;
    auto operator=(OutputGuard &&) -> OutputGuard & = delete;
    ~OutputGuard() noexcept {
        if (committed_) {
            return;
        }
        try {
            std::error_code ignored;
            std::filesystem::remove(path_, ignored);
        } catch (...) {
            return;  // cleanup must not escape a destructor: the run already reported failure
        }
    }

    void commit() { committed_ = true; }

  private:
    std::string path_;
    bool committed_ = false;
};

}  // namespace

auto repair(const RepairRequest &request) -> Result<RepairReport> {
    if (request.output.empty()) {
        return Result<RepairReport>::failure(
            make_error(AzErrorCode::JobspecInvalid, "repair: no output path given", "pass the repaired archive path"));
    }
    std::error_code ec;
    if (std::filesystem::exists(request.output, ec)) {
        return Result<RepairReport>::failure(make_error(
            AzErrorCode::JobspecInvalid, "repair: \"" + request.output + "\" already exists",
            "repair never overwrites; choose a new output path"));
    }

    auto opened = io::open_archive(request.archive, format::Format::Unknown, request.task_id, /*recover_index=*/true);
    if (!opened) {
        return Result<RepairReport>::failure(opened.error());
    }
    format::IArchiveReader &reader = *opened.value().reader;
    if (!reader.supports_repair()) {
        return Result<RepairReport>::failure(make_error(
            AzErrorCode::FormatUnsupported, "repair: this container has no index-rebuild path",
            std::string{"only zip rebuilds its index today"}));
    }
    auto listed = reader.list();
    if (!listed) {
        Error error = listed.error();
        error.message = "repair: cannot list \"" + request.archive + "\": " + error.message;
        return Result<RepairReport>::failure(std::move(error));
    }
    const std::vector<format::EntryInfo> &entries = listed.value();
    auto meta = reader.meta();
    if (!meta) {
        return Result<RepairReport>::failure(meta.error());
    }

    RepairReport report;
    report.format = opened.value().format;
    report.index_rebuilt = meta.value().index_rebuilt;
    report.truncated = meta.value().truncated;
    report.entries = entries.size();

    double total = 0.0;
    for (const auto &entry : entries) {
        if (entry.size > 0) {
            total += static_cast<double>(entry.size);
        }
    }
    emit(request.events, AzEventKind::Started, request.task_id, 0.0, total, {},
         AzErrorCode::Unknown, "repairing " + std::string{format::slug(report.format)});

    // Pass 1: verify. Every entry either proves itself here or is left out of the output.
    std::vector<bool> verified(entries.size(), false);
    std::vector<std::uint8_t> buffer(AURORA_K_BLOCK_BYTES);
    double done = 0.0;
    for (std::size_t index = 0; index < entries.size(); ++index) {
        if (request.control != nullptr) {
            if (auto ready = request.control->checkpoint(); !ready) {
                report.cancelled = true;
                emit(request.events, AzEventKind::Cancelled, request.task_id, done, total, {}, ready.error().code,
                     ready.error().message);
                return Result<RepairReport>::success(std::move(report));
            }
        }
        const format::EntryInfo &entry = entries[index];
        if (entry.kind != format::EntryKind::File) {
            // Metadata-only entries are always recoverable: there is no payload to verify.
            verified[index] = true;
            continue;
        }
        auto sink = reader.open_entry(index, nullptr);
        if (!sink) {
            record(report, index, entry.path, sink.error().code, sink.error().message);
            continue;
        }
        std::uint64_t decoded = 0;
        bool broken = false;
        for (;;) {
            std::size_t got = 0;
            auto read = sink.value()->read(buffer.data(), buffer.size(), got);
            if (!read) {
                record(report, index, entry.path, read.error().code, read.error().message);
                broken = true;
                break;
            }
            if (got == 0) {
                break;
            }
            decoded += got;
            done += static_cast<double>(got);
            emit(request.events, AzEventKind::Progress, request.task_id, done, total, entry.path, AzErrorCode::Unknown, {});
            if (request.control != nullptr) {
                if (auto ready = request.control->checkpoint(); !ready) {
                    report.cancelled = true;
                    emit(request.events, AzEventKind::Cancelled, request.task_id, done, total, entry.path,
                         ready.error().code, ready.error().message);
                    return Result<RepairReport>::success(std::move(report));
                }
            }
        }
        if (broken) {
            continue;
        }
        if (auto finished = sink.value()->finish(); !finished) {
            record(report, index, entry.path, finished.error().code, finished.error().message);
            continue;
        }
        if (entry.size >= 0 && std::cmp_not_equal(decoded, entry.size)) {
            record(report, index, entry.path, AzErrorCode::FormatCorrupt,
                   "decoded " + std::to_string(decoded) + " bytes but the entry declares " + std::to_string(entry.size));
            continue;
        }
        verified[index] = true;
        report.bytes += decoded;
    }

    // Pass 2: write the verified entries into a fresh archive.
    format::CreateOptions options;
    options.codec = request.codec;
    options.level = request.level;
    options.threads = request.threads;
    options.comment = meta.value().comment;
    // Declared before the writer so it is destroyed *after* it: the stream has to be
    // closed before the partial file can be removed on Windows.
    OutputGuard guard(request.output);
    auto created = format::FormatRegistry::instance().create_writer(report.format, request.output, options);
    if (!created) {
        return Result<RepairReport>::failure(created.error());
    }
    format::IArchiveWriter &writer = *created.value();

    std::vector<std::uint8_t> empty;
    for (std::size_t index = 0; index < entries.size(); ++index) {
        if (!verified[index]) {
            continue;
        }
        if (request.control != nullptr) {
            if (auto ready = request.control->checkpoint(); !ready) {
                report.cancelled = true;
                emit(request.events, AzEventKind::Cancelled, request.task_id, done, total, {}, ready.error().code,
                     ready.error().message);
                return Result<RepairReport>::success(std::move(report));  // guard removes the partial output
            }
        }
        const format::EntryInfo &entry = entries[index];
        format::EntryInfo info = entry;
        Result<void> added = Result<void>::success();
        if (entry.kind == format::EntryKind::File) {
            auto sink = reader.open_entry(index, nullptr);
            if (!sink) {
                // Pass 1 verified it, so a failure here is an io-level surprise; a silent
                // skip would turn into a hole in the archive, which is worse.
                return Result<RepairReport>::failure(sink.error());
            }
            SinkReader source{sink.value().get()};
            added = writer.add(info, source);
        } else {
            auto source = format::make_memory_reader(empty);
            added = writer.add(info, *source);
        }
        if (!added) {
            return Result<RepairReport>::failure(added.error());
        }
        ++report.recovered;
        emit(request.events, AzEventKind::ItemDone, request.task_id, done, total, entry.path, AzErrorCode::Unknown, {});
    }
    if (auto finished = writer.finish(); !finished) {
        return Result<RepairReport>::failure(finished.error());
    }
    guard.commit();

    report.failed = report.failures.size();
    report.output = request.output;
    emit(request.events, AzEventKind::Finished, request.task_id, done, total, {},
         report.ok() ? AzErrorCode::Unknown : AzErrorCode::FormatCorruptPartial,
         report.ok() ? "every entry was recovered" : "some entries could not be recovered");
    return Result<RepairReport>::success(std::move(report));
}

}  // namespace az::tools
