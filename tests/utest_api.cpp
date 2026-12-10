/// @file tests/utest_api.cpp
/// @brief azapi C ABI tests: handle lifecycle, async execution, events and answers
///        (TASK.md T3.1, ARCHITECTURE.md §3.2).

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "az/az_api.h"
#include "az/format/format.h"
#include "az/jobspec.h"
#include "az/version.h"

namespace {

namespace fs = std::filesystem;

std::atomic<int> g_failures{0};

void expect(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        g_failures.fetch_add(1);
    }
}

auto error_record() -> az_error_info {
    az_error_info detail{};
    detail.struct_size = sizeof(az_error_info);
    return detail;
}

auto work_dir() -> fs::path {
    const fs::path dir = fs::temp_directory_path() / "aurora_azapi_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

void test_version_strings() {
    const char *version = az_version();
    expect(version != nullptr && std::strlen(version) > 0, "az_version returns text");
    expect(std::strstr(version, "zipcore") != nullptr, "version names both layers");
    expect(std::strcmp(az_jobspec_schema(), az::kJobspecSchema) == 0, "schema id matches the engine");
}

void test_validate_rejects_garbage() {
    auto detail = error_record();
    expect(az_job_validate("not json", &detail) == AZ_COMMAND_LINE, "malformed json is a usage error");
    expect(az_job_validate(nullptr, &detail) == AZ_COMMAND_LINE, "null json is a usage error");
}

void test_validate_accepts_engine_json() {
    az::JobSpec job;
    job.archive = "a.7z";
    job.inputs = {"docs"};

    auto detail = error_record();
    expect(az_job_validate(job.to_json().c_str(), &detail) == AZ_OK, "engine-produced json validates");
}

void test_password_attachment() {
    az::JobSpec list;
    list.action = az::AzAction::List;
    list.archive = std::string{AZ_REPO_ROOT} + "/tests/corpus/sevenz_7z_aes_header.7z";

    auto detail = error_record();
    expect(az_job_set_password(nullptr, "x", 1, &detail) == AZ_COMMAND_LINE, "null handle rejects a password");
    az_task task = az_job_from_json(list.to_json().c_str(), &detail);
    expect(task != nullptr, "password fixture job is ready");
    if (task == nullptr) {
        return;
    }
    expect(az_job_set_password(task, nullptr, 1, &detail) == AZ_COMMAND_LINE, "null bytes with length reject");
    const char *wrong = "wrong-password";
    expect(az_job_set_password(task, wrong, std::strlen(wrong), &detail) == AZ_OK, "password attaches before start");
    expect(az_task_start(task, nullptr, nullptr, &detail) == AZ_OK, "task starts with the attached password");
    expect(az_job_set_password(task, wrong, std::strlen(wrong), &detail) == AZ_COMMAND_LINE,
           "a started task rejects a late password");
    expect(az_task_wait(task, 0, &detail) == AZ_FATAL, "a wrong password fails the encrypted header");
    az_task_free(task);

    detail = error_record();
    task = az_job_from_json(list.to_json().c_str(), &detail);
    expect(task != nullptr, "second password job is ready");
    if (task == nullptr) {
        return;
    }
    const char *right = "aurora-7z-aes-test";
    expect(az_job_set_password(task, right, std::strlen(right), &detail) == AZ_OK, "correct password attaches");
    expect(az_task_start(task, nullptr, nullptr, &detail) == AZ_OK, "second task starts");
    expect(az_task_wait(task, 0, &detail) == AZ_OK, "the correct password lists the encrypted header");
    az_task_free(task);
}


void test_handle_lifecycle() {
    az::JobSpec job;
    job.action = az::AzAction::List;
    job.archive = "a.zip";

    auto detail = error_record();
    az_task task = az_job_from_json(job.to_json().c_str(), &detail);
    expect(task != nullptr, "from_json returns a ready handle");
    expect(az_task_status(task) == AZ_PENDING, "ready handle reports pending");
    expect(az_task_id(task) != 0, "handle has a stable id");
    expect(az_task_wait(task, 1, &detail) == AZ_COMMAND_LINE, "wait before start is a usage error");
    expect(az_task_answer(task, AZ_ANSWER_SKIP, nullptr, &detail) == AZ_COMMAND_LINE,
           "answer before start has no gate");
    expect(az_task_answer_ex(task, 0, AZ_ANSWER_SKIP, nullptr, 0, 1, &detail) == AZ_COMMAND_LINE,
           "answer_ex before start has no gate either");
    expect(az_task_cancel(task) == AZ_OK, "cancel on a ready handle is accepted");
    expect(az_task_start(task, nullptr, nullptr, &detail) == AZ_OK, "cancelled ready handle still starts");
    expect(az_task_wait(task, 0, &detail) == AZ_CANCELLED, "cancelled task reports cancelled");
    az_task_free(task);

    detail = error_record();
    expect(az_job_from_json("not json", &detail) == nullptr, "bad json yields no handle");
}

struct EventLog {
    std::atomic<int> started{0};
    std::atomic<int> finished{0};
    std::atomic<int> progress{0};
    std::atomic<int> events{0};
};

void on_event(const az_event_info *event, void *user) {
    auto *log = static_cast<EventLog *>(user);
    expect(event != nullptr && event->struct_size == sizeof(az_event_info), "event carries its size");
    if (event->kind == AZ_EVENT_STARTED) {
        log->started.fetch_add(1);
    }
    if (event->kind == AZ_EVENT_PROGRESS) {
        log->progress.fetch_add(1);
    }
    if (event->kind == AZ_EVENT_FINISHED) {
        log->finished.fetch_add(1);
    }
    log->events.fetch_add(1);
}

void test_execute_add_and_list() {
    const fs::path dir = work_dir();
    const fs::path input = dir / "alpha.txt";
    {
        std::ofstream stream(input, std::ios::binary);
        stream << "alpha";
    }
    const fs::path archive = dir / "a.zip";

    az::JobSpec add;
    add.action = az::AzAction::Add;
    add.archive = archive.string();
    add.inputs = {input.string()};

    EventLog log;
    az_status submission = AZ_FATAL;
    az_task task = az_job_execute(add.to_json().c_str(), on_event, &log, &submission);
    expect(task != nullptr && submission == AZ_OK, "execute accepts a valid add job");
    if (task != nullptr) {
        auto detail = error_record();
        expect(az_task_wait(task, 5000, &detail) == AZ_OK, "add job completes");
        expect(fs::is_regular_file(archive), "add job wrote the archive");
        expect(log.started.load() == 1 && log.finished.load() == 1, "started and finished events arrive");
        az_task_free(task);
    }

    az::JobSpec list;
    list.action = az::AzAction::List;
    list.archive = archive.string();
    EventLog list_log;
    submission = AZ_FATAL;
    task = az_job_execute(list.to_json().c_str(), on_event, &list_log, &submission);
    expect(task != nullptr && submission == AZ_OK, "execute accepts a list job");
    if (task != nullptr) {
        auto detail = error_record();
        expect(az_task_wait(task, 5000, &detail) == AZ_OK, "list job completes");
        expect(list_log.events.load() >= 2, "list job emits lifecycle events");
        az_task_free(task);
    }

    az::JobSpec check;
    check.action = az::AzAction::Test;
    check.archive = archive.string();
    EventLog check_log;
    submission = AZ_FATAL;
    task = az_job_execute(check.to_json().c_str(), on_event, &check_log, &submission);
    expect(task != nullptr && submission == AZ_OK, "execute accepts a test job");
    if (task != nullptr) {
        auto detail = error_record();
        expect(az_task_wait(task, 5000, &detail) == AZ_OK, "test job completes");
        expect(check_log.progress.load() >= 1, "engine progress reaches the C callback");
        expect(check_log.finished.load() == 1, "the terminal event arrives exactly once");
        az_task_free(task);
    }
}

/// @brief A directory input keeps its own name and must finish (T5.4 regression).
///
/// The name base is the input's parent; if the directory itself is used as
/// `other`, `common_base()` walks the base up to an empty path and a single
/// directory add never completes.
void test_execute_add_directory() {
    const fs::path base = work_dir();
    const fs::path dir = base / "tree";
    std::error_code ec;
    fs::create_directories(dir / "nested", ec);
    {
        std::ofstream stream(dir / "one.txt", std::ios::binary);
        stream << "one";
    }
    {
        std::ofstream stream(dir / "nested" / "two.txt", std::ios::binary);
        stream << "two";
    }
    const fs::path archive = base / "dir.zip";

    az::JobSpec add;
    add.action = az::AzAction::Add;
    add.archive = archive.string();
    add.inputs = {dir.string()};
    add.recursive = true;

    EventLog log;
    az_status submission = AZ_FATAL;
    az_task task = az_job_execute(add.to_json().c_str(), on_event, &log, &submission);
    expect(task != nullptr && submission == AZ_OK, "execute accepts a directory add job");
    if (task != nullptr) {
        auto detail = error_record();
        expect(az_task_wait(task, 5000, &detail) == AZ_OK, "directory add job completes");
        expect(fs::is_regular_file(archive), "directory add job wrote the archive");
        expect(log.finished.load() == 1, "directory add reaches its terminal event");
        az_task_free(task);
    }
}

/// @brief Pause/resume is a control-plane request accepted on a ready or running handle.
void test_pause_resume() {
    const fs::path dir = work_dir();
    const fs::path input = dir / "pause.txt";
    {
        std::ofstream stream(input, std::ios::binary);
        stream << "pause";
    }
    const fs::path archive = dir / "pause.zip";

    az::JobSpec job;
    job.action = az::AzAction::Add;
    job.archive = archive.string();
    job.inputs = {input.string()};

    auto detail = error_record();
    az_task task = az_job_from_json(job.to_json().c_str(), &detail);
    expect(task != nullptr, "pause test builds a ready handle");
    if (task != nullptr) {
        expect(az_task_pause(task) == AZ_OK, "pause is accepted before start");
        expect(az_task_resume(task) == AZ_OK, "resume is accepted before start");
        expect(az_task_start(task, nullptr, nullptr, &detail) == AZ_OK, "pause test starts");
        expect(az_task_pause(task) == AZ_OK, "pause is accepted while running");
        expect(az_task_resume(task) == AZ_OK, "resume is accepted while running");
        expect(az_task_wait(task, 5000, &detail) == AZ_OK, "paused then resumed task completes");
        expect(fs::is_regular_file(archive), "paused then resumed task wrote the archive");
        az_task_free(task);
    }
    expect(az_task_pause(nullptr) == AZ_OK, "pause on NULL is a no-op");
    expect(az_task_resume(nullptr) == AZ_OK, "resume on NULL is a no-op");
}

void test_execute_rejects_bad_json() {
    auto detail = error_record();
    az_status submission = AZ_OK;
    expect(az_job_execute("not json", nullptr, nullptr, &submission) == nullptr, "bad json returns no handle");
    expect(submission == AZ_COMMAND_LINE, "submission status reports the usage error");
    expect(az_task_cancel(nullptr) == AZ_OK, "cancel is idempotent");
}

/// @brief One callback collection for `az_archive_list`.
struct EntrySink {
    std::vector<std::string> names;
    std::vector<az_entry_info> records;
};

void on_entry(const az_entry_info *entry, void *user) {
    auto *sink = static_cast<EntrySink *>(user);
    expect(entry != nullptr && entry->struct_size == sizeof(az_entry_info), "entry carries its size");
    if (entry == nullptr) {
        return;
    }
    sink->records.push_back(*entry);  // name 指针只在回调内有效，这里只留数值
    sink->names.emplace_back(entry->name != nullptr ? entry->name : "");
}

/// @brief TASK.md T5.7: the read-only listing ABI the GUI opens archives with.
void test_archive_list() {
    const std::string archive = std::string{AZ_REPO_ROOT} + "/tests/corpus/zip_py_5files.zip";

    EntrySink sink;
    auto detail = error_record();
    expect(az_archive_list(archive.c_str(), nullptr, 0, on_entry, &sink, &detail) == AZ_OK,
           "listing the zip fixture succeeds");
    expect(sink.names.size() == 5, "the five fixture entries are reported");

    auto at = [&sink](const std::string &name) -> const az_entry_info * {
        for (std::size_t i = 0; i < sink.names.size(); ++i) {
            if (sink.names[i] == name) {
                return &sink.records[i];
            }
        }
        return nullptr;
    };
    const az_entry_info *directory = at("sub");
    expect(directory != nullptr && directory->kind == AZ_ENTRY_DIRECTORY, "the directory kind survives");
    const az_entry_info *nested = at("sub/gamma.dat");
    expect(nested != nullptr && nested->kind == AZ_ENTRY_FILE, "a nested entry is a file");
    expect(nested != nullptr && nested->size == 1000, "the uncompressed size is reported");
    expect(nested != nullptr && nested->encrypted == 0, "a plain zip entry is not encrypted");

    detail = error_record();
    EntrySink missing;
    expect(az_archive_list("no-such-archive.zip", nullptr, 0, on_entry, &missing, &detail) != AZ_OK,
           "a missing archive is a failure");
    expect(detail.message != nullptr, "the failure carries a message");
    expect(missing.names.empty(), "no entries are delivered on failure");

    detail = error_record();
    expect(az_archive_list("", nullptr, 0, on_entry, &missing, &detail) == AZ_COMMAND_LINE,
           "an empty path is a usage error");

    az_archive_meta meta{};
    meta.struct_size = sizeof(az_archive_meta);
    detail = error_record();
    expect(az_archive_meta_read(archive.c_str(), nullptr, 0, &meta, &detail) == AZ_OK,
           "container facts are readable");
    expect(meta.format == static_cast<std::int32_t>(az::format::Format::Zip), "the zip format is identified");
    expect(meta.entry_count == 5, "the entry count matches the listing");
    expect(meta.total_size >= 1000 && meta.packed_size >= 0, "byte totals are reported");

    az_archive_meta wrong{};
    wrong.struct_size = sizeof(az_archive_meta) - 1;
    expect(az_archive_meta_read(archive.c_str(), nullptr, 0, &wrong, &detail) == AZ_COMMAND_LINE,
           "a struct_size mismatch is rejected");
}

/// @brief TASK.md T5.7: drag-out materialisation through the ABI.
void test_archive_extract() {
    const std::string archive = std::string{AZ_REPO_ROOT} + "/tests/corpus/zip_py_5files.zip";
    const fs::path out = work_dir() / "abi_extract";

    const char *names[] = {"alpha.txt", "sub"};
    auto detail = error_record();
    expect(az_archive_extract(archive.c_str(), out.string().c_str(), names, 2, nullptr, 0, &detail) == AZ_OK,
           "the selection extraction succeeds");
    expect(fs::exists(out / "alpha.txt"), "the named file lands");
    expect(fs::exists(out / "sub" / "gamma.dat"), "the named directory brings its subtree");
    expect(!fs::exists(out / "beta.txt"), "an unselected entry is not written");

    detail = error_record();
    expect(az_archive_extract(archive.c_str(), "", names, 2, nullptr, 0, &detail) == AZ_COMMAND_LINE,
           "an empty destination is a usage error");
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    test_version_strings();
    test_validate_rejects_garbage();
    test_validate_accepts_engine_json();
    test_password_attachment();
    test_handle_lifecycle();
    test_execute_add_and_list();
    test_execute_add_directory();
    test_pause_resume();
    test_execute_rejects_bad_json();
    test_archive_list();
    test_archive_extract();

    if (g_failures.load() == 0) {
        std::printf("utest_api: all checks passed\n");
    }
    return g_failures.load();
}
