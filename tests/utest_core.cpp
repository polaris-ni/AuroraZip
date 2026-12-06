/// @file tests/utest_core.cpp
/// @brief Engine unit tests for the skeleton stage.
///
/// No test framework is linked yet (TASK.md T0.3 wires the real runner), so this
/// file uses a self-checking main() that returns non-zero on the first failure.

#include <cstdio>
#include <string>

#include "az/error.h"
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

void test_slug_table() {
    expect(std::string{az::to_slug(az::AzErrorCode::PathEscapeDetected)} == "path-escape-detected", "escape slug");
    expect(std::string{az::to_slug(az::AzErrorCode::CryptoWrongPassword)} == "crypto-wrong-password", "password slug");
    expect(std::string{az::to_slug(az::AzErrorCode::EngineNotImplemented)} == "engine-not-implemented",
           "not-implemented slug");
}

void test_action_names() {
    az::AzAction parsed = az::AzAction::Add;
    expect(std::string{az::JobSpec::action_name(az::JobSpec{}.action)} == "add", "default action is add");
    expect(az::JobSpec::action_from_name("extract-flat", parsed) && parsed == az::AzAction::ExtractFlat,
           "extract-flat round-trip");
    expect(!az::JobSpec::action_from_name("nope", parsed), "unknown action rejected");
}

void test_json_round_trip() {
    az::JobSpec job;
    job.action = az::AzAction::Update;
    job.archive = "out/archive.7z";
    job.inputs = {"docs", "src\\**"};
    job.level = 7;
    job.threads = 12;
    job.solid = true;
    job.overwrite = az::AzOverwrite::KeepNewer;
    job.extract_mode = az::AzExtractMode::NamedDir;
    job.include_patterns = {"*.md"};

    const std::string text = job.to_json();
    auto back = az::jobspec_from_json(text);
    expect(static_cast<bool>(back), "round-trip parses");
    if (!back.ok()) {
        std::fprintf(stderr, "  error: %s\n", back.error().message.c_str());
        return;
    }
    const az::JobSpec &got = back.value();
    expect(got.action == az::AzAction::Update, "action preserved");
    expect(got.archive == "out/archive.7z", "archive preserved");
    expect(got.inputs.size() == 2 && got.inputs[1] == "src\\**", "inputs preserved (backslash escaped)");
    expect(got.level == 7 && got.threads == 12, "ints preserved");
    expect(got.solid, "bool preserved");
    expect(got.overwrite == az::AzOverwrite::KeepNewer, "overwrite preserved");
    expect(got.extract_mode == az::AzExtractMode::NamedDir, "extract mode preserved");
    expect(got.include_patterns.size() == 1 && got.include_patterns[0] == "*.md", "arrays preserved");
}

void test_validation() {
    az::JobSpec job;
    job.archive = "a.7z";
    job.inputs = {"docs"};
    expect(static_cast<bool>(job.validate()), "a valid add job passes");

    job.level = 10;
    expect(!job.validate().ok(), "level out of range rejected");
    job.level = 5;

    job.archive.clear();
    expect(!job.validate().ok(), "missing archive rejected");
    job.archive = "a.7z";

    job.inputs.clear();
    expect(!job.validate().ok(), "empty input set rejected");
    job.use_stdin = true;
    expect(static_cast<bool>(job.validate()), "stdin substitutes for inputs");

    job.format = "rar";
    expect(!job.validate().ok(), "RAR creation has no path (SPEC.md table 3-4)");
    job.format = "7z";
    job.use_stdin = false;
    job.inputs = {"x"};
}

void test_unknown_keys_rejected() {
    const std::string text = std::string{R"({"schema":")"} + az::kJobspecSchema + R"(","action":"add","bogus":1})";
    auto parsed = az::jobspec_from_json(text);
    expect(!parsed.ok(), "unknown key rejected so a newer producer cannot silently drop fields");
}

void test_version_strings() {
    expect(!az::version_string().empty(), "version string present");
    expect(az::build_banner().find(az::kProduct) != std::string::npos, "banner carries the product name");
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    test_slug_table();
    test_action_names();
    test_json_round_trip();
    test_validation();
    test_unknown_keys_rejected();
    test_version_strings();

    if (g_failures == 0) {
        std::printf("utest_core: all checks passed\n");
    }
    return g_failures;
}
