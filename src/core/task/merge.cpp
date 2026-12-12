/// @file src/core/task/merge.cpp
/// @brief JobSpec v2 `merge`: join split volumes, validate, optionally re-split (FR-FMT-02).
///
/// The join is a bounded streaming copy through `io::VolumeReader`, so pause/cancel and
/// progress work without materialising an extra in-memory copy. The joined archive is
/// opened once to prove the header/index is readable before it is swapped in. With
/// `--volume`, the validated single file is split into `name.001...` and removed.

#include "actions.h"

#include <algorithm>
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
#include "az/format/registry.h"
#include "az/io/archive.h"
#include "az/io/path.h"
#include "az/io/stream.h"
#include "az/io/volume.h"

namespace az::task::detail {
namespace {

namespace fs = std::filesystem;
namespace fmt = az::format;

constexpr std::chrono::milliseconds kProgressInterval{100};
constexpr std::size_t kCopySlice = 1024U * 1024U;

/// @brief Progress + pause/cancel for the bounded join copy.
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

/// @brief Compare two user paths after making both absolute and lexically normal.
auto same_path(const std::string &left, const std::string &right) -> bool {
    std::error_code ec;
    const auto a = fs::absolute(io::to_path(left), ec).lexically_normal();
    if (ec) {
        return left == right;
    }
    ec.clear();
    const auto b = fs::absolute(io::to_path(right), ec).lexically_normal();
    if (ec) {
        return left == right;
    }
    return a == b;
}

/// @brief Discover the set and, for an explicit part list, prove it matches.
auto resolve_volumes(const std::vector<std::string> &inputs, io::VolumeSet &out) -> Result<void> {
    auto discovered = io::discover(inputs.front());
    if (!discovered) {
        return Result<void>::failure(discovered.error());
    }
    out = std::move(discovered.value());
    if (inputs.size() == 1) {
        return Result<void>::success();
    }

    if (out.parts.size() == inputs.size()) {
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            if (!same_path(out.parts[i], inputs[i])) {
                return Result<void>::failure(make_error(
                    AzErrorCode::IoVolumeMissing, "explicit volume list does not match the set discovered from \"" +
                                                      inputs.front() + "\"",
                    "pass only the first part, or list every part in order"));
            }
        }
        return Result<void>::success();
    }

    // An explicit list is accepted when each entry exists as a regular file; this covers
    // callers that already know the exact parts and do not want discovery to guess.
    io::VolumeSet explicit_set;
    for (const std::string &input : inputs) {
        std::error_code ec;
        if (!fs::is_regular_file(io::to_path(input), ec) || ec) {
            return Result<void>::failure(make_error(AzErrorCode::IoVolumeMissing,
                                                    "volume part not found: \"" + input + "\""));
        }
        const auto size = fs::file_size(io::to_path(input), ec);
        if (ec) {
            return Result<void>::failure(make_error(AzErrorCode::IoVolumeMissing,
                                                    "cannot read volume part: \"" + input + "\""));
        }
        explicit_set.parts.push_back(input);
        explicit_set.bytes += static_cast<std::uint64_t>(size);
    }
    out = std::move(explicit_set);
    return Result<void>::success();
}

/// @brief Stream the set into @p target with pause/cancel and progress.
auto join_stream(const io::VolumeSet &volumes, const std::string &target, ProgressSink &progress)
    -> Result<void> {
    auto reader = io::VolumeReader::open(volumes);
    if (!reader) {
        return Result<void>::failure(reader.error());
    }
    auto writer = io::FileWriter::create(target);
    if (!writer) {
        return Result<void>::failure(writer.error());
    }
    std::vector<std::uint8_t> slice(kCopySlice);
    for (;;) {
        if (auto ready = progress.checkpoint(); !ready) {
            return ready;
        }
        std::size_t got = 0;
        if (auto read = reader.value()->read(slice.data(), slice.size(), got); !read) {
            return read;
        }
        if (got == 0) {
            break;
        }
        if (auto written = writer.value()->write(std::span<const std::uint8_t>(slice.data(), got)); !written) {
            return Result<void>::failure(written.error());
        }
        if (auto advanced = progress.add(got, target); !advanced) {
            return advanced;
        }
    }
    return writer.value()->flush();
}

/// @brief Remove `base.NNN` parts after a failed split (best effort).
void remove_parts(const std::string &base) {
    for (unsigned index = 1; index < 10000; ++index) {
        char suffix[8] = {};
        std::snprintf(suffix, sizeof(suffix), ".%03u", index);
        std::error_code ec;
        (void)fs::remove(io::to_path(base + suffix), ec);
    }
}

/// @brief Prove the joined archive is readable before it becomes visible.
auto validate_archive(const std::string &path, PasswordRef password) -> Result<void> {
    auto opened = io::open_archive(path, fmt::Format::Unknown, 0, false, password);
    if (!opened) {
        return Result<void>::failure(opened.error());
    }
    auto entries = opened.value().reader->list();
    return entries ? Result<void>::success() : Result<void>::failure(entries.error());
}

}  // namespace

