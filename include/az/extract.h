#pragma once

/// @file az/extract.h
/// @brief Extraction side (FR-EXT-01/02/03/05/07, 01 §4): layout, conflicts, control.
///
/// Three decisions live here, all of them made before or between entries so the reader
/// stays a pure entry source:
///  - **Smart layout** (FR-EXT-01): one root directory lands directly in the target;
///    anything else gets an `<archive stem>/` wrapper so a multi-root archive does not
///    scatter files over the destination. Deciding needs the entry names only, never
///    payload bytes, so the cost is O(entries).
///  - **Conflict policy machine** (FR-EXT-03): ask / skip / overwrite / rename /
///    keep-newer, with a session-wide "apply to all" answer. `ask` is resolved by the
///    caller through the NeedsOverwrite event; a null asker means nobody can answer, and
///    the engine then skips with a warning instead of blocking (01 §5).
///  - **Pause / cancel state machine** (FR-EXT-05): `Running <-> Paused -> Cancelling ->
///    Cancelled`, checked at every I/O block boundary so a cancel is observed within the
///    block-read budget (64 KiB blocks, well inside the 1 s requirement).
///
/// **Best-effort recovery** (FR-EXT-07): a damaged entry fails on its own. Its error goes
/// into `Report::failures`, a half-written output file is removed, and extraction moves on
/// to the next entry. The archive-level rebuild path for a lost zip index belongs to the
/// repair tool (TASK.md T1.15, FR-TOOL-04); this layer reports honestly when the reader
/// cannot even list, rather than pretending to recover names it never saw.
///
/// Path safety: every entry name passes a local sanitiser (`/` separators, relative, no
/// `..`, no drive letter) and the resolved target must stay under the extraction root.
/// TASK.md T2.2 will centralise the sanitiser; until then extraction must not be the
/// layer that trusts archive content (invariant I-5).

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "az/crypto/password.h"
#include "az/error.h"
#include "az/events.h"
#include "az/format/archive.h"
#include "az/format/format.h"
#include "az/interact.h"
#include "az/security/risky.h"

namespace az::extract {

/// @brief Destination layout (mirrors `AzExtractMode` in az/jobspec.h).
enum class Mode : std::uint8_t {
    Smart = 0,  ///< single root directory lands directly; otherwise wrap in `<stem>/`
    Here,       ///< current directory, entry structure preserved
    NamedDir,   ///< always wrap in `<stem>/`
    Flat,       ///< strip directories; same-named entries fall through to the policy
};

/// @brief Existing-target policy (mirrors `AzOverwrite` in az/jobspec.h).
enum class Policy : std::uint8_t {
    Ask = 0,   ///< resolve through `Options::ask` (NeedsOverwrite)
    Skip,      ///< keep the file already on disk
    Overwrite, ///< replace it
    Rename,    ///< write the new bytes as `name (2).ext`
    KeepNewer, ///< replace only when the entry is newer than the file on disk
};

/// @brief Task state machine shared by extraction and the task layer (FR-EXT-05).
///
/// `Paused` is a wait state: the worker parks on the condition variable at the next block
/// boundary, so no byte is lost and no block is re-read. `Cancelling` is a request; the
/// worker acknowledges by moving to `Cancelled`, which is what a UI can observe to know
/// the task really stopped instead of merely being asked to.
class Control {
  public:
    /// @brief Observable states of one task.
    enum class State : std::uint8_t {
        Running = 0,
        Paused,
        Cancelling,
        Cancelled,
    };

    Control() = default;
    Control(const Control &) = delete;
    auto operator=(const Control &) -> Control & = delete;
    Control(Control &&) = delete;
    auto operator=(Control &&) -> Control & = delete;
    ~Control() = default;

    /// @brief Park the worker at its next block boundary.
    void pause();

    /// @brief Leave the paused state; no-op when not paused.
    void resume();

    /// @brief Ask the worker to stop; also wakes a paused worker.
    void cancel();

    /// @brief Current state.
    /// @return State value.
    [[nodiscard]] auto state() const -> State;

    /// @brief Current state under the blocked/cancelled predicate.
    /// @return true once the worker acknowledged a cancel.
    [[nodiscard]] auto is_cancelled() const -> bool;

    /// @brief Block boundary check: wait out a pause, then honour a cancel.
    /// @return Success when the worker may continue, CancelledByUser when it must stop.
    [[nodiscard]] auto checkpoint() -> Result<void>;

    /// @brief Register a hook invoked whenever the state changes (pause/resume/cancel).
    ///
    /// Runs outside the control's lock and must not block. A task uses it to wake threads
    /// that are parked somewhere other than `checkpoint()` -- a reverse-interaction prompt
    /// is the case that matters (01 §5): cancel must reach a task waiting for a human.
    /// @param waker Callback; an empty function removes the hook.
    void set_waker(std::function<void()> waker);

