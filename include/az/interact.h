#pragma once

/// @file az/interact.h
/// @brief Reverse-interaction gate: NeedsPassword / NeedsOverwrite / NeedsCodepage
///        (AZ-CORE-05, codespec/specification/01-zipcore.md §5, ARCHITECTURE.md §3.1).
///
/// The engine never owns a dialog. When a decision is needed it publishes a `Needs*`
/// event carrying a prompt id, then parks the worker that reached the entry. Everything
/// else keeps running: the prompt blocks one task, not the process, and it is answered
/// from whatever thread the front-end chooses.
///
/// Three rules shape this API:
///  - **One gate per task.** A gate is the answer channel for exactly one `task_id`; the
///    GUI creates one, answers prompts from its UI thread, and drops it with the task.
///  - **The host owns the timeout.** A gate built with a zero timeout waits indefinitely
///    (an interactive GUI). A gate built with a deadline is an unattended host: when the
///    deadline passes the prompt returns `Outcome::TimedOut` and the layer that asked
///    applies its documented fallback — skip a conflict, keep the best code page guess,
///    fail one encrypted entry — while the run keeps going. Nothing here invents a
///    default answer, because the right default differs per prompt.
///  - **No secret ever enters the event stream** (invariant I-4, 05 §4). The password is
///    only carried in `Answer::secret` -- a `SecureBuffer` reference, never text -- while
///    the event exposes the entry name and the error code, which is all a dialog needs to
///    pick its wording. The gate stores whatever pointer the host handed over; it never
///    copies the bytes.
///
/// Cancellation: a parked prompt must not outlive a cancel. `Control` wakes the gate (the
/// extraction layer registers the waker), `Gate::cancel` is sticky, and every waiter
/// returns `Outcome::Cancelled` at once, so FR-EXT-05's one-second budget holds even while
/// the task is waiting for a human.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "az/crypto/password.h"
#include "az/error.h"
#include "az/events.h"

namespace az::interact {

/// @brief What the engine is waiting for.
enum class Prompt : std::uint8_t {
    Password = 0,  ///< an encrypted entry needs a password (FR-EXT-09)
    Overwrite,     ///< a destination path already exists (FR-EXT-03)
    Codepage,      ///< entry names decoded below the confidence threshold (FR-EXT-04)
};

/// @brief What the host answered. The set is deliberately flat so the C ABI can pass it
///        as one integer; `Password` and `Codepage` carry their value in the payload.
enum class AnswerKind : int {
    Password = 0,  ///< payload = the secret (UTF-8)
    Skip = 1,      ///< keep the file already on disk
    Overwrite = 2, ///< replace it
    Rename = 3,    ///< write the new bytes under `name (n).ext`
    KeepNewer = 4, ///< replace only when the entry is newer
    Codepage = 5,  ///< payload = code page number or slug ("936", "gbk")
};

/// @brief How the exchange ended.
enum class Outcome : std::uint8_t {
    Answered = 0,  ///< the host replied
    TimedOut,      ///< nobody replied within the host's deadline; caller applies fallback
    Cancelled,     ///< the task was cancelled while parked
};

/// @brief One question, carrying everything a dialog needs to render itself.
///
/// Fields not relevant to `kind` stay at their default. The engine fills timestamps for
/// overwrite prompts so a UI can offer "keep the newer file" without a second stat.
struct Question {
    Prompt kind = Prompt::Overwrite;
    std::string item;                        ///< entry name or archive path (UTF-8)
    std::string target;                      ///< resolved destination (overwrite only)
    std::uint64_t entry_mtime = 0;           ///< Unix seconds, 0 when the container has none
    std::uint64_t existing_mtime = 0;        ///< Unix seconds, 0 when the target has none
    unsigned suggested_codepage = 0;         ///< best guess (codepage only)
    double confidence = 0.0;                 ///< best guess score, 0..1 (codepage only)
    AzErrorCode code = AzErrorCode::Unknown; ///< error class the dialog should reflect
    std::string message;                     ///< ASCII-safe detail; never a secret
};

/// @brief One reply. `payload` and `secret` belong to the consumer of the prompt.
///
/// A `Password` reply must carry `secret`; a plain string is not an acceptable password
/// channel (05 §4, I-4). `Codepage` keeps using `payload` because a code page number is
/// not a secret.
struct Answer {
    AnswerKind kind = AnswerKind::Skip;
    std::string payload;                    ///< code page text for `Codepage`; empty otherwise
    std::shared_ptr<SecureBuffer> secret;   ///< password buffer for `Password`; null otherwise
    bool apply_to_all = false;              ///< remember this reply for the rest of the task
};

/// @brief Result of one parked exchange.
struct Reply {
    Outcome outcome = Outcome::TimedOut;
    Answer answer;

