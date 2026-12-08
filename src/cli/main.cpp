/// @file src/cli/main.cpp
/// @brief aurorazip CLI entry point.
///
/// argv parsing reuses the framework's declarative parser (`au::cli`); the grammar
/// rules of SPEC.md §6.1 that the parser does not express natively are enforced by
/// the rule layer below (codespec/specification/02-cli.md §2). The task itself is
/// submitted through the azapi C ABI, never straight into the engine (invariant I-2).
///
/// SHORT-NAME COLLISION RESOLVED (SPEC.md V1.4): the V1.3 tables assigned `-l` and
/// `-d` to both an action (`--list` / `--delete`) and an option (`--level` / `--dict`).
/// The action letters are the appendix B.2 migration anchors and rule six freezes them,
/// so the options yielded instead: level is `-z<n>`, dict is long-only `--dict`.
/// The full occupancy table lives in docs/cli-reserved.md; changing any bit there
/// requires a requirements proposal first.

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include "aurora/cli/args.h"
#include "aurora/cli/command.h"

#include "az/az_api.h"
#include "az/jobspec.h"
#include "az/logger.h"
#include "az/version.h"

namespace {

// The `au` short alias is defined only by the umbrella header aurora/aurora.h.
// The CLI deliberately includes just the argument-parsing subsystem (package body
// stays free of the render/window path, codespec/DESIGN.md §7.3), so it spells the
// namespace out in full.
using CommandSpec = aurora::cli::CommandSpec;
using OptionSchema = aurora::cli::OptionSchema;
using PositionalSchema = aurora::cli::PositionalSchema;
using Arity = aurora::cli::Arity;
using ValueKind = aurora::cli::ValueKind;
using EarlyView = aurora::cli::EarlyView;

/// @brief Long names of the twelve action commands (SPEC.md table 6-1).
constexpr const char *kActionNames[] = {"add",       "update",  "sync",         "delete",
                                        "extract",   "extract-flat", "list",    "test",
                                        "benchmark", "checksum",    "info"};

/// @brief Action flag: boolean, value-less, mutually exclusive with every other action.
auto action_option(const char *long_name, char short_name, const char *help) -> OptionSchema {
    OptionSchema option;
    option.long_name = long_name;
    option.short_name = short_name;
    option.kind = ValueKind::Bool;
    option.arity = Arity::flag();
    option.help = help;
    option.group = "Actions";
    for (const char *other : kActionNames) {
        if (std::string_view{other} != std::string_view{long_name}) {
            option.conflicts_with.emplace_back(other);
        }
    }
    return option;
}

/// @brief Boolean flag option.
auto flag_option(const char *long_name, char short_name, const char *help, const char *group = "Options")
    -> OptionSchema {
    OptionSchema option;
    option.long_name = long_name;
    option.short_name = short_name;
    option.kind = ValueKind::Bool;
    option.arity = Arity::flag();
    option.help = help;
    option.group = group;
    return option;
}

/// @brief Value-taking option.
auto value_option(const char *long_name, char short_name, const char *value_hint, const char *help,
                  const char *group = "Options") -> OptionSchema {
    OptionSchema option;
    option.long_name = long_name;
    option.short_name = short_name;
    option.kind = ValueKind::String;
    option.arity = Arity::exactly_one();
    option.help = help;
    option.value_hint = value_hint;
    option.group = group;
    return option;
}

/// @brief Restricted-vocabulary option.
auto enum_option(const char *long_name, char short_name, std::vector<std::string> choices, const char *help)
    -> OptionSchema {
    OptionSchema option = value_option(long_name, short_name, "CHOICE", help);
    option.kind = ValueKind::Enum;
    option.choices = std::move(choices);
    return option;
}

/// @brief Integer option with a closed range.
auto int_option(const char *long_name, char short_name, int low, int high, const char *help) -> OptionSchema {
    OptionSchema option = value_option(long_name, short_name, "N", help);
    option.kind = ValueKind::Int;
    option.minimum = low;
    option.maximum = high;
    return option;
}

/// @brief The command declaration table.
///
/// Static storage: `parse()` borrows the table by address, so a function-local
/// temporary would silently degrade `flag()` to false (framework lifetime trap).
const CommandSpec g_spec = [] {
    CommandSpec spec;
    spec.name = az::kCliCommand;
    spec.about = "AuroraZip archive tool (build skeleton)";
    spec.description =
        "Create and extract archives. Short commands chain (-an == -a -n); long commands are equivalent.";
    spec.version = az::version_string();

    spec.options = {
        action_option("add", 'a', "create an archive and add files"),
        action_option("update", 'u', "update older entries and add new files"),
        action_option("sync", 's', "synchronize the archive with the input set"),
        action_option("delete", 'd', "delete entries matching the wildcards"),
        action_option("extract", 'x', "extract keeping the directory structure"),
        action_option("extract-flat", 'e', "extract flat into the target directory"),
        action_option("list", 'l', "list archive entries"),
        action_option("test", 't', "integrity test without writing files"),
        action_option("benchmark", 'b', "compression and extraction benchmark"),
        action_option("checksum", 'c', "compute file checksums"),
        action_option("info", 'i', "print archive metadata"),
    };

    {
        // SPEC.md table 6-1 wants `-?` as the help spelling; declaring the same long
        // name makes the built-in `--help` yield to ours (framework rule), and
        // early_view reuses the framework renderer instead of a hand-rolled one.
        OptionSchema help = flag_option("help", '?', "print the command list and grammar summary", "Help");
        help.early_view = EarlyView::Help;
        spec.options.push_back(std::move(help));
    }

    spec.options.push_back(flag_option("yes", 'n', "assume the default answer for every prompt (CI)"));
    spec.options.push_back(flag_option("quiet", 'q', "print errors and the exit code only"));
    {
        OptionSchema verbose = flag_option("verbose", 'v', "per-entry detail (repeatable, counted)");
        verbose.help = "per-entry detail; repeat -v to raise verbosity";
        spec.options.push_back(std::move(verbose));
    }
    spec.options.push_back(flag_option("recursive", 'r', "descend into sub-directories"));
    spec.options.push_back(flag_option("solid", 'm', "solid archive (add/update/sync only)"));
    // -f lists only create-capable formats; decode-only containers (cab/iso/esd/rar...)
    // are accepted on extraction without -f, matching the format registry (01 §2).
    spec.options.push_back(
        enum_option("format", 'f', {"7z", "zip", "tar", "gz", "bz2", "xz", "zst", "lz4", "br", "wim"},
                    "archive type; inferred from the extension when absent"));
    // SPEC.md V1.4: level is -z (the old -l belongs to the --list action);
    // dict has no short letter (the old -d belongs to the --delete action).
    spec.options.push_back(int_option("level", 'z', 0, 9, "compression level 0..9"));
    spec.options.push_back(enum_option("preset", '\0', {"fast", "normal", "max"}, "compression level preset"));
    spec.options.push_back(value_option("threads", 'j', "N", "worker threads (default: all cores)"));
    spec.options.push_back(value_option("dict", '\0', "SIZE", "dictionary size, e.g. 16m / 1g"));
    spec.options.push_back(value_option("out", 'o', "DIR", "extraction output directory"));
    {
        OptionSchema password = value_option("password", 'p', "PWD", "password; prompt interactively when given bare");
        password.help = "password (prompt when empty); beware of shell history leakage";
        spec.options.push_back(std::move(password));
    }
    spec.options.push_back(value_option("password-file", '\0', "PATH", "read the password from a file"));
    spec.options.push_back(value_option("volume", '\0', "SIZE", "split size, e.g. 100m"));
    spec.options.push_back(
        enum_option("overwrite", '\0', {"ask", "skip", "overwrite", "keep-old", "keep-newer"}, "existing-file policy"));
    spec.options.push_back(
        enum_option("extract-mode", '\0', {"smart", "here", "named-dir", "flat"}, "extraction layout"));
    spec.options.push_back(value_option("include", '\0', "PATTERN", "wildcard include (repeatable)"));
    spec.options.push_back(value_option("exclude", '\0', "PATTERN", "wildcard exclude (repeatable)"));
    spec.options.push_back(value_option("codepage", '\0', "CP", "force an entry-name code page"));
    spec.options.push_back(
        enum_option("algorithm", '\0', {"crc32", "crc64", "md5", "sha1", "sha256", "blake2sp"}, "checksum algorithm"));
    spec.options.push_back(enum_option("progress", '\0', {"auto", "none", "bar"}, "progress rendering mode"));
    spec.options.push_back(value_option("log", '\0', "FILE", "append a log file"));
    spec.options.push_back(
        enum_option("post-action", '\0', {"none", "shutdown", "sleep", "exit"}, "run when the task finishes"));
    spec.options.push_back(flag_option("stdin", '\0', "read the payload from standard input"));
    spec.options.push_back(flag_option("stdout", '\0', "write the payload to standard output"));
    spec.options.push_back(flag_option("json", '\0', "structured output for list / test / info"));
    spec.options.push_back(flag_option("sfx", '\0', "create a self-extracting executable (planned)"));

    {
        // Rule four: `--no-` negation. The framework has no prefix negation, so the
        // negation is a declared companion that conflicts with its positive form.
        OptionSchema no_solid = flag_option("no-solid", '\0', "disable solid archiving");
        no_solid.conflicts_with = {"solid"};
        spec.options.push_back(std::move(no_solid));
    }
    {
        OptionSchema no_recursive = flag_option("no-recursive", '\0', "do not descend into sub-directories");
        no_recursive.conflicts_with = {"recursive"};
        spec.options.push_back(std::move(no_recursive));
    }

    spec.positionals = {
        PositionalSchema{.name = "archive",
                         .kind = ValueKind::String,
                         .arity = Arity::optional_one(),
                         .help = "target archive (first positional)"},
        PositionalSchema{.name = "paths",
                         .kind = ValueKind::String,
                         .arity = Arity::zero_or_more(),
                         .help = "input paths, wildcards or @listfile"},
    };
    return spec;
}();

/// @brief Read a string option when present.
auto take(const aurora::cli::Arguments &args, const char *name, std::string &dst) -> void {
    if (auto value = args.get<std::string>(name); value.ok()) {
        dst = value.value();
    }
}

/// @brief Rule layer: checks the SPEC.md §6.1 rules the parser does not express.
/// @param invocation Successful parse result.
/// @param message Error text on failure.
/// @return Slug of the violated rule, or nullptr when the invocation is well formed.
auto check_grammar(const aurora::cli::Invocation &invocation, std::string &message) -> const char * {
    const aurora::cli::Arguments &args = invocation.arguments;

    int action_count = 0;
    for (const char *name : kActionNames) {
        if (args.explicitly_given(name)) {
            ++action_count;
        }
    }
    if (action_count == 0) {
        message = "no action command given";
        return az::to_slug(az::AzErrorCode::CliActionRequired);
    }
    if (action_count > 1) {
        message = "exactly one action command is allowed per invocation";
        return az::to_slug(az::AzErrorCode::CliOptionConflict);
    }
    return nullptr;
}

/// @brief Compile a parsed invocation into a JobSpec (codespec/DESIGN.md AZ-DES-01).
auto to_jobspec(const aurora::cli::Invocation &invocation, az::JobSpec &job) -> void {
    const aurora::cli::Arguments &args = invocation.arguments;

    for (const char *name : kActionNames) {
        az::AzAction action{};
        if (args.flag(name) && az::JobSpec::action_from_name(name, action)) {
            job.action = action;
            break;
        }
    }

    const auto &positionals = args.positionals();
    if (!positionals.empty()) {
        job.archive = positionals[0].raw_text();
    }
    for (std::size_t i = 1; i < positionals.size(); ++i) {
        job.inputs.push_back(positionals[i].raw_text());
    }
    // Rule five: everything after `--` is a path, verbatim.
    for (const std::string &extra : args.rest()) {
        job.inputs.push_back(extra);
    }

    take(args, "format", job.format);
    if (auto value = args.get<int>("level"); value.ok()) {
        job.level = value.value();
    }
    take(args, "preset", job.preset);
    take(args, "dict", job.dict);
    take(args, "out", job.out_dir);
    take(args, "volume", job.volume);
    take(args, "codepage", job.codepage);
    take(args, "algorithm", job.algorithm);
    take(args, "log", job.log_path);
    take(args, "progress", job.progress);
    take(args, "post-action", job.post_action);
    if (auto value = args.get<std::string>("threads"); value.ok()) {
        // "all" leaves threads at the engine default (0 = physical core count).
        job.threads = (value.value() == "all") ? 0 : std::atoi(value.value().c_str());
    }
    if (auto value = args.get<std::string>("overwrite"); value.ok()) {
        const std::string &name = value.value();
        job.overwrite = name == "skip"          ? az::AzOverwrite::Skip
                        : name == "overwrite"   ? az::AzOverwrite::Overwrite
                        : name == "keep-old"    ? az::AzOverwrite::KeepOld
                        : name == "keep-newer"  ? az::AzOverwrite::KeepNewer
                                                : az::AzOverwrite::Ask;
    }
    if (auto value = args.get<std::string>("extract-mode"); value.ok()) {
        const std::string &name = value.value();
        job.extract_mode = name == "here"       ? az::AzExtractMode::Here
                           : name == "named-dir" ? az::AzExtractMode::NamedDir
                           : name == "flat"      ? az::AzExtractMode::Flat
                                                 : az::AzExtractMode::Smart;
    }
    for (const auto &value : args.values("include")) {
        if (auto text = value.as<std::string>(); text.ok()) {
            job.include_patterns.push_back(text.value());
        }
    }
    for (const auto &value : args.values("exclude")) {
        if (auto text = value.as<std::string>(); text.ok()) {
            job.exclude_patterns.push_back(text.value());
        }
    }

    if (args.explicitly_given("password")) {
        if (auto value = args.get<std::string>("password"); !value.ok() || value.value().empty()) {
            job.password_prompt = true;  // bare -p prompts with echo disabled
        }
    }
    take(args, "password-file", job.password_file);

    job.solid = args.flag("solid") && !args.flag("no-solid");
    job.recursive = args.flag("recursive") && !args.flag("no-recursive");
    job.assume_yes = args.flag("yes");
    job.quiet = args.flag("quiet");
    job.verbosity = args.count("verbose");
    job.use_stdin = args.flag("stdin");
    job.use_stdout = args.flag("stdout");
    job.json_output = args.flag("json");
}

auto real_main(int argc, char **argv) -> int {
    // Framework contract: validate the declaration table once before parsing.
    if (auto checked = aurora::cli::validate(g_spec); !checked.ok()) {
        std::fprintf(stderr, "%s: command table invalid: %s\n", az::kCliCommand, checked.error().message.c_str());
        return static_cast<int>(az::AzExit::Fatal);
    }

    auto invocation = aurora::cli::parse(g_spec, argc, argv);
    if (!invocation.ok()) {
        const auto &err = invocation.error();
        std::fprintf(stderr, "%s: %s\n", az::kCliCommand, err.message.c_str());
        if (!err.suggestion.empty()) {
            std::fprintf(stderr, "  %s\n", err.suggestion.c_str());
        }
        return static_cast<int>(az::AzExit::CommandLine);  // rule six
    }
    if (invocation.value().shows_display()) {
        std::fputs(invocation.value().display_text.c_str(), stdout);
        return static_cast<int>(az::AzExit::Ok);
    }

    std::string grammar_error;
    if (const char *slug = check_grammar(invocation.value(), grammar_error); slug != nullptr) {
        std::fprintf(stderr, "%s: %s (%s)\n", az::kCliCommand, grammar_error.c_str(), slug);
        return static_cast<int>(az::AzExit::CommandLine);
    }

    az::JobSpec job;
    to_jobspec(invocation.value(), job);

    // Engine log channel (codespec/ARCHITECTURE.md §6): -v raises verbosity,
    // --log=<file> tees an append-mode file sink for this run.
    az::log::ScopedFileSink file_sink;
    if (!job.log_path.empty()) {
        if (auto opened = file_sink.open(job.log_path); !opened.ok()) {
            std::fprintf(stderr, "%s: %s\n", az::kCliCommand, opened.error().message.c_str());
        }
    }
    az::log::Logger::instance().set_min_level(job.verbosity >= 2 ? az::log::Level::Debug
                                           : job.verbosity == 1 ? az::log::Level::Info
                                                                : az::log::Level::Warn);
    az::log::Logger::instance().write(az::log::Level::Info, az::log::Channel::Task,
                                      std::string{"cli start action="} +
                                          az::JobSpec::action_name(job.action) +
                                          " archive=" + job.archive);

    if (!job.quiet) {
        std::printf("%s\n", az::build_banner().c_str());
    }

    // Invariant I-2: the only way in is the azapi C ABI, fed by the JobSpec JSON.
    az_error_info detail = {};
    detail.struct_size = sizeof(az_error_info);
    az_status submission = AZ_OK;
    az_task task = az_job_execute(job.to_json().c_str(), nullptr, nullptr, &submission);
    if (task == nullptr) {
        std::fprintf(stderr, "%s: %s\n", az::kCliCommand,
                     detail.message != nullptr ? detail.message : "task was not accepted");
        if (detail.suggestion != nullptr && detail.suggestion[0] != '\0') {
            std::fprintf(stderr, "  %s\n", detail.suggestion);
        }
        return static_cast<int>(submission);
    }
    const az_status status = az_task_wait(task, 0, &detail);
    if (status != AZ_OK) {
        std::fprintf(stderr, "%s: %s\n", az::kCliCommand, detail.message != nullptr ? detail.message : "task failed");
        if (detail.suggestion != nullptr && detail.suggestion[0] != '\0') {
            std::fprintf(stderr, "  %s\n", detail.suggestion);
        }
    }
    az_task_free(task);
    return static_cast<int>(status);
}

}  // namespace

/// @brief Process entry. Exit codes follow SPEC.md table 6-3:
///        0 ok, 1 warning, 2 fatal, 7 command line, 8 out of memory, 255 cancelled.
/// @param argc Argument count.
/// @param argv Argument vector.
/// @return Process exit code.
auto main(int argc, char **argv) -> int {
    return real_main(argc, argv);
}
