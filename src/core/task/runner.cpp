/// @file src/core/task/runner.cpp
/// @brief JobSpec dispatcher: the one place user intent reaches the engines
///        (codespec/DESIGN.md AZ-DES-01, invariant I-2; TASK.md T3.1).
///
/// Every front-end compiles its arguments into `az::JobSpec`; this file maps that
/// document onto the reader/writer/tool layers. It never talks to a UI and never
/// prints a password: output is a short ASCII summary on stdout, which the CLI
/// surfaces and the GUI ignores.

#include "az/jobspec.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "az/codepage.h"
#include "az/engine.h"
#include "az/extract.h"
#include "az/format/format.h"
#include "az/fs/enumerate.h"
#include "az/io/archive.h"
#include "az/io/path.h"
#include "az/task.h"
#include "az/tools/benchmark.h"
#include "az/tools/hash.h"
#include "az/tools/info.h"
#include "az/tools/integrity.h"
#include "az/update.h"

namespace az {
namespace {

namespace stdfs = std::filesystem;

/// @brief Whether a cancel has been requested (Cancelling is already a request).
auto cancel_requested(const task::Hooks &hooks) -> bool {
    if (hooks.control == nullptr) {
        return false;
    }
    const auto state = hooks.control->state();
    return state == extract::Control::State::Cancelling || state == extract::Control::State::Cancelled;
}

/// @brief Map an engine error onto the shared exit-code class (SPEC.md table 6-3).
auto exit_for(const Error &error) -> AzExit {
    switch (error.code) {
    case AzErrorCode::CliOptionInvalid:
    case AzErrorCode::JobspecInvalid:
        return AzExit::CommandLine;
    case AzErrorCode::OutOfMemory:
        return AzExit::OutOfMemory;
    case AzErrorCode::CancelledByUser:
        return AzExit::Cancelled;
    default:
        return AzExit::Fatal;
    }
}

/// @brief Resolve `--format`; empty means infer from the archive.
auto job_format(const JobSpec &job, format::Format &out) -> Result<void> {
    out = format::Format::Unknown;
    if (job.format.empty()) {
        return Result<void>::success();
    }
    if (!format::from_slug(job.format, out)) {
        return Result<void>::failure(make_error(AzErrorCode::CliOptionInvalid,
                                                "unknown archive format \"" + job.format + "\"",
                                                "run --help to list the accepted format names"));
    }
    return Result<void>::success();
}

/// @brief Parse "16m" / "1g" / "65536" into bytes.
auto parse_size(std::string_view text, std::size_t &out) -> Result<void> {
    if (text.empty()) {
        out = 0;
        return Result<void>::success();
    }
    std::size_t value = 0;
    std::size_t index = 0;
    while (index < text.size() && std::isdigit(static_cast<unsigned char>(text[index])) != 0) {
        value = value * 10 + static_cast<std::size_t>(text[index] - '0');
        ++index;
    }
    if (index == 0) {
        return Result<void>::failure(
            make_error(AzErrorCode::CliOptionInvalid, "dictionary size must start with a number"));
    }
    std::size_t scale = 1;
    if (index < text.size()) {
        const char suffix = static_cast<char>(std::tolower(static_cast<unsigned char>(text[index])));
        switch (suffix) {
        case 'k':
            scale = 1024;
            break;
        case 'm':
            scale = 1024 * 1024;
            break;
        case 'g':
            scale = 1024 * 1024 * 1024;
            break;
        default:
            return Result<void>::failure(
                make_error(AzErrorCode::CliOptionInvalid, "dictionary size suffix must be k, m or g"));
        }
        if (index + 1 != text.size()) {
            return Result<void>::failure(make_error(AzErrorCode::CliOptionInvalid, "trailing text after dictionary size"));
        }
    }
    out = value * scale;
    return Result<void>::success();
}

/// @brief Build the writer options shared by add/update/sync/delete.
auto create_options(const JobSpec &job, format::CreateOptions &out) -> Result<void> {
    out.level = job.level;
    out.threads = job.threads;
    out.solid = job.solid;
    out.password = job.password.get();
    std::size_t dict = 0;
    if (auto parsed = parse_size(job.dict, dict); !parsed) {
        return parsed;
    }
    out.dict_size = dict;
    return Result<void>::success();
}

/// @brief Deepest directory that contains every input, used as the name base.
auto common_base(const std::vector<std::string> &roots) -> std::string {
    if (roots.empty()) {
        return {};
    }
    stdfs::path base = stdfs::path{roots.front()};
    std::error_code ec;
    if (stdfs::is_directory(base, ec)) {
        base = base.parent_path();
    } else {
        base = base.parent_path();
    }
    base = stdfs::absolute(base, ec);
    if (ec) {
        return {};
    }
    base = base.lexically_normal();
    for (const std::string &root : roots) {
        stdfs::path other{root};
        if (stdfs::is_directory(other, ec)) {
            other = other;
        } else {
            other = other.parent_path();
        }
        other = stdfs::absolute(other, ec).lexically_normal();
        while (!other.empty() && !base.empty()) {
            const std::string base_text = io::to_utf8(base);
            const std::string other_text = io::to_utf8(other);
            if (base_text == other_text) {
                break;
            }
            if (base_text.size() >= other_text.size() && base_text.compare(0, other_text.size(), other_text) == 0) {
                break;  // other is an ancestor of base
            }
            base = base.parent_path();
        }
    }
    return io::to_utf8(base);
}

/// @brief Enumerate filesystem inputs into the update layer's entry records.
auto collect_inputs(const JobSpec &job, std::vector<update::Input> &out) -> Result<void> {
    fs::EnumOptions options;
    options.recursive = job.recursive;
    options.base_dir = common_base(job.inputs);
    options.wildcards.include = job.include_patterns;
    options.wildcards.exclude = job.exclude_patterns;
#ifdef _WIN32
    options.wildcards.ignore_case = true;
#endif
    auto walked = fs::enumerate(job.inputs, options);
    if (!walked) {
        return Result<void>::failure(walked.error());
    }
    out.reserve(walked.value().entries.size());
    for (const auto &entry : walked.value().entries) {
        update::Input input;
        input.name = entry.name;
        input.path = entry.path;
        input.kind = entry.kind;
        input.size = entry.size;
        input.mtime = entry.mtime;
        input.mode_bits = entry.mode;
        input.link_target = entry.link_target;
        out.push_back(std::move(input));
    }
    return Result<void>::success();
}

/// @brief Add/update/sync/delete dispatch.
auto run_update(const JobSpec &job, AzExit &exit_out) -> Result<void> {
    format::Format format = format::Format::Unknown;
    if (auto resolved = job_format(job, format); !resolved) {
        exit_out = exit_for(resolved.error());
        return resolved;
    }
    update::Request request;
    request.archive = job.archive;
    request.format = format;
    if (auto created = create_options(job, request.create); !created) {
        exit_out = exit_for(created.error());
        return created;
    }

    switch (job.action) {
    case AzAction::Add:
        request.mode = update::Mode::Add;
        break;
    case AzAction::Update:
        request.mode = update::Mode::Update;
        break;
    case AzAction::Sync:
        request.mode = update::Mode::Sync;
        break;
    case AzAction::Delete:
        request.mode = update::Mode::Delete;
        request.names = job.inputs;
        break;
    default:
        return Result<void>::failure(make_error(AzErrorCode::EngineNotImplemented, "not an update action"));
    }
    if (job.action != AzAction::Delete) {
        if (auto collected = collect_inputs(job, request.inputs); !collected) {
            exit_out = exit_for(collected.error());
            return collected;
        }
    }
    auto applied = update::apply(request);
    if (!applied) {
        exit_out = exit_for(applied.error());
        return Result<void>::failure(applied.error());
    }
    std::printf("updated %s: added=%zu replaced=%zu kept=%zu removed=%zu bytes=%llu\n", job.archive.c_str(),
                applied.value().added, applied.value().replaced, applied.value().kept, applied.value().removed,
                static_cast<unsigned long long>(applied.value().bytes_written));
    exit_out = AzExit::Ok;
    return Result<void>::success();
}

/// @brief Extract/extract-flat dispatch.
auto run_extract(const JobSpec &job, const task::Hooks &hooks, AzExit &exit_out) -> Result<void> {
    format::Format format = format::Format::Unknown;
    if (auto resolved = job_format(job, format); !resolved) {
        exit_out = exit_for(resolved.error());
        return resolved;
    }
    if (auto supported = format::ensure_extractable(job.format); !supported) {
        exit_out = exit_for(supported.error());
        return supported;
    }
    extract::Request request;
    request.archive = job.archive;
    request.format = format;
    request.control = hooks.control;
    request.events = hooks.events;
    request.task_id = hooks.task_id;
    request.options.password = job.password.get();
    request.options.gate = hooks.gate;
    request.options.out_dir = job.out_dir;
    switch (job.action == AzAction::ExtractFlat ? AzExtractMode::Flat : job.extract_mode) {
    case AzExtractMode::Smart:
        request.options.mode = extract::Mode::Smart;
        break;
    case AzExtractMode::Here:
        request.options.mode = extract::Mode::Here;
        break;
    case AzExtractMode::NamedDir:
        request.options.mode = extract::Mode::NamedDir;
        break;
    case AzExtractMode::Flat:
        request.options.mode = extract::Mode::Flat;
        break;
    }
    switch (job.overwrite) {
    case AzOverwrite::Ask:
        request.options.policy = job.assume_yes ? extract::Policy::Overwrite : extract::Policy::Ask;
        break;
    case AzOverwrite::Skip:
        request.options.policy = extract::Policy::Skip;
        break;
    case AzOverwrite::Overwrite:
        request.options.policy = extract::Policy::Overwrite;
        break;
    case AzOverwrite::KeepOld:
        request.options.policy = extract::Policy::Rename;
        break;
    case AzOverwrite::KeepNewer:
        request.options.policy = extract::Policy::KeepNewer;
        break;
    }
    if (!job.codepage.empty()) {
        unsigned parsed = 0;
        if (!codepage::parse(job.codepage, parsed)) {
            exit_out = AzExit::CommandLine;
            return Result<void>::failure(
                make_error(AzErrorCode::CliOptionInvalid, "unknown code page \"" + job.codepage + "\""));
        }
        request.options.codepage = parsed;
    }
    auto report = extract::run(request);
    if (!report) {
        exit_out = exit_for(report.error());
        return Result<void>::failure(report.error());
    }
    const auto &value = report.value();
    std::printf("extracted %llu entries to %s (skipped=%llu renamed=%llu failed=%llu)\n",
                static_cast<unsigned long long>(value.extracted), value.root.c_str(),
                static_cast<unsigned long long>(value.skipped), static_cast<unsigned long long>(value.renamed),
                static_cast<unsigned long long>(value.failed));
    if (value.cancelled) {
        exit_out = AzExit::Cancelled;
    } else {
        exit_out = value.partial() ? AzExit::Warning : AzExit::Ok;
    }
    return Result<void>::success();
}

/// @brief List dispatch.
auto run_list(const JobSpec &job, AzExit &exit_out) -> Result<void> {
    format::Format format = format::Format::Unknown;
    if (auto resolved = job_format(job, format); !resolved) {
        exit_out = exit_for(resolved.error());
        return resolved;
    }
    auto opened = io::open_archive(job.archive, format, 0, false, job.password.get());
    if (!opened) {
        exit_out = exit_for(opened.error());
        return Result<void>::failure(opened.error());
    }
    auto entries = opened.value().reader->list();
    if (!entries) {
        exit_out = exit_for(entries.error());
        return Result<void>::failure(entries.error());
    }
    for (const auto &entry : entries.value()) {
        std::printf("%s\t%lld\n", entry.path.c_str(), static_cast<long long>(entry.size));
    }
    std::printf("%zu entries in %s\n", entries.value().size(), job.archive.c_str());
    exit_out = AzExit::Ok;
    return Result<void>::success();
}

/// @brief Test dispatch.
auto run_test(const JobSpec &job, const task::Hooks &hooks, AzExit &exit_out) -> Result<void> {
    format::Format format = format::Format::Unknown;
    if (auto resolved = job_format(job, format); !resolved) {
        exit_out = exit_for(resolved.error());
        return resolved;
    }
    tools::TestRequest request;
    request.archive = job.archive;
    request.format = format;
    request.password = job.password.get();
    request.control = hooks.control;
    request.events = hooks.events;
    request.task_id = hooks.task_id;
    auto report = tools::test(request);
    if (!report) {
        exit_out = exit_for(report.error());
        return Result<void>::failure(report.error());
    }
    const auto &value = report.value();
    std::printf("tested %llu entries (%llu checked, %llu unchecksummed, %llu bytes)\n",
                static_cast<unsigned long long>(value.entries), static_cast<unsigned long long>(value.checked),
                static_cast<unsigned long long>(value.unchecksummed), static_cast<unsigned long long>(value.bytes));
    for (const auto &failure : value.failures) {
        std::printf("FAILED\t%llu\t%s\t%s\n", static_cast<unsigned long long>(failure.index), failure.entry.c_str(),
                    failure.message.c_str());
    }
    exit_out = value.cancelled ? AzExit::Cancelled : (value.ok() ? AzExit::Ok : AzExit::Warning);
    return Result<void>::success();
}

/// @brief Info dispatch.
auto run_info(const JobSpec &job, AzExit &exit_out) -> Result<void> {
    format::Format format = format::Format::Unknown;
    if (auto resolved = job_format(job, format); !resolved) {
        exit_out = exit_for(resolved.error());
        return resolved;
    }
    auto info = tools::inspect(job.archive, format);
    if (!info) {
        exit_out = exit_for(info.error());
        return Result<void>::failure(info.error());
    }
    const auto &value = info.value();
    std::printf("format=%s size=%lld entries=%llu files=%llu dirs=%llu links=%llu comment=%s\n",
                format::slug(value.format), static_cast<long long>(value.file_size),
                static_cast<unsigned long long>(value.entries.total()),
                static_cast<unsigned long long>(value.entries.files),
                static_cast<unsigned long long>(value.entries.directories),
                static_cast<unsigned long long>(value.entries.links), value.meta.comment.c_str());
    exit_out = AzExit::Ok;
    return Result<void>::success();
}

/// @brief Checksum dispatch.
auto run_checksum(const JobSpec &job, AzExit &exit_out) -> Result<void> {
    tools::Digest digest = tools::Digest::Sha256;
    if (!tools::digest_parse(job.algorithm, digest)) {
        exit_out = AzExit::CommandLine;
        return Result<void>::failure(
            make_error(AzErrorCode::CliOptionInvalid, "unknown hash algorithm \"" + job.algorithm + "\""));
    }
    auto hash = tools::hash_file(job.archive, digest);
    if (!hash) {
        exit_out = exit_for(hash.error());
        return Result<void>::failure(hash.error());
    }
    std::printf("%s  %s\n", hash.value().c_str(), job.archive.c_str());
    exit_out = AzExit::Ok;
    return Result<void>::success();
}

/// @brief Benchmark dispatch.
auto run_benchmark(const JobSpec &job, const task::Hooks &hooks, AzExit &exit_out) -> Result<void> {
    tools::BenchmarkRequest request;
    request.level = job.level;
    request.threads = job.threads;
    request.control = hooks.control;
    request.events = hooks.events;
    request.task_id = hooks.task_id;
    if (!job.format.empty()) {
        if (job.format == "zip" || job.format == "tar" || job.format == "gzip") {
            request.codec = "deflate";
        } else if (job.format == "7z") {
            request.codec = "lzma2";
        } else if (job.format == "zstd") {
            request.codec = "zstd";
        } else {
            request.codec = job.format;
        }
    }
    auto report = tools::benchmark(request);
    if (!report) {
        exit_out = exit_for(report.error());
        return Result<void>::failure(report.error());
    }
    std::printf("%s\n", tools::to_json(report.value()).c_str());
    exit_out = report.value().ok() ? AzExit::Ok : AzExit::Cancelled;
    return Result<void>::success();
}

}  // namespace

auto task::run(const JobSpec &job, const Hooks &hooks, Report &report) -> Result<void> {
    engine_init();
    report = Report{};
    if (auto checked = job.validate(); !checked) {
        report.exit = exit_for(checked.error());
        report.summary = checked.error().message;
        return checked;
    }
    if (cancel_requested(hooks)) {
        report.exit = AzExit::Cancelled;
        report.summary = "cancelled before start";
        return Result<void>::success();
    }

    Result<void> result = Result<void>::success();
    switch (job.action) {
    case AzAction::Add:
    case AzAction::Update:
    case AzAction::Sync:
    case AzAction::Delete:
        result = run_update(job, report.exit);
        break;
    case AzAction::Extract:
    case AzAction::ExtractFlat:
        result = run_extract(job, hooks, report.exit);
        break;
    case AzAction::List:
        result = run_list(job, report.exit);
        break;
    case AzAction::Test:
        result = run_test(job, hooks, report.exit);
        break;
    case AzAction::Info:
        result = run_info(job, report.exit);
        break;
    case AzAction::Checksum:
        result = run_checksum(job, report.exit);
        break;
    case AzAction::Benchmark:
        result = run_benchmark(job, hooks, report.exit);
        break;
    default:
        report.exit = AzExit::CommandLine;
        result = Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "unknown action"));
        break;
    }
    if (cancel_requested(hooks)) {
        report.exit = AzExit::Cancelled;
    }
    if (!result) {
        report.summary = result.error().message;
    } else {
        report.summary = std::string{"action \""} + JobSpec::action_name(job.action) + "\" finished";
    }
    return result;
}

auto jobspec_run(const JobSpec &job, AzExit &exit_out) -> Result<void> {
    task::Report report;
    auto result = task::run(job, task::Hooks{}, report);
    exit_out = report.exit;
    return result;
}

}  // namespace az
