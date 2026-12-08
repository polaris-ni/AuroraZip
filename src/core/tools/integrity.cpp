/// @file src/core/tools/integrity.cpp
/// @brief Whole-archive integrity test (FR-TOOL-03, 01 §10).
///
/// The run mirrors extraction minus the destination: same opener, same 64 KiB block loop,
/// same cancel checkpoints, but every block is discarded after being counted. That keeps
/// the cancel budget identical to `-x` (FR-EXT-05) and means a damaged entry cannot leave
/// a half-written file behind, because nothing is ever written.

#include "az/tools/integrity.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "az/format/archive.h"
#include "az/format/registry.h"
#include "az/io/archive.h"

namespace az::tools {
namespace {

constexpr std::size_t AURORA_K_BLOCK_BYTES = std::size_t{64} * 1024;

/// @brief Publish one event when a stream is attached.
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
void record(TestReport &report, std::uint64_t index, const std::string &entry, AzErrorCode code,
            const std::string &message) {
    report.failures.push_back(TestFailure{.index = index, .entry = entry, .code = code, .message = message});
}

}  // namespace

auto test(const TestRequest &request) -> Result<TestReport> {
    auto opened = io::open_archive(request.archive, request.format, request.task_id, false, request.password);
    if (!opened) {
        return Result<TestReport>::failure(opened.error());
    }
    format::IArchiveReader &reader = *opened.value().reader;
    auto listed = reader.list();
    if (!listed) {
        Error error = listed.error();
        error.message = "test: cannot list \"" + request.archive + "\": " + error.message;
        return Result<TestReport>::failure(std::move(error));
    }
    const std::vector<format::EntryInfo> &entries = listed.value();

    TestReport report;
    report.format = opened.value().format;
    report.entries = entries.size();
    double total = 0.0;
    for (const auto &entry : entries) {
        if (entry.size > 0) {
            total += static_cast<double>(entry.size);
        }
    }
    emit(request.events, AzEventKind::Started, request.task_id, 0.0, total, {},
         AzErrorCode::Unknown, "testing " + std::string{format::slug(report.format)});

    double done = 0.0;
    std::vector<std::uint8_t> buffer(AURORA_K_BLOCK_BYTES);
    for (std::size_t index = 0; index < entries.size(); ++index) {
        if (request.control != nullptr) {
            if (auto ready = request.control->checkpoint(); !ready) {
                report.cancelled = true;
                emit(request.events, AzEventKind::Cancelled, request.task_id, done, total, {},
                     ready.error().code, ready.error().message);
                break;
            }
        }
        const format::EntryInfo &entry = entries[index];
        if (entry.kind != format::EntryKind::File) {
            // Directories and links carry no payload stream; their declared sizes are not
            // payload sizes, so decoding them would manufacture false failures.
            continue;
        }
        auto sink = reader.open_entry(index, request.password);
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
            report.bytes += got;
            done += static_cast<double>(got);
            emit(request.events, AzEventKind::Progress, request.task_id, done, total, entry.path,
                 AzErrorCode::Unknown, {});
            if (request.control != nullptr) {
                if (auto ready = request.control->checkpoint(); !ready) {
                    report.cancelled = true;
                    emit(request.events, AzEventKind::Cancelled, request.task_id, done, total, entry.path,
                         ready.error().code, ready.error().message);
                    break;
                }
            }
        }
        if (report.cancelled) {
            break;
        }
        if (broken) {
            continue;
        }
        // `finish()` is where every container validates its checksum. A member without one
        // still ends here; `unchecksummed` counts those so the summary never implies more
        // verification than actually happened.
        if (auto finished = sink.value()->finish(); !finished) {
            record(report, index, entry.path, finished.error().code, finished.error().message);
            continue;
        }
        if (entry.size >= 0 && std::cmp_not_equal(decoded, entry.size)) {
            record(report, index, entry.path, AzErrorCode::FormatCorrupt,
                   "decoded " + std::to_string(decoded) + " bytes but the entry declares " + std::to_string(entry.size));
            continue;
        }
        ++report.checked;
        if (!entry.has_crc) {
            ++report.unchecksummed;
        }
        emit(request.events, AzEventKind::ItemDone, request.task_id, done, total, entry.path, AzErrorCode::Unknown, {});
    }

    if (!report.cancelled) {
        emit(request.events, AzEventKind::Finished, request.task_id, done, total, {},
             report.ok() ? AzErrorCode::Unknown : AzErrorCode::FormatCorruptPartial,
             report.ok() ? "all entries verified" : "some entries failed verification");
    }
    return Result<TestReport>::success(std::move(report));
}

}  // namespace az::tools
