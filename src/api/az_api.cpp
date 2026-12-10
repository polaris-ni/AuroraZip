/// @file src/api/az_api.cpp
/// @brief azapi C ABI implementation (codespec/ARCHITECTURE.md §3.2, TASK.md T3.1).
///
/// Thin bridge only: decode JobSpec JSON, own the task handle, start one worker, translate
/// engine events into the C records and route answers back into the task's Gate. All
/// engine logic lives in az_core (invariant I-2).

#include "az/az_api.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "az/crypto/password.h"
#include "az/engine.h"
#include "az/events.h"
#include "az/exit_map.h"
#include "az/extract.h"
#include "az/format/archive.h"
#include "az/interact.h"
#include "az/io/archive.h"
#include "az/jobspec.h"
#include "az/task.h"
#include "az/version.h"

static_assert(static_cast<int>(AZ_OK) == static_cast<int>(az::AzExit::Ok), "ABI status must mirror AzExit");
static_assert(static_cast<int>(AZ_WARNING) == static_cast<int>(az::AzExit::Warning), "ABI status must mirror AzExit");
static_assert(static_cast<int>(AZ_FATAL) == static_cast<int>(az::AzExit::Fatal), "ABI status must mirror AzExit");
static_assert(static_cast<int>(AZ_COMMAND_LINE) == static_cast<int>(az::AzExit::CommandLine),
              "ABI status must mirror AzExit");
static_assert(static_cast<int>(AZ_OUT_OF_MEMORY) == static_cast<int>(az::AzExit::OutOfMemory),
              "ABI status must mirror AzExit");
static_assert(static_cast<int>(AZ_CANCELLED) == static_cast<int>(az::AzExit::Cancelled),
              "ABI status must mirror AzExit");

namespace {

/// @brief Per-thread stash so the returned C string pointers outlive the call.
struct ErrorSlot {
    std::string message;
    std::string suggestion;
    std::string slug;
};

thread_local ErrorSlot g_last_error;

/// @brief Fill a caller-provided error record from a structured Error.
void fill(az_error_info *out, const az::Error &err) {
    if (out == nullptr) {
        return;
    }
    g_last_error.message = err.message;
    g_last_error.suggestion = err.suggestion;
    g_last_error.slug = az::to_slug(err.code);
    if (out->struct_size >= sizeof(az_error_info)) {
        out->code = static_cast<int32_t>(err.code);
        out->slug = g_last_error.slug.c_str();
        out->message = g_last_error.message.c_str();
        out->suggestion = g_last_error.suggestion.c_str();
    }
}

/// @brief Clear an error record.
void clear(az_error_info *out) {
    if (out == nullptr) {
        return;
    }
    out->code = 0;
    out->slug = "";
    out->message = "";
    out->suggestion = "";
}

/// @brief Translate the engine's exit class into the C status value.
auto to_status(az::AzExit value) -> az_status {
    switch (value) {
    case az::AzExit::Ok:
        return AZ_OK;
    case az::AzExit::Warning:
        return AZ_WARNING;
    case az::AzExit::Fatal:
        return AZ_FATAL;
    case az::AzExit::CommandLine:
        return AZ_COMMAND_LINE;
    case az::AzExit::OutOfMemory:
        return AZ_OUT_OF_MEMORY;
    case az::AzExit::Cancelled:
        return AZ_CANCELLED;
    }
    return AZ_FATAL;
}

/// @brief Translate an engine event into its C record kind.
auto to_c_kind(az::AzEventKind kind) -> int32_t {
    switch (kind) {
    case az::AzEventKind::Started:
        return AZ_EVENT_STARTED;
    case az::AzEventKind::Progress:
        return AZ_EVENT_PROGRESS;
    case az::AzEventKind::ItemDone:
        return AZ_EVENT_ITEM_DONE;
    case az::AzEventKind::Warning:
        return AZ_EVENT_WARNING;
    case az::AzEventKind::Error:
        return AZ_EVENT_ERROR;
    case az::AzEventKind::NeedsPassword:
        return AZ_EVENT_NEEDS_PASSWORD;
    case az::AzEventKind::NeedsOverwrite:
        return AZ_EVENT_NEEDS_OVERWRITE;
    case az::AzEventKind::NeedsCodepage:
        return AZ_EVENT_NEEDS_CODEPAGE;
    case az::AzEventKind::Finished:
        return AZ_EVENT_FINISHED;
    case az::AzEventKind::Cancelled:
        return AZ_EVENT_CANCELLED;
    }
    return AZ_EVENT_ERROR;
}

}  // namespace