    /// @brief Whether the host actually replied.
    /// @return true for `Outcome::Answered`.
    [[nodiscard]] auto answered() const noexcept -> bool { return outcome == Outcome::Answered; }
};

/// @brief Per-task reverse-interaction channel (engine side publishes, host side replies).
///
/// Thread-safe. `ask` is called from the engine worker; `answer`, `dismiss_all` and
/// `cancel` are called from the host. The gate owns no thread and no timer: a deadline is
/// implemented with the waiting thread's own condition variable.
class Gate {
  public:
    /// @brief Build a gate for one task.
    /// @param events Event stream to publish `Needs*` events on; may be null (headless).
    /// @param task_id Owner id stamped onto every event.
    /// @param timeout Deadline for one prompt; zero waits indefinitely (interactive host).
    explicit Gate(EventStream *events = nullptr, std::uint64_t task_id = 0,
                  std::chrono::milliseconds timeout = std::chrono::milliseconds{0});

    Gate(const Gate &) = delete;
    auto operator=(const Gate &) -> Gate & = delete;
    Gate(Gate &&) = delete;
    auto operator=(Gate &&) -> Gate & = delete;
    ~Gate() = default;

    /// @brief Publish the prompt and park until it is answered, dismissed or cancelled.
    ///
    /// Emits the matching `Needs*` event (with the prompt id) before waiting, so a
    /// subscriber may answer from inside the callback; the answer is then seen at once.
    /// @param question What is being asked.
    /// @return Answered with the host's reply, TimedOut, or Cancelled.
    [[nodiscard]] auto ask(const Question &question) -> Reply;

    /// @brief Reply to the oldest unanswered prompt.
    /// @param answer Host reply; its kind must fit the pending prompt.
    /// @return Failure with CliOptionInvalid when no prompt is pending or the kind does
    ///         not match.
    [[nodiscard]] auto answer(const Answer &answer) -> Result<void>;

    /// @brief Reply to one specific prompt (the id came in the event).
    /// @param id Prompt id from `AzEvent::prompt`.
    /// @param answer Host reply.
    /// @return Failure with CliOptionInvalid when the id is unknown or the kind mismatches.
    [[nodiscard]] auto answer(std::uint64_t id, const Answer &answer) -> Result<void>;

    /// @brief Drop every unanswered prompt; waiters observe TimedOut.
    ///
    /// Used when the front-end goes away: the task continues on its documented fallbacks
    /// instead of hanging on a dialog nobody will ever see.
    void dismiss_all();

    /// @brief Cancel the gate: every waiter returns Cancelled and later asks fail fast.
    void cancel();

    /// @brief Number of prompts waiting for an answer.
    /// @return Count (diagnostics and tests).
    [[nodiscard]] auto pending() const -> std::size_t;

    /// @brief Ids of the prompts waiting for an answer, oldest first.
    /// @return Id list (diagnostics and tests).
    [[nodiscard]] auto pending_ids() const -> std::vector<std::uint64_t>;

    /// @brief Whether `cancel()` was called.
    /// @return true once the gate is cancelled.
    [[nodiscard]] auto cancelled() const -> bool;

  private:
    /// @brief One outstanding prompt.
    struct Pending {
        std::uint64_t id = 0;
        Prompt kind = Prompt::Overwrite;
        bool answered = false;
        Answer answer;
    };

    /// @brief Find one pending prompt by id.
    /// @param id Prompt id.
    /// @return Pointer into `pending_`, or null when it is gone.
    auto find(std::uint64_t id) -> Pending *;

    /// @brief Map a prompt kind onto the event kind it publishes.
    /// @param kind Prompt kind.
    /// @return Event kind.
    static auto event_kind(Prompt kind) noexcept -> AzEventKind;

    /// @brief Whether `answer.kind` can reply to `prompt`.
    /// @param prompt Pending prompt kind.
    /// @param answer Host reply.
    /// @return true when the pair is meaningful.
    static auto fits(Prompt prompt, const Answer &answer) noexcept -> bool;

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::vector<Pending> pending_;
    std::uint64_t next_id_ = 1;
    bool cancelled_ = false;
    EventStream *events_ = nullptr;
    std::uint64_t task_id_ = 0;
    std::chrono::milliseconds timeout_{0};
};

}  // namespace az::interact
