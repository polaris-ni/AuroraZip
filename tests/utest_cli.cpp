/// @file tests/utest_cli.cpp
/// @brief CLI declaration table tests: 12 actions, frozen short names, option
///        vocabulary and `validate(spec)` (TASK.md T4.1, SPEC.md table 6-1/6-2).

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "aurora/cli/command.h"

#include "credentials.h"
#include "env_options.h"
#include "listfiles.h"
#include "rules.h"
#include "spec.h"

namespace {

int g_failures = 0;

void expect(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

auto find_option(const aurora::cli::CommandSpec &spec, std::string_view name)
    -> const aurora::cli::OptionSchema * {
    for (const auto &option : spec.options) {
        if (option.long_name == name) {
            return &option;
        }
    }
    return nullptr;
}

void test_table_validates() {
    auto checked = aurora::cli::validate(az::cli::command_spec());
    expect(checked.ok(), "the declaration table passes au::cli::validate");
    if (checked.ok()) {
        expect(checked.value() == 1, "one command layer is validated");
    }
    expect(az::cli::command_spec().name == "aurorazip", "the command is named aurorazip");
    expect(!az::cli::command_spec().version.empty(), "the version string is wired in");
    expect(&az::cli::command_spec() == &az::cli::command_spec(), "the table keeps static storage");
}

void test_fourteen_actions() {
    const auto &spec = az::cli::command_spec();
    int actions = 0;
    for (const auto &option : spec.options) {
        if (option.group == "Actions") {
            ++actions;
        }
    }
    expect(actions == 13, "thirteen action flags sit in the Actions group");
    expect(az::cli::action_names().size() == 13, "the action name table has thirteen entries");

    const auto help = find_option(spec, "help");
    expect(help != nullptr && help->short_name == '?', "-? is the help short name");
    expect(help != nullptr && help->early_view == aurora::cli::EarlyView::Help, "help is an early view");
    expect(actions + (help != nullptr ? 1 : 0) == 14, "the table carries fourteen actions incl. help");

    for (const auto &name : az::cli::action_names()) {
        const auto action = find_option(spec, name);
        expect(action != nullptr, "every action name is declared");
        if (action != nullptr) {
            expect(action->kind == aurora::cli::ValueKind::Bool, "actions are boolean flags");
            expect(action->conflicts_with.size() == az::cli::action_names().size() - 1,
                   "every action conflicts with the other twelve");
            expect(action->long_name == name, "the long name matches the action table");
        }
    }
}

void test_frozen_short_names() {
    const auto &spec = az::cli::command_spec();
    const auto level = find_option(spec, "level");
    const auto dict = find_option(spec, "dict");
    const auto list = find_option(spec, "list");
    const auto remove = find_option(spec, "delete");
    expect(level != nullptr && level->short_name == 'z', "level is -z (V1.4)");
    expect(dict != nullptr && dict->short_name == '\0', "dict is long-only (V1.4)");
    expect(list != nullptr && list->short_name == 'l', "list keeps -l");
    expect(remove != nullptr && remove->short_name == 'd', "delete keeps -d");

    std::set<std::string> long_names;
    std::set<char> shorts;
    for (const auto &option : spec.options) {
        expect(!option.long_name.empty(), "every option has a long name");
        expect(long_names.insert(option.long_name).second, "long names are unique");
        if (option.short_name != '\0') {
            expect(shorts.insert(option.short_name).second, "short names are unique");
        }
    }
}

void test_option_vocabulary() {
    const auto &spec = az::cli::command_spec();
    const std::vector<std::string_view> required = {
        "yes",  "quiet", "verbose", "recursive", "solid",      "format", "level", "threads", "dict", "out",
        "password", "password-file", "volume", "overwrite", "extract-mode", "include", "exclude", "codepage",
        "algorithm", "progress", "log", "post-action", "stdin", "stdout", "json", "sfx",
        "sfx-prompt", "sfx-icon", "scan", "scan-command",
    };
    for (const auto &name : required) {
        expect(find_option(spec, name) != nullptr, "the option vocabulary is complete");
    }

    const auto format = find_option(spec, "format");
    expect(format != nullptr && format->kind == aurora::cli::ValueKind::Enum, "format is an enum");
    if (format != nullptr) {
        expect(format->choices.size() >= 6, "format lists the create-capable containers");
        expect(format->short_name == 'f', "format keeps -f");
    }
    const auto overwrite = find_option(spec, "overwrite");
    expect(overwrite != nullptr && overwrite->choices.size() == 5, "overwrite lists five policies");
    const auto extract_mode = find_option(spec, "extract-mode");
    expect(extract_mode != nullptr && extract_mode->choices.size() == 4, "extract-mode lists four layouts");
    const auto algorithm = find_option(spec, "algorithm");
    expect(algorithm != nullptr && algorithm->choices.size() == 6, "algorithm lists six digests");
    const auto progress = find_option(spec, "progress");
    expect(progress != nullptr && progress->choices.size() == 3, "progress lists three modes");
    const auto no_solid = find_option(spec, "no-solid");
    expect(no_solid != nullptr && no_solid->conflicts_with.size() == 1, "--no-solid negates --solid");
}

void test_positionals() {
    const auto &spec = az::cli::command_spec();
    expect(spec.positionals.size() == 2, "archive then paths");
    if (spec.positionals.size() == 2) {
        expect(spec.positionals[0].name == "archive", "first positional is the archive");
        expect(spec.positionals[0].arity.max == 1, "the archive slot is optional");
        expect(spec.positionals[1].name == "paths", "second positional is the input set");
        expect(spec.positionals[1].arity.max == aurora::cli::Arity::AURORA_UNBOUNDED,
               "paths accepts zero or more tokens");
    }
}

void test_short_group_rule() {
    char program[] = "aurorazip";
    char vf[] = "-vf";
    char vz5[] = "-vz5";
    char az5[] = "-az5";
    char vv[] = "-vv";
    char v[] = "-v";
    char *vf_only[] = {program, vf};
    char *vz5_only[] = {program, vz5};
    char *ok[] = {program, az5, vv, v};

    const auto *verbose = find_option(az::cli::command_spec(), "verbose");
    expect(verbose != nullptr && verbose->kind == aurora::cli::ValueKind::Bool,
           "the rule layer needs verbose to be a boolean flag");
    expect(az::cli::short_group_error(az::cli::command_spec(), 2, vf_only).find("-vf") != std::string::npos,
           "a mixed group starting with a non-action is rejected");
    expect(az::cli::short_group_error(az::cli::command_spec(), 2, vz5_only).find("-vz5") != std::string::npos,
           "a value-taking suffix does not excuse a non-action first letter");
    expect(az::cli::short_group_error(az::cli::command_spec(), 4, ok).empty(),
           "action-first, repeated-identical and single flags pass");
    expect(az::cli::attached_value_error(az::cli::command_spec(), "-z5n").find("complete integer") !=
               std::string::npos,
           "an attached value followed by a letter is rejected");
    expect(az::cli::attached_value_error(az::cli::command_spec(), "-az5").empty(),
           "a valid action-first attached value passes");
    expect(az::cli::attached_value_error(az::cli::command_spec(), "-z5").empty(),
           "a standalone attached value passes");
}

void test_last_wins() {
    std::vector<std::string> raw_storage = {"aurorazip", "-a", "--level", "3", "--level", "9", "out.zip", "in.txt"};
    std::vector<const char *> raw;
    for (const auto &token : raw_storage) {
        raw.push_back(token.c_str());
    }
    const auto tokens = az::cli::normalize_last_wins(az::cli::command_spec(), static_cast<int>(raw.size()), raw.data());
    auto invocation = aurora::cli::parse(az::cli::command_spec(), tokens).value();
    const auto &args = invocation.arguments;
    const auto level_values = args.values("level");
    expect(level_values.size() == 1, "the earlier level occurrence is dropped");
    if (!level_values.empty()) {
        expect(level_values.back().as<int>().value() == 9, "the last level wins");
    }
    const auto warnings = az::cli::last_wins_warnings(az::cli::command_spec(), static_cast<int>(raw.size()),
                                                      raw.data());
    expect(warnings.size() == 1, "one repeated option produces one warning");
    if (!warnings.empty()) {
        expect(warnings.front().find("--level") != std::string::npos, "the warning names the option");
    }

    std::vector<std::string> counted_storage = {"aurorazip", "-a", "-vv", "out.zip", "in.txt"};
    std::vector<const char *> counted;
    for (const auto &token : counted_storage) {
        counted.push_back(token.c_str());
    }
    const auto counted_tokens =
        az::cli::normalize_last_wins(az::cli::command_spec(), static_cast<int>(counted.size()), counted.data());
    auto parsed_counted = aurora::cli::parse(az::cli::command_spec(), counted_tokens).value();
    expect(parsed_counted.arguments.count("verbose") == 2, "counted -vv keeps both occurrences");
    expect(az::cli::last_wins_warnings(az::cli::command_spec(), static_cast<int>(counted.size()), counted.data())
               .empty(),
           "counted -vv is intentional and stays silent");

    std::vector<std::string> bare_storage = {"aurorazip", "-l", "locked.7z", "-p"};
    std::vector<const char *> bare;
    for (const auto &token : bare_storage) {
        bare.push_back(token.c_str());
    }
    const auto bare_tokens =
        az::cli::normalize_last_wins(az::cli::command_spec(), static_cast<int>(bare.size()), bare.data());
    auto parsed_bare = aurora::cli::parse(az::cli::command_spec(), bare_tokens).value();
    expect(parsed_bare.arguments.flag("password-prompt"), "a trailing bare -p becomes --password-prompt");
    expect(parsed_bare.arguments.values("password").empty(), "a trailing bare -p carries no value");
}

void test_password_file() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "aurora_cli_test";
    std::error_code ec;
    fs::create_directories(dir, ec);
    auto write = [&](const fs::path &path, std::string_view text) {
        std::ofstream stream(path, std::ios::binary);
        stream.write(text.data(), static_cast<std::streamsize>(text.size()));
    };
    auto bytes_of = [](const std::shared_ptr<az::SecureBuffer> &buffer) {
        if (!buffer) {
            return std::string{};
        }
        const auto data = buffer->bytes();
        return std::string{reinterpret_cast<const char *>(data.data()), data.size()};
    };

    const fs::path lf = dir / "lf.txt";
    write(lf, "aurora-7z-aes-test\n");
    std::shared_ptr<az::SecureBuffer> loaded;
    std::string error;
    expect(az::cli::load_password_file(lf.string(), loaded, error), "a password file loads");
    expect(bytes_of(loaded) == "aurora-7z-aes-test", "one trailing LF is stripped");

    const fs::path crlf = dir / "crlf.txt";
    write(crlf, "aurora-7z-aes-test\r\n");
    loaded.reset();
    expect(az::cli::load_password_file(crlf.string(), loaded, error), "a CRLF password file loads");
    expect(bytes_of(loaded) == "aurora-7z-aes-test", "a trailing CRLF is stripped");

    const fs::path inner = dir / "inner.txt";
    write(inner, "two\nlines");
    loaded.reset();
    expect(az::cli::load_password_file(inner.string(), loaded, error), "only the final newline is stripped");
    expect(bytes_of(loaded) == "two\nlines", "an embedded newline stays in the password");

    const fs::path big = dir / "big.txt";
    write(big, std::string(70 * 1024, 'x'));
    loaded.reset();
    expect(!az::cli::load_password_file(big.string(), loaded, error), "a file above 64 KiB is rejected");
    expect(error.find("64") != std::string::npos, "the size failure names the 64 KiB cap");

    loaded.reset();
    expect(!az::cli::load_password_file((dir / "missing.txt").string(), loaded, error),
           "a missing password file is reported");
    expect(!error.empty(), "the missing file carries a reason");
}

void test_listfiles() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "aurora_cli_test";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path list = dir / "inputs.txt";
    {
        std::ofstream stream(list, std::ios::binary);
        stream << "alpha.txt\r\nsub/beta.txt\n\n";
    }