/// @brief One task handle: compiled job, worker, prompt gate and terminal state.
struct az_task_s {
    explicit az_task_s(az::JobSpec value) : job(std::move(value)), id(next_id()) {}

    az::JobSpec job;
    std::uint64_t id = 0;

    mutable std::mutex mutex;
    std::condition_variable finished_cv;
    az::extract::Control control;
    std::unique_ptr<az::EventStream> events;
    std::unique_ptr<az::interact::Gate> gate;
    az::EventStream::Subscription subscription;
    std::thread worker;

    az_event_cb callback = nullptr;
    void *user = nullptr;
    bool started = false;
    bool done = false;
    az_status final_status = AZ_PENDING;
    az::Error error;
    bool has_error = false;

    static auto next_id() -> std::uint64_t {
        static std::atomic<std::uint64_t> counter{1};
        return counter.fetch_add(1, std::memory_order_relaxed);
    }

    /// @brief Publish one event as the C record; callback runs on the worker thread.
    void emit(const az::AzEvent &event) {
        az_event_cb cb = nullptr;
        void *context = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex);
            cb = callback;
            context = user;
        }
        if (cb == nullptr) {
            return;
        }
        az_event_info info{};
        info.struct_size = sizeof(az_event_info);
        info.kind = to_c_kind(event.kind);
        info.code = static_cast<int32_t>(event.code);
        info.task_id = event.task_id;
        info.prompt = event.prompt;
        info.done = event.done;
        info.total = event.total;
        info.item = event.item.c_str();
        info.message = event.message.c_str();
        info.target = event.target.c_str();
        info.entry_mtime = event.entry_mtime;
        info.existing_mtime = event.existing_mtime;
        cb(&info, context);
    }

    /// @brief Record the terminal state and wake waiters.
    void finish(az_status status, az::Error failure, bool has_failure, az::AzEventKind event_kind) {
        az::AzEvent event;
        event.kind = event_kind;
        event.task_id = id;
        emit(event);
        {
            std::lock_guard<std::mutex> lock(mutex);
            final_status = status;
            error = std::move(failure);
            has_error = has_failure;
            done = true;
        }
        finished_cv.notify_all();
    }

    /// @brief Worker entry: run the job with this task's control/gate/stream.
    void work() {
        az::AzEvent started;
        started.kind = az::AzEventKind::Started;
        started.task_id = id;
        emit(started);

        az::task::Hooks hooks;
        hooks.control = &control;
        hooks.gate = gate.get();
        hooks.events = events.get();
        hooks.task_id = id;

        az::task::Report report;
        auto result = az::task::run(job, hooks, report);
        // A cancel that arrives after the engine already finished must not relabel
        // completed work (the archive is swapped): result failure is the only signal
        // that the checkpoint actually stopped the pipeline.
        if (!result) {
            const auto state = control.state();
            if (state == az::extract::Control::State::Cancelling ||
                state == az::extract::Control::State::Cancelled) {
                finish(AZ_CANCELLED, az::Error{}, false, az::AzEventKind::Cancelled);
                return;
            }
            finish(to_status(report.exit), result.error(), true, az::AzEventKind::Finished);
            return;
        }
        finish(to_status(report.exit), az::Error{}, false, az::AzEventKind::Finished);
    }
};

