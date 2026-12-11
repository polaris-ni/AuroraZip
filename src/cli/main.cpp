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
#include <chrono>
#include <filesystem>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <vector>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <shellapi.h>
#endif

#include "aurora/cli/args.h"
#include "aurora/cli/command.h"

#include "az/az_api.h"
#include "az/crypto/password.h"
#include "az/diagnostics/diagnostics.h"
#include "az/exit_map.h"
#include "az/jobspec.h"
#include "az/io/path.h"
#include "az/tools/scan.h"
#include "az/tools/sfx.h"
#include "spec.h"
#include "rules.h"
#include "credentials.h"
#include "env_options.h"
#include "listfiles.h"
#include "progress.h"
#include "stdin_stage.h"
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

namespace fs = std::filesystem;

/// @brief Read the last occurrence of a string option (rule four: last wins).
auto take(const aurora::cli::Arguments &args, const char *name, std::string &dst) -> void {
    const auto &values = args.values(name);
    if (values.empty()) {
        return;
    }
    if (auto value = values.back().as<std::string>(); value.ok()) {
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
    for (const std::string_view name : az::cli::action_names()) {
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

    for (const std::string_view name : az::cli::action_names()) {
        az::AzAction action{};
        if (args.flag(std::string{name}) && az::JobSpec::action_from_name(std::string{name}, action)) {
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
    if (const auto &values = args.values("level"); !values.empty()) {
        if (auto value = values.back().as<int>(); value.ok()) {
            job.level = value.value();
        }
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
    if (const auto &values = args.values("threads"); !values.empty()) {
        if (auto value = values.back().as<std::string>(); value.ok()) {
            // "all" leaves threads at the engine default (0 = physical core count).
            job.threads = (value.value() == "all") ? 0 : std::atoi(value.value().c_str());
        }
    }
    if (const auto &values = args.values("overwrite"); !values.empty()) {
        if (auto value = values.back().as<std::string>(); value.ok()) {
            const std::string &name = value.value();
            job.overwrite = name == "skip"          ? az::AzOverwrite::Skip
                            : name == "overwrite"   ? az::AzOverwrite::Overwrite
                            : name == "keep-old"    ? az::AzOverwrite::KeepOld
                            : name == "keep-newer"  ? az::AzOverwrite::KeepNewer
                                                    : az::AzOverwrite::Ask;
        }
    }
    if (const auto &values = args.values("extract-mode"); !values.empty()) {
        if (auto value = values.back().as<std::string>(); value.ok()) {
            const std::string &name = value.value();
            job.extract_mode = name == "here"       ? az::AzExtractMode::Here
                               : name == "named-dir" ? az::AzExtractMode::NamedDir
                               : name == "flat"      ? az::AzExtractMode::Flat
                                                     : az::AzExtractMode::Smart;
        }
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

    if (args.flag("password-prompt")) {
        job.password_prompt = true;  // bare -p prompts with echo disabled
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

/// @brief FR-CLI-04 precedence: --password-file > -p<pwd> (warned) > bare -p prompt.
/// @return false on a read/allocation failure; `error` carries the message.
auto acquire_password(const aurora::cli::Arguments &args, const az::JobSpec &job,
                      std::shared_ptr<az::SecureBuffer> &secret, std::string &error) -> bool {
    if (!job.password_file.empty()) {
        return az::cli::load_password_file(job.password_file, secret, error);
    }
    if (args.explicitly_given("password")) {
        const auto &values = args.values("password");
        std::string text;
        if (!values.empty()) {
            if (auto value = values.back().as<std::string>(); value.ok()) {
                text = value.value();
            }
        }
        if (!text.empty()) {
            try {
                secret = std::make_shared<az::SecureBuffer>(text);
            } catch (const std::bad_alloc &) {
                az::crypto::secure_wipe(text.data(), text.size());
                error = "cannot allocate a password buffer";
                return false;
            }
            az::crypto::secure_wipe(text.data(), text.size());
            std::fprintf(stderr,
                         "%s: warning: a password on the command line is visible in the process list; "
                         "prefer --password-file or bare -p\n",
                         az::kCliCommand);
            return true;
        }
    }
    if (args.flag("password-prompt")) {
        return az::cli::prompt_password(secret, error);
    }
    return true;
}

/// @brief Show a small SFX notice without requiring the console.
auto sfx_notice(const std::string &text, bool question) -> bool {
#ifdef _WIN32
    const std::wstring wide = az::io::to_path(text).wstring();
    const UINT flags = question ? (MB_OKCANCEL | MB_ICONWARNING) : (MB_OK | MB_ICONINFORMATION);
    return MessageBoxW(nullptr, wide.c_str(), L"AuroraZip", flags) == IDOK;
#else
    std::fputs(text.c_str(), stderr);
    std::fputc('\n', stderr);
    return true;
#endif
}

/// @brief Extract an SFX payload into a directory named after the executable.
auto run_sfx(const std::string &self, const az::tools::SfxInfo &info) -> int {
    if (!info.prompt.empty() && !sfx_notice(info.prompt, true)) {
        return static_cast<int>(az::AzExit::Cancelled);
    }
    std::error_code ec;
    fs::path temp_root = fs::temp_directory_path(ec);
    if (ec) {
        sfx_notice("Cannot access the temporary directory.", false);
        return static_cast<int>(az::AzExit::Fatal);
    }
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::string suffix = info.suffix.empty() ? ".bin" : info.suffix;
    const fs::path temp_archive = temp_root / ("aurorazip-sfx-" + std::to_string(stamp) + suffix);
    const auto extracted = az::tools::extract_sfx_payload(self, info, az::io::to_utf8(temp_archive));
    if (!extracted.ok()) {
        sfx_notice(extracted.error().message, false);
        return static_cast<int>(az::AzExit::Fatal);
    }

    const fs::path self_path = az::io::to_path(self);
    fs::path out_dir = fs::current_path(ec) / self_path.stem();
    if (ec) {
        out_dir = self_path.parent_path() / self_path.stem();
        ec.clear();
    }
    fs::create_directories(out_dir, ec);
    if (ec) {
        (void)fs::remove(temp_archive, ec);
        sfx_notice("Cannot create the extraction directory.", false);
        return static_cast<int>(az::AzExit::Fatal);
    }

    az::JobSpec job;
    job.action = az::AzAction::Extract;
    job.archive = az::io::to_utf8(temp_archive);
    job.out_dir = az::io::to_utf8(out_dir);
    job.extract_mode = az::AzExtractMode::Here;
    job.overwrite = az::AzOverwrite::KeepOld;
    job.assume_yes = true;
    job.quiet = true;

    az_error_info detail = {};
    detail.struct_size = sizeof(detail);
    az_task task = az_job_from_json(job.to_json().c_str(), &detail);
    if (task == nullptr) {
        (void)fs::remove(temp_archive, ec);
        sfx_notice(detail.message != nullptr ? detail.message : "The SFX payload was rejected.", false);
        return static_cast<int>(az::AzExit::CommandLine);
    }
    az_status status = az_task_start(task, nullptr, nullptr, &detail);
    if (status == AZ_OK) {
        status = az_task_wait(task, 0, &detail);
    }
    az_task_free(task);
    (void)fs::remove(temp_archive, ec);
    if (status != AZ_OK) {
        sfx_notice(detail.message != nullptr ? detail.message : "The SFX extraction failed.", false);
        return static_cast<int>(status);
    }
    sfx_notice("Extracted to " + az::io::to_utf8(out_dir), false);
    return static_cast<int>(az::AzExit::Ok);
}

auto real_main(int argc, char **argv) -> int {
    if (argc == 1) {
        const std::string self = az::tools::current_executable();
        if (!self.empty()) {
            if (const auto info = az::tools::read_sfx_info(self); info.has_value()) {
                return run_sfx(self, *info);
            }
        }
    }

    // FR-CLI-10: policy options are defaults, so they are inserted *before* the real
    // argv. Explicit user tokens stay last and win through last-wins (02 §7).
    std::vector<std::string> env_owned;
    std::vector<char *> env_argv;
    if (const char *raw = std::getenv("AURORAZIP_OPTIONS"); raw != nullptr && *raw != '\0') {
        std::vector<std::string> env_tokens;
        if (const std::string error = az::cli::parse_environment_options(raw, env_tokens); !error.empty()) {
            std::fprintf(stderr, "%s: %s (%s)\n", az::kCliCommand, error.c_str(),
                         az::to_slug(az::AzErrorCode::CliOptionInvalid));
            return static_cast<int>(az::AzExit::CommandLine);
        }
        if (const std::string error = az::cli::environment_option_error(env_tokens); !error.empty()) {
            std::fprintf(stderr, "%s: %s (%s)\n", az::kCliCommand, error.c_str(),
                         az::to_slug(az::AzErrorCode::CliOptionInvalid));
            return static_cast<int>(az::AzExit::CommandLine);
        }
        if (!env_tokens.empty() && argc > 0 && argv[0] != nullptr) {
            env_owned.reserve(env_tokens.size());
            for (const std::string &token : env_tokens) {
                env_owned.push_back(token);
            }
            env_argv.reserve(static_cast<std::size_t>(argc) + env_owned.size());
            env_argv.push_back(argv[0]);
            for (std::string &token : env_owned) {
                env_argv.push_back(token.data());
            }
            for (int i = 1; i < argc; ++i) {
                env_argv.push_back(argv[i]);
            }
            argc = static_cast<int>(env_argv.size());
            argv = env_argv.data();
        }
    }

    // Framework contract: validate the declaration table once before parsing.
    if (auto checked = aurora::cli::validate(az::cli::command_spec()); !checked.ok()) {
        std::fprintf(stderr, "%s: command table invalid: %s\n", az::kCliCommand, checked.error().message.c_str());
        return static_cast<int>(az::AzExit::Fatal);
    }

    // Rule two/three run on raw argv before au::cli collapses the group.
    for (int i = 1; i < argc; ++i) {
        if (const std::string error = az::cli::attached_value_error(az::cli::command_spec(), argv[i]);
            !error.empty()) {
            std::fprintf(stderr, "%s: %s (%s)\n", az::kCliCommand, error.c_str(),
                         az::to_slug(az::AzErrorCode::CliOptionInvalid));
            return static_cast<int>(az::AzExit::CommandLine);
        }
    }
    if (const std::string error = az::cli::short_group_error(az::cli::command_spec(), argc, argv);
        !error.empty()) {
        std::fprintf(stderr, "%s: %s (%s)\n", az::kCliCommand, error.c_str(),
                     az::to_slug(az::AzErrorCode::CliActionRequired));
        return static_cast<int>(az::AzExit::CommandLine);
    }

    // Rule four needs argv before parsing: au::cli reports duplicate single options
    // as cli-arity-violated, so earlier occurrences are dropped here (last wins).
    const auto tokens = az::cli::normalize_last_wins(az::cli::command_spec(), argc, argv);
    std::string program = argc > 0 && argv[0] != nullptr ? argv[0] : "aurorazip";
    if (const std::size_t slash = program.find_last_of("/\\"); slash != std::string::npos) {
        program.erase(0, slash + 1);
    }
    auto invocation = aurora::cli::parse(az::cli::command_spec(), tokens, program);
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
    for (const std::string &warning : az::cli::last_wins_warnings(az::cli::command_spec(), argc, argv)) {
        std::fprintf(stderr, "%s: warning: %s\n", az::kCliCommand, warning.c_str());
    }

    az::JobSpec job;
    to_jobspec(invocation.value(), job);
    const aurora::cli::Arguments &args = invocation.value().arguments;
    const bool scan_before_extract = args.flag("scan");
    std::string scan_command;
    take(args, "scan-command", scan_command);
    const bool create_sfx = args.flag("sfx");
    std::string sfx_prompt;
    std::string sfx_icon;
    take(args, "sfx-prompt", sfx_prompt);
    take(args, "sfx-icon", sfx_icon);
    if (scan_before_extract && job.action != az::AzAction::Extract &&
        job.action != az::AzAction::ExtractFlat) {
        std::fprintf(stderr, "%s: --scan is only available for extraction\n", az::kCliCommand);
        return static_cast<int>(az::AzExit::CommandLine);
    }
    if (create_sfx && job.action != az::AzAction::Add && job.action != az::AzAction::Update) {
        std::fprintf(stderr, "%s: --sfx is only available for -a/-u\n", az::kCliCommand);
        return static_cast<int>(az::AzExit::CommandLine);
    }
    if (!create_sfx && (!sfx_prompt.empty() || !sfx_icon.empty())) {
        std::fprintf(stderr, "%s: --sfx-prompt/--sfx-icon require --sfx\n", az::kCliCommand);
        return static_cast<int>(az::AzExit::CommandLine);
    }
    if (auto expanded = az::cli::expand_listfiles(job.inputs); !expanded) {
        std::fprintf(stderr, "%s: %s\n", az::kCliCommand, expanded.error().message.c_str());
        return static_cast<int>(az::exit_for(expanded.error()));
    }

    // `--stdin` stages the byte stream once; the engine still sees a normal file input,
    // and collect_inputs() renames the single entry after the archive stem.
    az::cli::StagedStdin stdin_stage;
    if (job.use_stdin) {
        if (job.action != az::AzAction::Add || !job.inputs.empty()) {
            std::fprintf(stderr, "%s: --stdin takes no extra inputs and is only available for -a\n",
                         az::kCliCommand);
            return static_cast<int>(az::AzExit::CommandLine);
        }
        std::string stage_error;
        if (!stdin_stage.stage(stage_error)) {
            std::fprintf(stderr, "%s: %s\n", az::kCliCommand, stage_error.c_str());
            return static_cast<int>(az::AzExit::Fatal);
        }
        job.inputs = {stdin_stage.path()};
        job.recursive = false;
    }
#ifdef _WIN32
    if (job.use_stdin) {
        _setmode(_fileno(stdin), _O_BINARY);
    }
    if (job.use_stdout) {
        _setmode(_fileno(stdout), _O_BINARY);
    }
#endif

    // Engine log channel (codespec/ARCHITECTURE.md §6): -v raises verbosity,
    // --log=<file> tees an append-mode file sink for this run.
    az::log::ScopedFileSink file_sink;
    if (!job.log_path.empty()) {
        if (auto opened = file_sink.open(job.log_path); !opened.ok()) {
            std::fprintf(stderr, "%s: %s\n", az::kCliCommand, opened.error().message.c_str());
        }
    }
    az::log::Logger::instance().set_min_level(job.verbosity >= 2 ? az::log::Level::Debug
                                           : (job.verbosity == 1 || !job.log_path.empty()) ? az::log::Level::Info
                                                                                         : az::log::Level::Warn);
    az::log::Logger::instance().write(az::log::Level::Info, az::log::Channel::Task,
                                      std::string{"cli start action="} +
                                          az::JobSpec::action_name(job.action) +
                                          " archive=" + job.archive);

    if (!job.quiet && !job.json_output && !job.use_stdout) {
        std::printf("%s\n", az::build_banner().c_str());
    }

    // Invariant I-2: the only way in is the azapi C ABI, fed by the JobSpec JSON.
    az_error_info detail = {};
    detail.struct_size = sizeof(az_error_info);
    bool scan_warning = false;
    if (scan_before_extract) {
        az::tools::ScanSettings scan_settings;
        scan_settings.command = scan_command;
        const az::tools::ScanResult scan = az::tools::scan_file(job.archive, scan_settings);
        if (scan.verdict != az::tools::ScanVerdict::Clean) {
            scan_warning = true;
            std::fprintf(stderr, "%s: warning: %s (%s)\n", az::kCliCommand, scan.message.c_str(),
                         scan.scanner.empty() ? "no scanner" : scan.scanner.c_str());
        }
    }
    std::shared_ptr<az::SecureBuffer> secret;
    std::string password_error;
    if (!acquire_password(invocation.value().arguments, job, secret, password_error)) {
        std::fprintf(stderr, "%s: %s (%s)\n", az::kCliCommand, password_error.c_str(),
                     az::to_slug(az::AzErrorCode::CliOptionInvalid));
        return static_cast<int>(az::AzExit::CommandLine);
    }
    if (create_sfx && secret != nullptr) {
        std::fprintf(stderr, "%s: --sfx cannot wrap an encrypted archive; create it without a password\n",
                     az::kCliCommand);
        return static_cast<int>(az::AzExit::CommandLine);
    }

    az_task task = az_job_from_json(job.to_json().c_str(), &detail);
    if (task == nullptr) {
        std::fprintf(stderr, "%s: %s\n", az::kCliCommand,
                     detail.message != nullptr ? detail.message : "task was not accepted");
        if (detail.suggestion != nullptr && detail.suggestion[0] != '\0') {
            std::fprintf(stderr, "  %s\n", detail.suggestion);
        }
        return static_cast<int>(AZ_COMMAND_LINE);
    }
    if (secret != nullptr) {
        const az_status attached =
            az_job_set_password(task, reinterpret_cast<const char *>(secret->bytes().data()), secret->size(), &detail);
        if (attached != AZ_OK) {
            std::fprintf(stderr, "%s: %s\n", az::kCliCommand,
                         detail.message != nullptr ? detail.message : "cannot attach the password");
            az_task_free(task);
            return static_cast<int>(attached);
        }
    }
    const bool progress_bar =
        !job.quiet && !job.json_output &&
        (job.progress == "bar" || (job.progress == "auto" && az::cli::stderr_is_terminal()));
    az::cli::ProgressReporter reporter(progress_bar, !job.log_path.empty());

    const az_status started = az_task_start(task, &az::cli::ProgressReporter::on_event, &reporter, &detail);
    if (started != AZ_OK) {
        std::fprintf(stderr, "%s: %s\n", az::kCliCommand,
                     detail.message != nullptr ? detail.message : "task could not start");
        az_task_free(task);
        reporter.finish();
        return static_cast<int>(started);
    }
    const az_status status = az_task_wait(task, 0, &detail);
    reporter.finish();
    if (status != AZ_OK) {
        std::fprintf(stderr, "%s: %s\n", az::kCliCommand, detail.message != nullptr ? detail.message : "task failed");
        if (detail.suggestion != nullptr && detail.suggestion[0] != '\0') {
            std::fprintf(stderr, "  %s\n", detail.suggestion);
        }
    }
    az_task_free(task);
    if (status == AZ_OK && create_sfx) {
        const std::string output = az::tools::default_sfx_output(job.archive);
        az::tools::SfxOptions options;
        options.template_exe = az::tools::current_executable();
        options.prompt = sfx_prompt;
        options.icon = sfx_icon;
        const auto made = az::tools::make_sfx(job.archive, output, options);
        if (!made.ok()) {
            std::fprintf(stderr, "%s: %s\n", az::kCliCommand, made.error().message.c_str());
            return static_cast<int>(az::AzExit::Fatal);
        }
        if (!job.quiet) {
            std::printf("SFX created: %s\n", output.c_str());
        }
    }
    if (status == AZ_OK && scan_warning) {
        return static_cast<int>(az::AzExit::Warning);
    }
    return static_cast<int>(status);
}

}  // namespace

#ifdef _WIN32
/// @brief Convert one wide string to UTF-8 (never throws; empty on failure).
auto wide_to_utf8(const wchar_t *text) -> std::string {
    if (text == nullptr || *text == L'\0') {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), needed, nullptr, nullptr);
    out.pop_back();
    return out;
}

/// @brief Re-read the command line as Unicode (FR-CLI-09).
///
/// The CRT hands `main` an ACP-encoded argv, which loses characters outside the
/// active code page. `GetCommandLineW` + `CommandLineToArgvW` keeps the original
/// UTF-16 command line; this function converts every argument to UTF-8.
/// @param arguments Receives UTF-8 arguments, argv[0] first.
/// @return true when the Unicode command line could be parsed.
auto unicode_arguments(std::vector<std::string> &arguments) -> bool {
    int count = 0;
    LPWSTR *wide = CommandLineToArgvW(GetCommandLineW(), &count);
    if (wide == nullptr) {
        return false;
    }
    arguments.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        arguments.push_back(wide_to_utf8(wide[i]));
    }
    LocalFree(wide);
    return !arguments.empty();
}
#endif

/// @brief Process entry. Exit codes follow SPEC.md table 6-3:
///        0 ok, 1 warning, 2 fatal, 7 command line, 8 out of memory, 255 cancelled.
/// @param argc Argument count.
/// @param argv Argument vector.
/// @return Process exit code.
auto main(int argc, char **argv) -> int {
#ifdef _WIN32
    // FR-CLI-09: the console and the CRT must agree on UTF-8 before any output.
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    // Crash dumps land locally (T7.4, FR-DEP-06); CLI never records usage.
    std::filesystem::path diag_root;
    char *localappdata = nullptr;
    size_t local_len = 0;
    if (_dupenv_s(&localappdata, &local_len, "LOCALAPPDATA") == 0 &&
        localappdata != nullptr) {
        diag_root = std::filesystem::path{localappdata} / "AuroraZip" / "crash";
        free(localappdata);
    } else {
        diag_root = std::filesystem::temp_directory_path() / "AuroraZip" / "crash";
    }
    (void)az::diagnostics::install_crash_handler(diag_root, 5);
    std::vector<std::string> arguments;
    if (unicode_arguments(arguments)) {
        std::vector<char *> pointers;
        pointers.reserve(arguments.size());
        for (std::string &argument : arguments) {
            pointers.push_back(argument.data());
        }
        return real_main(static_cast<int>(pointers.size()), pointers.data());
    }
#endif
    return real_main(argc, argv);
}