  private:
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    State state_ = State::Running;
    std::function<void()> waker_;
};

/// @brief One same-name conflict handed to the asker.
struct Conflict {
    std::string entry;              ///< entry name inside the archive (UTF-8)
    std::string target;             ///< resolved destination path (UTF-8)
    std::uint64_t entry_mtime = 0;  ///< Unix seconds; 0 when the container carries none
    std::uint64_t existing_mtime = 0;
};

/// @brief The answer to one conflict.
struct Answer {
    Policy policy = Policy::Skip;  ///< what to do with this entry
    bool apply_to_all = false;     ///< remember this answer for the rest of the task
};

/// @brief Reverse-interaction callback (NeedsOverwrite).
///
/// Runs on the engine thread that is extracting, must not block on the UI thread, and
/// must return an answer: the engine cannot continue without one (01 §5).
using Asker = std::function<auto(const Conflict &) -> Answer>;

/// @brief Caller-side extraction settings.
struct Options {
    Mode mode = Mode::Smart;             ///< layout
    Policy policy = Policy::Ask;         ///< conflict policy
    std::string out_dir;                 ///< "" = the archive's own directory
    Asker ask;                           ///< synchronous host: answers on the spot
    interact::Gate *gate = nullptr;      ///< asynchronous host: parks the task (01 §5)
    PasswordRef password = nullptr;      ///< entry decryption (T2.1 fills this in)
    unsigned codepage = 0;               ///< `--codepage`; 0 = resolve per archive (01 §7)
    /// @brief Restrict the run to a set of entry names (empty = every entry).
    ///
    /// A directory entry selects its whole subtree (a name matches itself and its
    /// `name/...` descendants), because a host that drags a folder out of the listing
    /// means the folder's contents, not the empty directory record. The GUI drag-out
    /// path materialises exactly the dragged rows through this filter (03-gui.md §4);
    /// the filter runs before layout planning, so a one-entry selection behaves like a
    /// one-entry archive.
    std::vector<std::string> selection;

    /// @brief Risky-entry scan for this run (FR-SEC-08, 05 §5); null = no scan.
    ///
    /// The engine only reports: it emits one `Warning` with `AzErrorCode::RiskyEntry`
    /// per flagged entry and lists them in `Report::risky`. Whether the run then
    /// continues or drops those entries is the policy's own `skip` flag, set by the
    /// host after the user answers the pre-extract dialog.
    const security::RiskyPolicy *risky = nullptr;
};

/// @brief A whole extraction request.
struct Request {
    std::string archive;                    ///< archive path (UTF-8)
    format::Format format = format::Format::Unknown;  ///< Unknown = probe the bytes
    Options options;                        ///< layout / policy / password
    Control *control = nullptr;             ///< optional pause/cancel handle
    EventStream *events = nullptr;          ///< optional progress/prompt stream
    std::uint64_t task_id = 0;              ///< used as the event owner id
};

/// @brief One entry that could not be extracted.
struct Failure {
    std::string entry;                      ///< entry name as it appeared in the archive
    AzErrorCode code = AzErrorCode::Unknown;
    std::string message;                    ///< ASCII-safe source text
};

/// @brief Extraction outcome; also the data source for the CLI/GUI summary.
struct Report {
    std::string root;                       ///< directory everything was written under
    std::uint64_t extracted = 0;            ///< entries written (files, dirs, links)
    std::uint64_t skipped = 0;              ///< entries the policy left alone
    std::uint64_t replaced = 0;             ///< entries that overwrote an existing target
    std::uint64_t renamed = 0;              ///< entries written under a fresh ` (n)` name
    std::uint64_t failed = 0;               ///< entries isolated by best-effort recovery
    std::uint64_t bytes_written = 0;        ///< plaintext bytes flushed to disk
    std::vector<Failure> failures;          ///< per-entry errors, empty when clean
    bool cancelled = false;                 ///< the control asked to stop and was obeyed
    std::vector<std::string> risky;         ///< entries flagged by the risky-entry scan
    std::uint64_t risky_skipped = 0;        ///< flagged entries dropped by `RiskyPolicy::skip`
    unsigned name_codepage = 65001;         ///< code page the names were decoded from
    double name_confidence = 1.0;           ///< detection confidence, 0..1
    bool name_ambiguous = false;            ///< confidence < 0.85: the UI should offer a choice

    /// @brief Whether any entry failed (drives the warning exit class, exit 1).
    /// @return true when `failures` is non-empty.
    [[nodiscard]] auto partial() const -> bool { return !failures.empty(); }
};

/// @brief Decide the wrapper prefix for a layout mode.
///
/// `Smart` counts the root components: exactly one root that is a directory entry lands
/// directly (the root's own name is kept, so `pkg/a` becomes `<out>/pkg/a`), anything else
/// -- several roots, or a single root file -- goes under `<archive stem>/`. `Here` never
/// wraps, `NamedDir` always does, `Flat` reports an empty prefix and the caller strips
/// directories per entry.
///
/// @param entries Archive listing.
/// @param mode Layout mode.
/// @param archive Archive path (only its stem is used).
/// @return Prefix ending in '/' when a wrapper applies, otherwise empty.
[[nodiscard]] auto plan_prefix(const std::vector<format::EntryInfo> &entries, Mode mode, const std::string &archive)
    -> std::string;

/// @brief Build the n-th alternative name for a conflicting entry.
///
/// `candidate("dir/a.txt", 2)` is `dir/a (2).txt`; the extension is the last one, so
/// `a.tar.gz` becomes `a.tar (2).gz`. Use with `attempt` starting at 2.
///
/// @param name Original relative entry name ('/' separated).
/// @param attempt Ordinal starting at 2.
/// @return Renamed relative path.
[[nodiscard]] auto rename_candidate(const std::string &name, unsigned attempt) -> std::string;

/// @brief Extract one archive.
///
/// Opens the archive through the registry, plans the layout, then walks the entries:
/// directories are created, files stream through a 64 KiB buffer with a checkpoint after
/// every block, symlinks are created when the platform allows it. A per-entry failure is
/// recorded and does not abort the task; a cancellation stops it cleanly and is reported
/// through `Report::cancelled` rather than as an error.
///
/// @param request Archive, layout, policy, optional control/events.
/// @return Report on success (possibly `partial()`), or FormatUnsupported / FormatCorrupt
///         when the archive as a whole cannot be read.
[[nodiscard]] auto run(const Request &request) -> Result<Report>;

}  // namespace az::extract
