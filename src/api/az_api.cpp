/// @file src/api/az_api.cpp
/// @brief azapi C ABI implementation (codespec/ARCHITECTURE.md §3.2).
///
/// Thin bridge only: decode JobSpec JSON, run the engine, re-encode the result into
/// the C status/error records. All logic lives in az_core (invariant I-2).

#include "az/az_api.h"

#include <string>

#include "az/engine.h"
#include "az/jobspec.h"
#include "az/version.h"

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

}  // namespace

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

az_status az_job_execute(const char *jobspec_json, az_error_info *err_out, az_task *task_out) {
    az::engine_init();  // install product + third-party codecs once (idempotent)
    clear(err_out);
    if (task_out != nullptr) {
        *task_out = nullptr;
    }
    const az_status validated = az_job_validate(jobspec_json, err_out);
    if (validated != AZ_OK) {
        return validated;
    }
    // Round-tripped so execution always runs the same deserialization path as GUI.
    az::JobSpec job = az::jobspec_from_json(jobspec_json).value();

    az::AzExit exit_code = az::AzExit::Ok;
    const auto executed = az::jobspec_run(job, exit_code);
    if (!executed.ok()) {
        fill(err_out, executed.error());
        return static_cast<az_status>(exit_code);
    }
    return AZ_OK;
}

az_status az_task_cancel(az_task /*task*/) {
    // Scheduler cancellation lands in TASK.md T1.11; accepted as a no-op here.
    return AZ_OK;
}

}  // extern "C"
