/// @file tests/utest_exit.cpp
/// @brief Exit-code map tests (TASK.md T4.3, FR-CLI-03, SPEC.md table 6-3).

#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "az/error.h"
#include "az/exit_map.h"
#include "az/extract.h"
#include "az/jobspec.h"
#include "az/task.h"

namespace {

int g_failures = 0;

void expect(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

struct Entry {
    az::AzErrorCode code;
    az::AzExit expected;
};

const std::vector<Entry> kTable = {
    {az::AzErrorCode::Unknown, az::AzExit::Fatal},
    {az::AzErrorCode::CliOptionInvalid, az::AzExit::CommandLine},
    {az::AzErrorCode::CliOptionConflict, az::AzExit::CommandLine},
    {az::AzErrorCode::CliActionRequired, az::AzExit::CommandLine},
    {az::AzErrorCode::JobspecInvalid, az::AzExit::CommandLine},
    {az::AzErrorCode::FormatUnsupported, az::AzExit::Fatal},
    {az::AzErrorCode::FormatCorrupt, az::AzExit::Fatal},
    {az::AzErrorCode::FormatCorruptPartial, az::AzExit::Warning},
    {az::AzErrorCode::PathEscapeDetected, az::AzExit::Fatal},
    {az::AzErrorCode::CryptoWrongPassword, az::AzExit::Fatal},
    {az::AzErrorCode::CryptoHeadEncrypted, az::AzExit::Fatal},
    {az::AzErrorCode::CryptoWeak, az::AzExit::Warning},
    {az::AzErrorCode::IoVolumeMissing, az::AzExit::Fatal},
    {az::AzErrorCode::IoDiskFull, az::AzExit::Fatal},
    {az::AzErrorCode::IoPathTooLong, az::AzExit::Fatal},
    {az::AzErrorCode::IoCloudPlaceholder, az::AzExit::Fatal},
    {az::AzErrorCode::EngineNotImplemented, az::AzExit::Fatal},
    {az::AzErrorCode::OutOfMemory, az::AzExit::OutOfMemory},
    {az::AzErrorCode::CancelledByUser, az::AzExit::Cancelled},
    {az::AzErrorCode::RiskyEntry, az::AzExit::Warning},
};

void test_every_code_is_classified() {
    expect(kTable.size() == 20, "the table covers every AzErrorCode");
    for (const auto &entry : kTable) {
        expect(az::exit_for(entry.code) == entry.expected, "every error code maps to its declared exit class");
    }
    const int first = static_cast<int>(az::AzErrorCode::Unknown);
    const int last = static_cast<int>(az::AzErrorCode::RiskyEntry);
    for (int code = first; code <= last; ++code) {
        bool seen = false;
        for (const auto &entry : kTable) {
            if (static_cast<int>(entry.code) == code) {
                seen = true;
            }
        }
        expect(seen, "no AzErrorCode is missing from the map");
    }
}

void test_labels() {
    expect(az::exit_name(az::AzExit::Ok) == "ok", "0 is ok");
    expect(az::exit_name(az::AzExit::Warning) == "warning", "1 is warning");
    expect(az::exit_name(az::AzExit::Fatal) == "fatal", "2 is fatal");
    expect(az::exit_name(az::AzExit::CommandLine) == "command-line", "7 is command-line");
    expect(az::exit_name(az::AzExit::OutOfMemory) == "out-of-memory", "8 is out-of-memory");
    expect(az::exit_name(az::AzExit::Cancelled) == "cancelled", "255 is cancelled");
    expect(static_cast<int>(az::AzExit::CommandLine) == 7, "the command-line class is 7");
    expect(static_cast<int>(az::AzExit::OutOfMemory) == 8, "the OOM class is 8");
    expect(static_cast<int>(az::AzExit::Cancelled) == 255, "the cancel class is 255");
}

void test_cancelled_task_returns_255() {
    az::extract::Control control;
    control.cancel();
    az::task::Hooks hooks;
    hooks.control = &control;
    az::JobSpec job;
    job.action = az::AzAction::List;
    job.archive = "missing-for-cancel.zip";
    az::task::Report report;
    auto ran = az::task::run(job, hooks, report);
    expect(static_cast<bool>(ran), "a pre-cancelled task is not an error");
    expect(report.exit == az::AzExit::Cancelled, "pre-cancelled task reports 255");
}

void test_fatal_io_returns_2() {
    az::JobSpec job;
    job.action = az::AzAction::List;
    job.archive = "definitely-missing-archive.zip";
    az::task::Report report;
    auto ran = az::task::run(job, az::task::Hooks{}, report);
    expect(!ran, "a missing archive fails");
    expect(report.exit == az::AzExit::Fatal, "a missing archive reports 2");
}

void test_command_line_errors_return_7() {
    for (const auto code : {az::AzErrorCode::CliOptionInvalid, az::AzErrorCode::CliOptionConflict,
                            az::AzErrorCode::CliActionRequired, az::AzErrorCode::JobspecInvalid}) {
        expect(az::exit_for(code) == az::AzExit::CommandLine, "CLI/JobSpec errors report 7");
    }
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    test_every_code_is_classified();
    test_labels();
    test_cancelled_task_returns_255();
    test_fatal_io_returns_2();
    test_command_line_errors_return_7();

    if (g_failures == 0) {
        std::printf("utest_exit: all checks passed\n");
    }
    return g_failures;
}