extern "C" {

const char *az_version(void) {
    static thread_local std::string cached;
    cached = std::string{"zipcore "} + az::version_string() + " / azapi " + az::version_string();
    return cached.c_str();
}

const char *az_jobspec_schema(void) {
    return az::kJobspecSchema;
}

az_status az_job_validate(const char *jobspec_json, az_error_info *err_out) {
    clear(err_out);
    if (jobspec_json == nullptr) {
        az::Error err = az::make_error(az::AzErrorCode::JobspecInvalid, "null jobspec json");
        fill(err_out, err);
        return AZ_COMMAND_LINE;
    }
    auto parsed = az::jobspec_from_json(jobspec_json);
    if (!parsed.ok()) {
        fill(err_out, parsed.error());
        return AZ_COMMAND_LINE;
    }
    auto checked = parsed.value().validate();
    if (!checked.ok()) {
        fill(err_out, checked.error());
        return AZ_COMMAND_LINE;
    }
    return AZ_OK;
}

az_task az_job_from_json(const char *jobspec_json, az_error_info *err_out) {
    clear(err_out);
    if (az_job_validate(jobspec_json, err_out) != AZ_OK) {
        return nullptr;
    }
    try {
        return new az_task_s(az::jobspec_from_json(jobspec_json).value());
    } catch (const std::bad_alloc &) {
        fill(err_out, az::make_error(az::AzErrorCode::OutOfMemory, "cannot allocate a task handle"));
        return nullptr;
    }
}

az_status az_job_set_password(az_task task, const char *utf8, size_t length, az_error_info *err_out) {
    clear(err_out);
    if (task == nullptr || (utf8 == nullptr && length != 0)) {
        fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "cannot attach a password to this task"));
        return AZ_COMMAND_LINE;
    }
    std::lock_guard<std::mutex> lock(task->mutex);
    if (task->started) {
        fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid,
                                     "a task password must be attached before start"));
        return AZ_COMMAND_LINE;
    }
    try {
        const std::string_view bytes = (utf8 != nullptr) ? std::string_view{utf8, length} : std::string_view{};
        task->job.password = std::make_shared<az::SecureBuffer>(bytes);
    } catch (const std::bad_alloc &) {
        fill(err_out, az::make_error(az::AzErrorCode::OutOfMemory, "cannot allocate a password buffer"));
        return AZ_OUT_OF_MEMORY;
    }
    return AZ_OK;
}

az_status az_task_start(az_task task, az_event_cb cb, void *user, az_error_info *err_out) {
    clear(err_out);
    if (task == nullptr) {
        fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "null task handle"));
        return AZ_COMMAND_LINE;
    }
    std::unique_ptr<az::EventStream> events;
    std::unique_ptr<az::interact::Gate> gate;
    az::EventStream::Subscription subscription;
    try {
        events = std::make_unique<az::EventStream>();
        // A host with no callback cannot answer a prompt; give it a finite fallback so
        // headless runs never hang. A callback host (GUI) waits for the user.
        const std::chrono::milliseconds timeout =
            (cb == nullptr) ? std::chrono::milliseconds{3000} : std::chrono::milliseconds{0};
        gate = std::make_unique<az::interact::Gate>(events.get(), task->id, timeout);
        // Bridge the engine's EventStream to the C callback. Terminal kinds are
        // reserved for Task::finish(), which owns the final status and error.
        subscription = events->subscribe([task](const az::AzEvent &event) {
            if (event.kind == az::AzEventKind::Finished || event.kind == az::AzEventKind::Cancelled) {
                return;
            }
            task->emit(event);
        });
    } catch (const std::bad_alloc &) {
        fill(err_out, az::make_error(az::AzErrorCode::OutOfMemory, "cannot allocate task services"));
        return AZ_OUT_OF_MEMORY;
    }
    {
        std::lock_guard<std::mutex> lock(task->mutex);
        if (task->started) {
            fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "task already started"));
            return AZ_COMMAND_LINE;
        }
        task->events = std::move(events);
        task->gate = std::move(gate);
        task->subscription = std::move(subscription);
        task->callback = cb;
        task->user = user;
        task->started = true;
    }
    try {
        task->worker = std::thread([task] { task->work(); });
    } catch (const std::exception &error) {
        fill(err_out, az::make_error(az::AzErrorCode::Unknown, "cannot start the task worker"));
        task->finish(AZ_FATAL, az::make_error(az::AzErrorCode::Unknown, error.what()), true,
                     az::AzEventKind::Finished);
        return AZ_FATAL;
    }
    return AZ_OK;
}

