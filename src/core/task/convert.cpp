/// @file src/core/task/convert.cpp
/// @brief JobSpec v2 `convert`: reader -> writer streaming re-pack (FR-TOOL-05).
///
/// Conversion never touches the filesystem layout: it copies entry names, kinds,
/// mtimes and metadata from the source container to the target writer, and streams each
/// payload in bounded blocks. The output is built in a sibling temporary and swapped in
/// only after the writer's `finish()` succeeded, so a failed or cancelled run never
/// leaves a half archive under the user's target name.

#include "actions.h"

#include <chrono>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "atomic_file.h"

#include "az/error.h"
#include "az/events.h"
#include "az/exit_map.h"
#include "az/extract.h"
#include "az/format/format.h"
#include "az/format/registry.h"
#include "az/io/archive.h"
#include "az/io/path.h"
#include "az/io/volume.h"

namespace az::task::detail {
namespace {

namespace fs = std::filesystem;
namespace fmt = az::format;

constexpr std::chrono::milliseconds kProgressInterval{100};

/// @brief Progress + pause/cancel state for the convert loop (same units as update).
struct ProgressSink {
    extract::Control *control = nullptr;
    EventStream *events = nullptr;
    std::uint64_t task_id = 0;
    double total = 0.0;
    double done = 0.0;
    std::chrono::steady_clock::time_point last_emit{};

    auto checkpoint() -> Result<void> {
        return control == nullptr ? Result<void>::success() : control->checkpoint();
    }

    auto add(std::uint64_t bytes, const std::string &item) -> Result<void> {
        done += static_cast<double>(bytes);
        if (total > 0.0 && done > total) {
            done = total;
        }
        if (auto allowed = checkpoint(); !allowed) {
            return allowed;
        }
        publish(AzEventKind::Progress, item);
        return Result<void>::success();
    }

    void finish_item(const std::string &item) {
        if (total > 0.0 && done > total) {
            done = total;
        }
        publish(AzEventKind::ItemDone, item);
        last_emit = {};
    }

    void publish(AzEventKind kind, const std::string &item) {
        if (events == nullptr) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (kind == AzEventKind::Progress && last_emit.time_since_epoch().count() != 0 &&
            now - last_emit < kProgressInterval) {
            return;
        }
        last_emit = now;
        AzEvent event;
        event.kind = kind;
        event.task_id = task_id;
        event.done = done;
        event.total = total;
        event.item = item;
        events->emit(event);
    }
};

/// @brief Adapter: DecompressSink's pull API is already ByteReader-shaped.
class SinkReader final : public fmt::ByteReader {
  public:
    explicit SinkReader(fmt::DecompressSink &sink) : sink_(sink) {}

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        return sink_.read(out, want, got);
    }

  private:
    fmt::DecompressSink &sink_;
};

/// @brief ByteReader shim that accounts bytes and checks pause/cancel per block.
class ProgressReader final : public fmt::ByteReader {
  public:
    ProgressReader(fmt::ByteReader &source, ProgressSink &sink, std::string item)
        : source_(source), sink_(sink), item_(std::move(item)) {}

    auto read(std::uint8_t *out, std::size_t want, std::size_t &got) -> Result<void> override {
        auto result = source_.read(out, want, got);
        if (!result) {
            return result;
        }
        if (got > 0) {
            if (auto allowed = sink_.add(got, item_); !allowed) {
                return allowed;
            }
        }
        return result;
    }

  private:
    fmt::ByteReader &source_;
    ProgressSink &sink_;
    std::string item_;
};

/// @brief Resolve the target format from `--format` or the output extension.
auto target_format(const JobSpec &job, fmt::Format &out) -> Result<void> {
    out = fmt::Format::Unknown;
    if (!job.format.empty()) {
        if (!fmt::from_slug(job.format, out)) {
            return Result<void>::failure(
                make_error(AzErrorCode::CliOptionInvalid, "unknown archive format \"" + job.format + "\""));
        }
    } else {
        out = fmt::probe({}, job.archive);
    }
    if (out == fmt::Format::Unknown) {
        return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                "cannot infer the target format from \"" + job.archive + "\"",
                                                "pass --format or use a known archive extension"));
    }
    return fmt::ensure_creatable(fmt::slug(out));
}

/// @brief Sum the entry payloads the writer will consume, for the progress denominator.
auto entry_total(const std::vector<fmt::EntryInfo> &entries) -> std::uint64_t {
    std::uint64_t total = 0;
    for (const auto &entry : entries) {
        if (entry.kind == fmt::EntryKind::Directory) {
            continue;
        }
        total += static_cast<std::uint64_t>(entry.size > 0 ? entry.size : 0);
    }
    return total;
}

/// @brief Whether the output already exists (convert never overwrites silently).
auto output_exists(const std::string &path, bool &exists) -> Result<void> {
    std::error_code ec;
    exists = fs::exists(io::to_path(path), ec);
    if (ec) {
        return Result<void>::failure(make_error(AzErrorCode::IoDiskFull,
                                                "cannot inspect the target \"" + path + "\"",
                                                "check the target directory"));
    }
    return Result<void>::success();
}

}  // namespace

