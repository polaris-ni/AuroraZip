#pragma once

/// @file az/jobspec.h
/// @brief JobSpec: the single compiled form of user intent for all three front-ends
///        (codespec/DESIGN.md AZ-DES-01, invariant I-2).
///
/// GUI / CLI / Shell build a JobSpec and hand it to the engine through `az_job_execute`;
/// no front-end may reach engine internals directly. The struct is serializable to a
/// flat JSON object so a Shell menu or a second process can replay the exact same task.
/// The one exception is `password`: secrets are carried by `SecureBuffer` and never
/// appear in the document (05 §4, invariant I-4).

#include <memory>
#include <string>
#include <vector>

#include "az/crypto/password.h"
#include "az/error.h"

namespace az {

/// @brief Engine action set, one per CLI action command (SPEC.md §6.1 table 6-1).
enum class AzAction : int {
    Add = 0,      ///< -a / --add
    Update,       ///< -u / --update
    Sync,         ///< -s / --sync
    Delete,       ///< -d / --delete
    Extract,      ///< -x / --extract (keep structure)
    ExtractFlat,  ///< -e / --extract-flat
    List,         ///< -l / --list
    Test,         ///< -t / --test
    Benchmark,    ///< -b / --benchmark
    Checksum,     ///< -c / --checksum
    Info,         ///< -i / --info
    Convert,      ///< --convert (v2): re-pack one source archive into another format
    Merge,        ///< --merge (v2): join split volumes, optionally re-split
};

/// @brief Existing-entry conflict policy (FR-EXT-03).
enum class AzOverwrite : int {
    Ask = 0,      ///< prompt / interactive event
    Skip,         ///< keep the existing file, ignore the new one
    Overwrite,    ///< replace unconditionally
    KeepOld,      ///< write the extracted file under a fresh name
    KeepNewer,    ///< replace only when the source is newer
};

/// @brief Destination layout for extraction (FR-EXT-01/02).
enum class AzExtractMode : int {
    Smart = 0,    ///< single-root archives land directly, multi-root get a wrapper dir
    Here,         ///< current directory
    NamedDir,     ///< a new directory named after the archive
    Flat,         ///< no directory structure
};

/// @brief Exit-code class shared by all three front-ends (SPEC.md table 6-3).
enum class AzExit : int {
    Ok = 0,
    Warning = 1,
    Fatal = 2,
    CommandLine = 7,
    OutOfMemory = 8,
    Cancelled = 255,
};

/// @brief Fully compiled task description.
///
/// Defaults mirror SPEC.md table 4-2 so an empty JobSpec is a valid "balanced" run.
struct JobSpec {
    AzAction action = AzAction::Add;
    std::string archive;                        ///< target archive path
    std::vector<std::string> inputs;            ///< paths / wildcards
    std::string format;                         ///< empty = infer from extension
    int level = 5;                              ///< 0..9
    std::string preset;                         ///< fast | normal | max
    int threads = 0;                            ///< 0 = all physical cores
    std::string dict;                           ///< e.g. "16m", "1g"
    std::string out_dir;                        ///< -o / --out
    bool solid = false;
    bool recursive = false;
    bool assume_yes = false;                    ///< -n / --yes
    bool quiet = false;                         ///< -q
    int verbosity = 0;                          ///< -v occurrences
    AzOverwrite overwrite = AzOverwrite::Ask;
    AzExtractMode extract_mode = AzExtractMode::Smart;
    std::vector<std::string> include_patterns;
    std::vector<std::string> exclude_patterns;
    std::string volume;                         ///< --volume size
    std::string algorithm = "sha256";           ///< --algorithm
    std::string codepage;                       ///< --codepage explicit override
    bool password_prompt = false;               ///< -p with no value
    std::string password_file;                  ///< --password-file
    bool use_stdin = false;
    bool use_stdout = false;
    bool json_output = false;
    std::string progress = "auto";              ///< auto | none | bar
    std::string log_path;
    std::string comment;
    std::string post_action = "none";           ///< none | shutdown | sleep | exit

    /// @brief Secret needed by the task, shared not copied (05 §4, TASK.md T2.3).
    ///
    /// A `shared_ptr` shares the one `SecureBuffer` between the host session and the task;
    /// the bytes are wiped when the last owner drops it. This field is deliberately outside
    /// the JSON schema: `to_json()` never emits it, and `jobspec_from_json()` rejects a
    /// `password` key, so a journal snapshot cannot smuggle a secret. The C ABI hands the
    /// buffer over through `azapi` (TASK.md T3.1), not through the text document.
    std::shared_ptr<SecureBuffer> password;

    /// @brief Action slug, as it appears in JSON and CLI round-trip output.
    /// @return Stable lowercase name.
    [[nodiscard]] static auto action_name(AzAction action) noexcept -> const char *;

    /// @brief Parse an action slug.
    /// @param name Slug produced by action_name().
    /// @param out Action written on success.
    /// @return false when the slug is unknown.
    static auto action_from_name(const std::string &name, AzAction &out) noexcept -> bool;

    /// @brief Overwrite policy slug.
    /// @return Stable lowercase name.
    [[nodiscard]] auto overwrite_name() const noexcept -> const char *;

    /// @brief Extract mode slug.
    /// @return Stable lowercase name.
    [[nodiscard]] auto extract_mode_name() const noexcept -> const char *;

    /// @brief Serialize to the flat `az.jobspec.v1` JSON object.
    /// @return JSON text (keys in declaration order, no trailing whitespace).
    [[nodiscard]] auto to_json() const -> std::string;

    /// @brief Structural checks independent of the file system.
    /// @return Result::success() when the spec is executable in principle.
    [[nodiscard]] auto validate() const -> Result<void>;
};

/// @brief Deserialize a flat `az.jobspec.v1` JSON object.
///
/// Strict: unknown keys are rejected so a newer producer cannot silently drop fields.
/// @param text JSON object text.
/// @return Populated JobSpec, or CliOptionInvalid / JobspecInvalid on malformed input.
[[nodiscard]] auto jobspec_from_json(const std::string &text) -> Result<JobSpec>;

/// @brief Run one JobSpec with empty hooks (no progress, prompts or cancellation).
///
/// Convenience wrapper around `task::run` for callers that do not need events; the C ABI
/// and front-ends use the handle-based path in `az/az_api.h` instead.
/// @param job Compiled task.
/// @param exit_out Exit-code class for the caller to propagate.
/// @return Result from the engine; `exit_out` always carries the exit class.
[[nodiscard]] auto jobspec_run(const JobSpec &job, AzExit &exit_out) -> Result<void>;

}  // namespace az