az_task az_job_execute(const char *jobspec_json, az_event_cb cb, void *user, az_status *status_out) {
    if (status_out != nullptr) {
        *status_out = AZ_OK;
    }
    az_error_info detail{};
    detail.struct_size = sizeof(az_error_info);
    az_task task = az_job_from_json(jobspec_json, &detail);
    if (task == nullptr) {
        if (status_out != nullptr) {
            *status_out = AZ_COMMAND_LINE;
        }
        return nullptr;
    }
    const az_status started = az_task_start(task, cb, user, &detail);
    if (started != AZ_OK) {
        if (status_out != nullptr) {
            *status_out = started;
        }
        delete task;
        return nullptr;
    }
    return task;
}

az_status az_task_wait(az_task task, uint32_t timeout_ms, az_error_info *err_out) {
    clear(err_out);
    if (task == nullptr) {
        fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "null task handle"));
        return AZ_COMMAND_LINE;
    }
    std::unique_lock<std::mutex> lock(task->mutex);
    if (!task->started) {
        fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "task has not been started"));
        return AZ_COMMAND_LINE;
    }
    bool finished = true;
    if (timeout_ms == 0) {
        task->finished_cv.wait(lock, [task] { return task->done; });
    } else {
        finished = task->finished_cv.wait_for(lock, std::chrono::milliseconds{timeout_ms},
                                              [task] { return task->done; });
    }
    if (!finished) {
        fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "task is still running"));
        return AZ_TIMEOUT;
    }
    if (task->has_error) {
        fill(err_out, task->error);
    }
    return task->final_status;
}

az_status az_task_status(az_task task) {
    if (task == nullptr) {
        return AZ_COMMAND_LINE;
    }
    std::lock_guard<std::mutex> lock(task->mutex);
    return task->done ? task->final_status : AZ_PENDING;
}

uint64_t az_task_id(az_task task) {
    return task == nullptr ? 0 : task->id;
}

az_status az_task_cancel(az_task task) {
    if (task == nullptr) {
        return AZ_OK;
    }
    task->control.cancel();
    if (task->gate != nullptr) {
        task->gate->cancel();
    }
    return AZ_OK;
}

az_status az_task_pause(az_task task) {
    if (task == nullptr) {
        return AZ_OK;
    }
    task->control.pause();
    return AZ_OK;
}

az_status az_task_resume(az_task task) {
    if (task == nullptr) {
        return AZ_OK;
    }
    task->control.resume();
    return AZ_OK;
}

az_status az_task_answer(az_task task, int32_t kind, const char *payload, az_error_info *err_out) {
    const size_t length = payload != nullptr ? std::strlen(payload) : 0;
    return az_task_answer_ex(task, 0, kind, payload, length, 0, err_out);
}

