/// @file src/cli/spec.cpp
/// @brief aurorazip declaration table: 13 actions (v2 adds convert/merge), the frozen
///        short-name map and the option vocabulary from SPEC.md table 6-1/6-2 (TASK.md T4.1).
///
/// The table is a single static object so `au::cli::parse` can borrow it. Short-name
/// collisions are already resolved by SPEC.md V1.4: `-l`/`-d` are actions, level is
/// `-z`, dict is long-only `--dict` (docs/cli-reserved.md).

#include "spec.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "az/version.h"

namespace az::cli {
namespace {

using Arity = aurora::cli::Arity;
using CommandSpec = aurora::cli::CommandSpec;
using EarlyView = aurora::cli::EarlyView;
using OptionSchema = aurora::cli::OptionSchema;
using PositionalSchema = aurora::cli::PositionalSchema;
using ValueKind = aurora::cli::ValueKind;

/// @brief Action flag: boolean, value-less, mutually exclusive with every other action.
auto action_option(const char *long_name, char short_name, const char *help) -> OptionSchema {
    OptionSchema option;
    option.long_name = long_name;
    option.short_name = short_name;
    option.kind = ValueKind::Bool;
    option.arity = Arity::flag();
    option.help = help;
    option.group = "Actions";
    for (const std::string_view other : action_names()) {
        if (other != std::string_view{long_name}) {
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

}  // namespace

auto action_names() noexcept -> const std::vector<std::string_view> & {
    static const std::vector<std::string_view> kNames = {
        "add", "update", "sync", "delete", "extract", "extract-flat", "list", "test", "benchmark", "checksum", "info",
        "convert", "merge",
    };
    return kNames;
}

auto command_spec() noexcept -> const CommandSpec & {
    static const CommandSpec kSpec = [] {
        CommandSpec spec;
        spec.name = kCliCommand;
        spec.about = "Create and extract archives";
        spec.description =
            "Create and extract archives. Short commands chain (-an == -a -n); long commands are equivalent. "
            "An action is required; a bare -p prompts without echo.";
        spec.version = version_string();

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
            action_option("convert", '\0', "re-pack one archive into another format"),
            action_option("merge", '\0', "join split volumes (optionally re-split with --volume)"),
        };

        {
            // SPEC.md table 6-1 wants `-?`; declaring the long name makes the built-in
            // `--help` yield, and early_view reuses the framework renderer.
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
        // -f lists only create-capable formats; decode-only containers are accepted
        // on extraction without -f, matching the format registry (01 §2).
        spec.options.push_back(
            enum_option("format", 'f', {"7z", "zip", "tar", "gz", "bz2", "xz", "zst", "lz4", "br", "wim"},
                        "archive type; inferred from the extension when absent"));
        // SPEC.md V1.4: level is -z (the old -l belongs to --list); dict has no short
        // letter (the old -d belongs to --delete).
        spec.options.push_back(int_option("level", 'z', 0, 9, "compression level 0..9"));
        spec.options.push_back(enum_option("preset", '\0', {"fast", "normal", "max"}, "compression level preset"));
        spec.options.push_back(value_option("threads", 'j', "N", "worker threads (default: all cores)"));
        spec.options.push_back(value_option("dict", '\0', "SIZE", "dictionary size, e.g. 16m / 1g"));
        spec.options.push_back(value_option("out", 'o', "DIR", "extraction output directory"));
        {
            OptionSchema password =
                value_option("password", 'p', "PWD", "password; use -p<pwd> or --password <pwd>");
            password.help = "password (beware of shell history leakage); bare -p prompts";
            spec.options.push_back(std::move(password));
            spec.options.push_back(flag_option("password-prompt", '\0', "read the password from the terminal (bare -p)"));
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
        spec.options.push_back(flag_option("sfx", '\0', "append the archive to this executable (unsigned SFX)"));
        spec.options.push_back(value_option("sfx-prompt", '\0', "TEXT", "prompt shown by the SFX before extraction"));
        spec.options.push_back(value_option("sfx-icon", '\0', "PATH", "replace the SFX icon from an .ico file"));
        spec.options.push_back(flag_option("scan", '\0', "scan the archive with Windows Defender before extracting"));
        spec.options.push_back(value_option("scan-command", '\0', "PATH", "scanner executable; default is Windows Defender"));

        {
            // Rule four: `--no-` negation is a declared companion that conflicts with
            // its positive form (the framework has no prefix negation).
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
    return kSpec;
}

}  // namespace az::cli