auto merge(const JobSpec &job, const Hooks &hooks, AzExit &exit_out) -> Result<void> {
    if (job.inputs.empty()) {
        exit_out = AzExit::CommandLine;
        return Result<void>::failure(
            make_error(AzErrorCode::JobspecInvalid, "merge needs at least one volume entry point"));
    }

    std::error_code ec;
    if (fs::exists(io::to_path(job.archive), ec) && !ec) {
        exit_out = AzExit::CommandLine;
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid,
                                                "merge output already exists: \"" + job.archive + "\"",
                                                "choose a new output name; merge never overwrites"));
    }

    io::VolumeSet volumes;
    if (auto resolved = resolve_volumes(job.inputs, volumes); !resolved) {
        exit_out = exit_for(resolved.error());
        return resolved;
    }
    for (const std::string &input : volumes.parts) {
        if (same_path(job.archive, input)) {
            exit_out = AzExit::CommandLine;
            return Result<void>::failure(
                make_error(AzErrorCode::JobspecInvalid, "merge output must not overwrite an input volume"));
        }
    }
    const bool split_output = !job.volume.empty();
    if (split_output) {
        for (const std::string &part : volumes.parts) {
            if (same_path(job.archive + ".001", part)) {
                exit_out = AzExit::CommandLine;
                return Result<void>::failure(
                    make_error(AzErrorCode::JobspecInvalid, "split output would overwrite the input volume \"" + part + "\"",
                               "choose a different output base name"));
            }
        }
    }

    std::uint64_t volume_bytes = 0;
    if (auto parsed = parse_size(job.volume, volume_bytes); !parsed) {
        exit_out = exit_for(parsed.error());
        return parsed;
    }
    const bool split = volume_bytes > 0;

    const fs::path target_path = io::to_path(job.archive);
    const std::string target_dir =
        io::to_utf8(target_path.parent_path().empty() ? fs::path{"."} : target_path.parent_path());
    const std::uint64_t needed = split ? volumes.bytes * 2 : volumes.bytes;
    if (auto space = io::ensure_space(target_dir, needed); !space) {
        exit_out = exit_for(space.error());
        return space;
    }

    ProgressSink progress;
    progress.control = hooks.control;
    progress.events = hooks.events;
    progress.task_id = hooks.task_id;
    progress.total = static_cast<double>(volumes.bytes);

    const std::string temp = temp_path_for(split ? job.archive + ".joined" : job.archive);
    TempFile guard(temp);
    if (auto joined = join_stream(volumes, temp, progress); !joined) {
        exit_out = exit_for(joined.error());
        return joined;
    }
    if (auto ready = progress.checkpoint(); !ready) {
        exit_out = AzExit::Cancelled;
        return ready;
    }
    if (auto valid = validate_archive(temp, job.password.get()); !valid) {
        exit_out = exit_for(valid.error());
        return valid;
    }
    progress.finish_item(job.archive);

    if (!split) {
        if (auto swapped = replace_file(temp, job.archive); !swapped) {
            exit_out = exit_for(swapped.error());
            return swapped;
        }
        guard.release();
        std::printf("merged %zu parts -> %s (%llu bytes)\n", volumes.parts.size(), job.archive.c_str(),
                    static_cast<unsigned long long>(volumes.bytes));
        exit_out = AzExit::Ok;
        return Result<void>::success();
    }

    io::VolumeOptions options;
    options.volume_bytes = volume_bytes;
    auto produced = io::split(temp, job.archive, options);
    if (!produced) {
        remove_parts(job.archive);
        exit_out = exit_for(produced.error());
        return Result<void>::failure(produced.error());
    }
    std::printf("merged %zu parts -> %s (%zu volumes, %llu bytes)\n", volumes.parts.size(), job.archive.c_str(),
                produced.value().parts.size(), static_cast<unsigned long long>(produced.value().bytes));
    exit_out = AzExit::Ok;
    return Result<void>::success();
}

}  // namespace az::task::detail
