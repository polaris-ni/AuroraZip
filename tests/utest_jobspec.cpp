/// @file tests/utest_jobspec.cpp
/// @brief JobSpec v1 contract tests: canonical round-trip and strict rejection
///        (codespec/specification/07-jobspec.md, TASK.md T3.2).

#include <cstdio>
#include <string>

#include "az/jobspec.h"

namespace {

int g_failures = 0;

void expect(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

auto text(const az::JobSpec &job) -> std::string {
    return job.to_json();
}

auto round_trip(const az::JobSpec &job) -> bool {
    auto parsed = az::jobspec_from_json(job.to_json());
    return parsed.ok() && parsed.value().to_json() == job.to_json();
}

void expect_bad(const std::string &document, const char *what) {
    auto parsed = az::jobspec_from_json(document);
    if (parsed.ok()) {
        std::fprintf(stderr, "FAIL: accepted invalid document: %s\n", what);
        ++g_failures;
        return;
    }
    expect(parsed.error().code == az::AzErrorCode::JobspecInvalid, what);
}

void expect_bad_after_validate(const std::string &document, const char *what) {
    auto parsed = az::jobspec_from_json(document);
    if (!parsed.ok()) {
        return;
    }
    auto checked = parsed.value().validate();
    if (checked.ok()) {
        std::fprintf(stderr, "FAIL: accepted invalid document: %s\n", what);
        ++g_failures;
    }
}

void test_defaults_are_canonical() {
    az::JobSpec job;
    expect(round_trip(job), "defaults round-trip byte for byte");
    expect(job.level == 5 && job.overwrite == az::AzOverwrite::Ask && job.extract_mode == az::AzExtractMode::Smart,
           "defaults match the frozen table");
}

void test_all_fields_round_trip() {
    az::JobSpec job;
    job.action = az::AzAction::ExtractFlat;
    job.archive = "档案 (1).7z";
    job.inputs = {"a.txt", "目录/子目录", "带 空格.txt"};
    job.format = "7z";
    job.level = 9;
    job.preset = "max";
    job.threads = 3;
    job.dict = "64m";
    job.out_dir = "输出/目录";
    job.solid = true;
    job.recursive = true;
    job.assume_yes = true;
    job.quiet = true;
    job.verbosity = 2;
    job.overwrite = az::AzOverwrite::KeepNewer;
    job.extract_mode = az::AzExtractMode::Flat;
    job.include_patterns = {"*.txt", "*.md"};
    job.exclude_patterns = {"tmp/*"};
    job.volume = "100m";
    job.algorithm = "crc64";
    job.codepage = "936";
    job.password_prompt = true;
    job.password_file = "secret.txt";
    job.use_stdin = true;
    job.json_output = true;
    job.progress = "bar";
    job.log_path = "日志/run.log";
    job.comment = "注释\n第二行\t制表";
    job.post_action = "sleep";

    const std::string expected = text(job);
    auto parsed = az::jobspec_from_json(expected);
    expect(parsed.ok(), "full document parses");
    if (parsed.ok()) {
        expect(parsed.value().to_json() == expected, "full document round-trips");
        expect(parsed.value().action == job.action && parsed.value().archive == job.archive,
               "identity fields survive the round-trip");
        expect(parsed.value().overwrite == job.overwrite && parsed.value().extract_mode == job.extract_mode,
               "enum fields survive the round-trip");
        expect(parsed.value().inputs == job.inputs && parsed.value().include_patterns == job.include_patterns,
               "arrays survive the round-trip");
    }
}

void test_required_and_schema() {
    expect_bad("{}", "empty object is missing schema/action");
    expect_bad(R"({"action":"list"})", "schema is required");
    expect_bad(R"({"schema":"az.jobspec.v1"})", "action is required");
    expect_bad(R"({"schema":"az.jobspec.v3","action":"list"})", "a different schema id is rejected");
    expect_bad(R"({"schema":1,"action":"list"})", "schema must be a string");
    expect_bad(R"({"schema":"az.jobspec.v1","action":"nope"})", "unknown action is rejected");
}

void test_unknown_duplicate_and_trailing() {
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","wat":1})", "unknown key is rejected");
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","action":"test"})", "duplicate key is rejected");
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list"}\n)", "trailing content is rejected");
    auto trailing_space = az::jobspec_from_json(R"({"schema":"az.jobspec.v1","action":"list"}   )");
    expect(trailing_space.ok(), "trailing whitespace is accepted");
}