az_status az_task_answer_ex(az_task task, uint64_t prompt, int32_t kind, const char *payload,
                            size_t payload_length, int32_t apply_to_all, az_error_info *err_out) {
    clear(err_out);
    if (task == nullptr) {
        fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "null task handle"));
        return AZ_COMMAND_LINE;
    }
    az::interact::Gate *gate = nullptr;
    {
        std::lock_guard<std::mutex> lock(task->mutex);
        gate = task->gate.get();
    }
    if (gate == nullptr) {
        fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "task has no prompt gate"));
        return AZ_COMMAND_LINE;
    }
    az::interact::Answer answer;
    switch (kind) {
    case AZ_ANSWER_PASSWORD:
        if (payload == nullptr && payload_length != 0) {
            fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "password answer needs a payload"));
            return AZ_COMMAND_LINE;
        }
        answer.kind = az::interact::AnswerKind::Password;
        answer.secret = std::make_shared<az::SecureBuffer>(
            std::string_view(payload != nullptr ? payload : "", payload_length));
        break;
    case AZ_ANSWER_SKIP:
        answer.kind = az::interact::AnswerKind::Skip;
        break;
    case AZ_ANSWER_OVERWRITE:
        answer.kind = az::interact::AnswerKind::Overwrite;
        break;
    case AZ_ANSWER_RENAME:
        answer.kind = az::interact::AnswerKind::Rename;
        break;
    case AZ_ANSWER_KEEP_NEWER:
        answer.kind = az::interact::AnswerKind::KeepNewer;
        break;
    case AZ_ANSWER_CODEPAGE:
        if (payload == nullptr) {
            fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "codepage answer needs a payload"));
            return AZ_COMMAND_LINE;
        }
        answer.kind = az::interact::AnswerKind::Codepage;
        answer.payload = std::string(payload, payload_length);
        break;
    default:
        fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "unknown answer kind"));
        return AZ_COMMAND_LINE;
    }
    answer.apply_to_all = apply_to_all != 0;
    auto replied = prompt != 0 ? gate->answer(prompt, answer) : gate->answer(answer);
    if (!replied) {
        fill(err_out, replied.error());
        return AZ_COMMAND_LINE;
    }
    return AZ_OK;
}

void az_task_free(az_task task) {
    if (task == nullptr) {
        return;
    }
    task->control.cancel();
    if (task->gate != nullptr) {
        task->gate->cancel();
    }
    if (task->worker.joinable()) {
        task->worker.join();
    }
    delete task;
}

az_status az_archive_list(const char *archive_utf8, const char *password_utf8, size_t password_length,
                          az_entry_cb cb, void *user, az_error_info *err_out) {
    clear(err_out);
    if (archive_utf8 == nullptr || *archive_utf8 == '\0') {
        fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "archive path is required"));
        return AZ_COMMAND_LINE;
    }
    std::shared_ptr<az::SecureBuffer> secret;
    if (password_utf8 != nullptr && password_length != 0) {
        secret = std::make_shared<az::SecureBuffer>(std::string_view(password_utf8, password_length));
    }
    az::engine_init();
    auto opened = az::io::open_archive(archive_utf8, az::format::Format::Unknown, 0, false, secret.get());
    if (!opened) {
        fill(err_out, opened.error());
        return to_status(az::exit_for(opened.error().code));
    }
    auto listed = opened.value().reader->list();
    if (!listed) {
        fill(err_out, listed.error());
        return to_status(az::exit_for(listed.error().code));
    }
    if (cb != nullptr) {
        for (const auto &entry : listed.value()) {
            az_entry_info record{};
            record.struct_size = sizeof(az_entry_info);
            record.name = entry.path.c_str();
            record.size = entry.size > 0 ? static_cast<uint64_t>(entry.size) : 0;
            record.packed = entry.packed_size > 0 ? static_cast<uint64_t>(entry.packed_size) : 0;
            record.modified = static_cast<int64_t>(entry.mtime);
            switch (entry.kind) {
            case az::format::EntryKind::Directory:
                record.kind = AZ_ENTRY_DIRECTORY;
                break;
            case az::format::EntryKind::Symlink:
                record.kind = AZ_ENTRY_SYMLINK;
                break;
            case az::format::EntryKind::Other:
                record.kind = AZ_ENTRY_OTHER;
                break;
            case az::format::EntryKind::File:
            default:
                record.kind = AZ_ENTRY_FILE;
                break;
            }
            record.encrypted = entry.encrypted ? 1 : 0;
            cb(&record, user);
        }
    }
    return AZ_OK;
}