auto convert(const JobSpec &job, const Hooks &hooks, AzExit &exit_out) -> Result<void> {
    if (job.inputs.size() != 1) {
        exit_out = AzExit::CommandLine;
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid,
                                                "convert needs exactly one source archive",
                                                "pass the source after the output path"));
    }

    bool exists = false;
    if (auto checked = output_exists(job.archive, exists); !checked) {
        exit_out = exit_for(checked.error());
        return checked;
    }
    if (exists) {
        exit_out = AzExit::CommandLine;
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid,
                                                "convert target already exists: \"" + job.archive + "\"",
                                                "choose a new output name; convert never overwrites"));
    }

    fmt::Format target = fmt::Format::Unknown;
    if (auto resolved = target_format(job, target); !resolved) {
        exit_out = exit_for(resolved.error());
        return resolved;
    }

    std::uint64_t volume_bytes = 0;
    if (auto parsed = parse_size(job.volume, volume_bytes); !parsed) {
        exit_out = exit_for(parsed.error());
        return parsed;
    }
    const bool split = volume_bytes > 0;
    if (split) {
        const auto first_part = job.archive + ".001";
        std::error_code same_ec;
        const auto a = fs::absolute(io::to_path(first_part), same_ec).lexically_normal();
        same_ec.clear();
        const auto b = fs::absolute(io::to_path(job.inputs.front()), same_ec).lexically_normal();
        if (!same_ec && a == b) {
            exit_out = AzExit::CommandLine;
            return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid,
                                                    "split output would overwrite the source archive",
                                                    "choose a different output base name"));
        }
    }

    const std::string &source_path = job.inputs.front();
    auto opened = io::open_archive(source_path, fmt::Format::Unknown, hooks.task_id, false, job.password.get());
    if (!opened) {
        exit_out = exit_for(opened.error());
        return Result<void>::failure(opened.error());
    }
    auto entries = opened.value().reader->list();
    if (!entries) {
        exit_out = exit_for(entries.error());
        return Result<void>::failure(entries.error());
    }

    const std::uint64_t payload_total = entry_total(entries.value());
    std::error_code ec;
    const auto source_bytes = fs::file_size(io::to_path(source_path), ec);
    const std::uint64_t source_size = ec ? 0 : static_cast<std::uint64_t>(source_bytes);
    const fs::path target_path = io::to_path(job.archive);
    const std::string target_dir =
        io::to_utf8(target_path.parent_path().empty() ? fs::path{"."} : target_path.parent_path());
    const std::uint64_t needed = split ? (payload_total + source_size) * 2 : payload_total + source_size;
    if (auto space = io::ensure_space(target_dir, needed); !space) {
        exit_out = exit_for(space.error());
        return space;
    }

    ProgressSink progress;
    progress.control = hooks.control;
    progress.events = hooks.events;
    progress.task_id = hooks.task_id;
    progress.total = static_cast<double>(payload_total);

    const std::string temp = temp_path_for(job.archive);
    TempFile guard(temp);

    fmt::CreateOptions create;
    create.level = job.level;
    create.threads = job.threads;
    create.solid = job.solid;
    create.comment = job.comment;
    create.store_mtime = true;
    create.password = nullptr;  // v2 converts to a plaintext target (proposal §2.2)
    std::uint64_t dict = 0;
    if (auto parsed = parse_size(job.dict, dict); !parsed) {
        exit_out = exit_for(parsed.error());
        return parsed;
    }
    create.dict_size = static_cast<std::size_t>(dict);

    {
        auto created = fmt::FormatRegistry::instance().create_writer(target, temp, create);
        if (!created) {
            exit_out = exit_for(created.error());
            return Result<void>::failure(created.error());
        }
        auto &writer = created.value();

        for (std::size_t i = 0; i < entries.value().size(); ++i) {
            if (auto ready = progress.checkpoint(); !ready) {
                exit_out = AzExit::Cancelled;
                return ready;
            }
            fmt::EntryInfo info = entries.value()[i];
            info.codec.clear();
            info.encrypted = false;
            info.header_encrypted = false;

            if (info.kind == fmt::EntryKind::Directory || info.kind == fmt::EntryKind::Symlink) {
                auto empty = fmt::make_memory_reader({});
                if (auto added = writer->add(info, *empty); !added) {
                    exit_out = exit_for(added.error());
                    return added;
                }
            } else {
                auto sink = opened.value().reader->open_entry(i, job.password.get());
                if (!sink) {
                    exit_out = exit_for(sink.error());
                    return Result<void>::failure(sink.error());
                }
                SinkReader source(*sink.value());
                ProgressReader counted(source, progress, info.path);
                if (auto added = writer->add(info, counted); !added) {
                    exit_out = exit_for(added.error());
                    return added;
                }
                if (auto checked = sink.value()->finish(); !checked) {
                    exit_out = exit_for(checked.error());
                    return checked;
                }
            }
            progress.finish_item(info.path);
        }

        if (auto finished = writer->finish(); !finished) {
            exit_out = exit_for(finished.error());
            return finished;
        }
        writer.reset();  // close the temporary before the swap
    }

    if (auto ready = progress.checkpoint(); !ready) {
        exit_out = AzExit::Cancelled;
        return ready;
    }
    if (split) {
        io::VolumeOptions options;
        options.volume_bytes = volume_bytes;
        auto produced = io::split(temp, job.archive, options);
        if (!produced) {
            exit_out = exit_for(produced.error());
            return Result<void>::failure(produced.error());
        }
        std::printf("converted %s -> %s (%zu volumes, %llu bytes)\n", source_path.c_str(), job.archive.c_str(),
                    produced.value().parts.size(), static_cast<unsigned long long>(produced.value().bytes));
    } else {
        if (auto swapped = replace_file(temp, job.archive); !swapped) {
            exit_out = exit_for(swapped.error());
            return swapped;
        }
        guard.release();
        std::printf("converted %s -> %s (%zu entries, %llu bytes)\n", source_path.c_str(), job.archive.c_str(),
                    entries.value().size(), static_cast<unsigned long long>(payload_total));
    }
    exit_out = AzExit::Ok;
    return Result<void>::success();
}

}  // namespace az::task::detail
