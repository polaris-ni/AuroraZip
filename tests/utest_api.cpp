/// @file tests/utest_api.cpp
/// @brief azapi C ABI smoke tests: the boundary every front-end uses.

#include <cstdio>
#include <cstring>
#include <string>

#include "az/az_api.h"
#include "az/jobspec.h"
#include "az/version.h"

namespace {

int g_failures = 0;

void expect(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

void test_version_strings() {
    const char *version = az_version();
    expect(version != nullptr && std::strlen(version) > 0, "az_version returns text");
    expect(std::strstr(version, "zipcore") != nullptr, "version names both layers");
    expect(std::strcmp(az_jobspec_schema(), az::kJobspecSchema) == 0, "schema id matches the engine");
}

void test_validate_rejects_garbage() {
    az_error_info detail = {};
    detail.struct_size = sizeof(az_error_info);
    expect(az_job_validate("not json", &detail) == AZ_COMMAND_LINE, "malformed json is a usage error");
    expect(az_job_validate(nullptr, &detail) == AZ_COMMAND_LINE, "null json is a usage error");
}

void test_validate_accepts_engine_json() {
    az::JobSpec job;
    job.archive = "a.7z";
    job.inputs = {"docs"};

    az_error_info detail = {};
    detail.struct_size = sizeof(az_error_info);
    expect(az_job_validate(job.to_json().c_str(), &detail) == AZ_OK, "engine-produced json validates");
}

void test_execute_reports_skeleton_state() {
    az::JobSpec job;
    job.archive = "a.7z";
    job.inputs = {"docs"};

    az_error_info detail = {};
    detail.struct_size = sizeof(az_error_info);
    az_task task = reinterpret_cast<az_task>(1);
    const az_status status = az_job_execute(job.to_json().c_str(), &detail, &task);

    // The pipeline is TASK.md T1 work, so execution must fail loudly rather than
    // silently pretend success; and the handle must be cleared.
    expect(status == AZ_FATAL, "skeleton execution reports a fatal capability gap");
    expect(task == nullptr, "no task handle is handed out");
    expect(detail.slug != nullptr && std::strcmp(detail.slug, "engine-not-implemented") == 0,
           "error slug identifies the gap");

    az_error_info last = {};
    last.struct_size = sizeof(az_error_info);
    expect(az_last_error(&last) == AZ_OK, "last error is retrievable");
}

void test_cancel_is_accepted() { expect(az_task_cancel(nullptr) == AZ_OK, "cancel is idempotent"); }

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    test_version_strings();
    test_validate_rejects_garbage();
    test_validate_accepts_engine_json();
    test_execute_reports_skeleton_state();
    test_cancel_is_accepted();

    if (g_failures == 0) {
        std::printf("utest_api: all checks passed\n");
    }
    return g_failures;
}