az_status az_archive_meta_read(const char *archive_utf8, const char *password_utf8, size_t password_length,
                               az_archive_meta *meta_out, az_error_info *err_out) {
    clear(err_out);
    if (archive_utf8 == nullptr || *archive_utf8 == '\0') {
        fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "archive path is required"));
        return AZ_COMMAND_LINE;
    }
    if (meta_out == nullptr || meta_out->struct_size != sizeof(az_archive_meta)) {
        fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "struct_size does not match az_archive_meta"));
        return AZ_COMMAND_LINE;
    }
    std::shared_ptr<az::SecureBuffer> secret;
    if (password_utf8 != nullptr && password_length != 0) {
        secret = std::make_shared<az::SecureBuffer>(std::string_view(password_utf8, password_length));
    }
    az::engine_init();
    auto opened = az::io::open_archive(archive_utf8, az::format::Format::Unknown, 0, false, secret.get());
    if (!opened) {
        fill(err_out, opened.error());
        return to_status(az::exit_for(opened.error().code));
    }
    auto meta = opened.value().reader->meta();
    if (!meta) {
        fill(err_out, meta.error());
        return to_status(az::exit_for(meta.error().code));
    }
    *meta_out = az_archive_meta{};
    meta_out->struct_size = sizeof(az_archive_meta);
    meta_out->format = static_cast<int32_t>(meta.value().format);
    meta_out->total_size = meta.value().total_size;
    meta_out->packed_size = meta.value().packed_size;
    meta_out->entry_count = meta.value().entry_count;
    meta_out->solid = meta.value().solid ? 1 : 0;
    meta_out->encrypted_names = meta.value().encrypted_names ? 1 : 0;
    meta_out->volumes = meta.value().volumes ? 1 : 0;
    meta_out->truncated = meta.value().truncated ? 1 : 0;
    meta_out->index_rebuilt = meta.value().index_rebuilt ? 1 : 0;
    std::snprintf(meta_out->comment, sizeof(meta_out->comment), "%s", meta.value().comment.c_str());
    return AZ_OK;
}

az_status az_archive_extract(const char *archive_utf8, const char *out_dir_utf8, const char *const *entries,
                             size_t entry_count, const char *password_utf8, size_t password_length,
                             az_error_info *err_out) {
    clear(err_out);
    if (archive_utf8 == nullptr || *archive_utf8 == '\0') {
        fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "archive path is required"));
        return AZ_COMMAND_LINE;
    }
    if (out_dir_utf8 == nullptr || *out_dir_utf8 == '\0') {
        fill(err_out, az::make_error(az::AzErrorCode::CliOptionInvalid, "destination directory is required"));
        return AZ_COMMAND_LINE;
    }
    std::shared_ptr<az::SecureBuffer> secret;
    if (password_utf8 != nullptr && password_length != 0) {
        secret = std::make_shared<az::SecureBuffer>(std::string_view(password_utf8, password_length));
    }
    az::engine_init();
    az::extract::Request request;
    request.archive = archive_utf8;
    request.options.mode = az::extract::Mode::Here;
    request.options.policy = az::extract::Policy::Overwrite;
    request.options.out_dir = out_dir_utf8;
    request.options.password = secret.get();
    request.options.selection.reserve(entry_count);
    for (size_t i = 0; i < entry_count && entries != nullptr; ++i) {
        if (entries[i] != nullptr && *entries[i] != '\0') {
            request.options.selection.emplace_back(entries[i]);
        }
    }
    auto extracted = az::extract::run(request);
    if (!extracted) {
        fill(err_out, extracted.error());
        return to_status(az::exit_for(extracted.error().code));
    }
    if (extracted.value().cancelled) {
        return AZ_CANCELLED;
    }
    if (extracted.value().partial()) {
        fill(err_out, az::make_error(az::AzErrorCode::FormatCorruptPartial, "some entries could not be extracted"));
        return AZ_WARNING;
    }
    return AZ_OK;
}

az_status az_last_error(az_error_info *err_out) {
    if (err_out == nullptr) {
        return AZ_FATAL;
    }
    if (g_last_error.message.empty()) {
        return AZ_FATAL;
    }
    err_out->slug = g_last_error.slug.c_str();
    err_out->message = g_last_error.message.c_str();
    err_out->suggestion = g_last_error.suggestion.c_str();
    return AZ_OK;
}

}  // extern "C"