    std::vector<std::string> inputs{"first.txt", "@" + list.string(), "last.txt"};
    auto expanded = az::cli::expand_listfiles(inputs);
    expect(expanded.ok(), "an @listfile expands");
    const std::vector<std::string> expected{"first.txt", "alpha.txt", "sub/beta.txt", "last.txt"};
    expect(inputs == expected, "expansion keeps order and non-list inputs");

    std::vector<std::string> nested{"@" + list.string()};
    expect(az::cli::expand_listfiles(nested).ok(), "a list file can be the only input");
    expect(nested.size() == 2, "one level expands every entry");

    std::vector<std::string> bare{"@"};
    auto bare_result = az::cli::expand_listfiles(bare);
    expect(!bare_result.ok(), "a bare @ is rejected");
    expect(bare_result.error().code == az::AzErrorCode::CliOptionInvalid, "a bare @ is a usage error");

    std::vector<std::string> missing{"@" + (dir / "nope.txt").string()};
    auto missing_result = az::cli::expand_listfiles(missing);
    expect(!missing_result.ok(), "a missing list file is reported");
    expect(missing_result.error().code == az::AzErrorCode::IoDiskFull, "a missing list file is an I/O error");
}

void test_environment_options() {
    {
        std::vector<std::string> tokens;
        expect(az::cli::parse_environment_options("--progress=none --log \"a b.log\" --threads 2", tokens).empty(),
               "shell-like policy string tokenizes");
        expect(tokens.size() == 5 && tokens[1] == "--log" && tokens[2] == "a b.log", "quoted values keep spaces");
    }
    {
        std::vector<std::string> tokens;
        expect(az::cli::parse_environment_options("--log ''", tokens).empty(), "empty quoted value is allowed");
        expect(tokens.size() == 2 && tokens[1].empty(), "empty quoted value survives");
    }
    {
        std::vector<std::string> tokens;
        expect(!az::cli::parse_environment_options("--log \"unterminated", tokens).empty(),
               "unterminated double quote is rejected");
        expect(!az::cli::parse_environment_options("--log trailing\\", tokens).empty(),
               "trailing backslash is rejected");
    }

    const auto reject = [](std::string_view value) {
        std::vector<std::string> tokens;
        if (!az::cli::parse_environment_options(value, tokens).empty()) {
            return true;
        }
        return !az::cli::environment_option_error(tokens).empty();
    };
    expect(reject("-a out.zip"), "policy cannot select an action");
    expect(reject("--add out.zip"), "policy cannot select a long action");
    expect(reject("-? "), "policy cannot request help");
    expect(reject("--version"), "policy cannot request version");
    expect(reject("out.zip"), "policy cannot add a positional");
    expect(reject("-- --stdin"), "policy cannot end option parsing");
    expect(!reject("--progress=none -z5 --threads 2"), "ordinary policy options pass");
    expect(!reject("--log 'C:\\logs\\a b.log'"), "quoted Windows path passes");
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    test_table_validates();
    test_fourteen_actions();
    test_frozen_short_names();
    test_option_vocabulary();
    test_positionals();
    test_short_group_rule();
    test_last_wins();
    test_password_file();
    test_listfiles();
    test_environment_options();

    if (g_failures == 0) {
        std::printf("utest_cli: all checks passed\n");
    }
    return g_failures;
}
