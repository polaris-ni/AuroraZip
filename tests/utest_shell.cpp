/// @file tests/utest_shell.cpp
/// @brief Shell-side contract tests: menu -> JobSpec table and dynamic azapi loading
///        (TASK.md T3.3, codespec/specification/04 §1).

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "az/jobspec.h"
#include "az/shell/api_host.h"
#include "az/shell/host.h"
#include "az/version.h"

namespace {

namespace fs = std::filesystem;

int g_failures = 0;

void expect(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

auto error_record() -> az_error_info {
    az_error_info detail{};
    detail.struct_size = sizeof(az_error_info);
    return detail;
}

void test_build_job() {
    const std::vector<std::string> paths{"a.txt", "dir/b.txt"};
    const auto zip = az::shell::build_job(az::shell::MenuCommand::CompressToZip, paths);
    expect(zip.action == az::AzAction::Add, "zip menu compiles an add action");
    expect(zip.format == "zip", "zip menu names the format");
    expect(zip.inputs == paths, "compress keeps every selected path");
    expect(zip.assume_yes, "context-menu actions never prompt");

    const auto extract = az::shell::build_job(az::shell::MenuCommand::ExtractHere, paths);
    expect(extract.action == az::AzAction::Extract && extract.extract_mode == az::AzExtractMode::Here,
           "extract-here compiles the matching mode");
    expect(extract.archive == paths.front(), "the first path becomes the archive");
    expect(extract.inputs.empty(), "the archive is not repeated as an input");

    const auto test = az::shell::build_job(az::shell::MenuCommand::TestIntegrity, paths);
    expect(test.action == az::AzAction::Test, "test-integrity compiles a test action");
    expect(az::shell::hands_off_to_gui(az::shell::MenuCommand::AddToArchive), "the wizard hands off to the GUI");
    expect(!az::shell::hands_off_to_gui(az::shell::MenuCommand::ExtractHere), "light extracts stay in-process");

    std::vector<std::string> many;
    many.reserve(500);
    for (int i = 0; i < 500; ++i) {
        many.push_back("file-" + std::to_string(i) + ".bin");
    }
    const auto large = az::shell::build_job(az::shell::MenuCommand::CompressTo7z, many);
    expect(large.inputs.size() == 500, "500 selected paths are kept without copying semantics");
}

void test_dynamic_loader(const char *argv0) {
    fs::path module = fs::path{argv0}.parent_path() / az::shell::ApiHost::default_module_name();
    std::string error;
    az::shell::ApiHost host;
    expect(host.load(module.string(), error), "azapi module loads by path");
    if (!host.loaded()) {
        std::fprintf(stderr, "  loader error: %s\n", error.c_str());
        return;
    }

    const char *version = host.version();
    expect(version != nullptr && std::string{version}.find("zipcore") != std::string::npos,
           "version crosses the DLL boundary");
    const char *schema = host.jobspec_schema();
    expect(schema != nullptr && std::string{schema} == az::kJobspecSchema, "schema id crosses the DLL boundary");

    const fs::path dir = fs::temp_directory_path() / "aurora_shell_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path input = dir / "alpha.txt";
    {
        std::ofstream stream(input, std::ios::binary);
        stream << "alpha";
    }
    az::JobSpec add;
    add.action = az::AzAction::Add;
    add.archive = (dir / "a.zip").string();
    add.inputs = {input.string()};
    auto detail = error_record();
    expect(host.validate(add.to_json().c_str(), &detail) == AZ_OK, "valid JobSpec passes through azapi");
    az_task task = host.execute(add.to_json().c_str(), nullptr, nullptr, nullptr);
    expect(task != nullptr, "execute returns a handle through the loader");
    if (task != nullptr) {
        auto task_detail = error_record();
        expect(host.wait(task, 5000, &task_detail) == AZ_OK, "the loaded task reaches a terminal state");
        expect(fs::is_regular_file(add.archive), "the loaded task wrote its archive");
        host.free(task);
    }
    auto detail_bad = error_record();
    expect(host.validate("{}", &detail_bad) == AZ_COMMAND_LINE, "invalid JobSpec is rejected through azapi");
    expect(host.last_error(&detail_bad) == AZ_OK, "last_error is readable after a rejection");
    az_status submission = AZ_OK;
    expect(host.execute("{}", nullptr, nullptr, &submission) == nullptr, "invalid execute returns no handle");
    expect(submission == AZ_COMMAND_LINE, "invalid execute reports a usage status");

    az::JobSpec locked;
    locked.action = az::AzAction::List;
    locked.archive = std::string{AZ_REPO_ROOT} + "/tests/corpus/sevenz_7z_aes_header.7z";
    az_task secret_task = host.from_json(locked.to_json().c_str(), &detail);
    expect(secret_task != nullptr, "the password fixture loads through the dynamic table");
    if (secret_task != nullptr) {
        auto secret_detail = error_record();
        const char *wrong = "wrong-password";
        expect(host.set_password(secret_task, wrong, std::strlen(wrong), &secret_detail) == AZ_OK,
               "set_password crosses the DLL boundary");
        expect(host.start(secret_task, nullptr, nullptr, &secret_detail) == AZ_OK, "the locked task starts");
        expect(host.wait(secret_task, 5000, &secret_detail) == AZ_FATAL,
               "the wrong password reaches the fatal exit through the loader");
        host.free(secret_task);
    }

    host.unload();
    expect(!host.loaded() && host.version() == nullptr, "unload releases the module");
    error.clear();
    expect(host.load(module.string(), error), "the module can be loaded again after unload");
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main(int argc, char **argv) -> int {
    test_build_job();
    test_dynamic_loader(argc > 0 ? argv[0] : "utest_shell.exe");

    if (g_failures == 0) {
        std::printf("utest_shell: all checks passed\n");
    }
    return g_failures;
}