void test_password_is_never_text() {
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","password":"hunter2"})",
               "password key is refused by name");
}

void test_types_are_not_coerced() {
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","level":"5"})", "string level is rejected");
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","level":5.0})", "float level is rejected");
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","solid":"true"})", "string boolean is rejected");
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","solid":1})", "numeric boolean is rejected");
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","inputs":"a.txt"})", "string inputs is rejected");
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","inputs":[1]})", "non-string array item is rejected");
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","inputs":["a",]})", "array trailing comma is rejected");
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","archive":{"path":"a.zip"}})",
               "nested object archive is rejected");
}

void test_string_syntax() {
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","comment":"line\qbreak"})",
               "unknown escape is rejected");
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","comment":"\ud83d"})",
               "surrogate escape is rejected");
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","comment":"\u12"})", "short unicode escape is rejected");
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","comment":"\uZZZZ"})",
               "non-hex unicode escape is rejected");
    const std::string raw_newline =
        std::string{"{\"schema\":\"az.jobspec.v1\",\"action\":\"list\",\"comment\":\"a\nb\"}"};
    expect_bad(raw_newline, "raw control character is rejected");
}

void test_enum_values() {
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","overwrite":"replace"})",
               "unknown overwrite policy is rejected");
    expect_bad(R"({"schema":"az.jobspec.v1","action":"list","extract_mode":"nested"})",
               "unknown extract mode is rejected");
    expect_bad_after_validate(R"({"schema":"az.jobspec.v1","action":"list","preset":"ultra"})",
                              "unknown preset is rejected by validate()");
    expect_bad_after_validate(R"({"schema":"az.jobspec.v1","action":"list","progress":"spinner"})",
                              "unknown progress mode is rejected by validate()");
    expect_bad_after_validate(
        R"({"schema":"az.jobspec.v1","action":"add","archive":"a.zip","inputs":["x.txt"],"json":true})",
        "--json on add is rejected by validate()");
    expect_bad_after_validate(
        R"({"schema":"az.jobspec.v1","action":"list","archive":"a.zip","json":true,"stdout":true})",
        "--json with --stdout is rejected by validate()");
    expect_bad_after_validate(
        R"({"schema":"az.jobspec.v1","action":"list","archive":"a.zip","stdin":true})",
        "--stdin outside add is rejected by validate()");
    expect_bad_after_validate(
        R"({"schema":"az.jobspec.v1","action":"add","archive":"a.zip","inputs":["x.txt"],"stdout":true})",
        "--stdout outside extract is rejected by validate()");
}

void test_validation_still_applies() {
    az::JobSpec job;
    job.action = az::AzAction::List;
    auto parsed = az::jobspec_from_json(job.to_json());
    expect(parsed.ok(), "canonical list document parses");
    if (parsed.ok()) {
        expect(!parsed.value().validate().ok(), "a list job without an archive fails validate()");
    }

    az::JobSpec bad_level;
    bad_level.level = 12;
    expect(!bad_level.validate().ok(), "level above 9 fails validate()");
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    test_defaults_are_canonical();
    test_all_fields_round_trip();
    test_required_and_schema();
    test_unknown_duplicate_and_trailing();
    test_password_is_never_text();
    test_types_are_not_coerced();
    test_string_syntax();
    test_enum_values();
    test_validation_still_applies();

    if (g_failures == 0) {
        std::printf("utest_jobspec: all checks passed\n");
    }
    return g_failures;
}
