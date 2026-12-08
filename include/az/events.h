#pragma once

/// @file az/events.h
/// @brief zipcore -> front-end event stream (codespec/ARCHITECTURE.md §3.1, 01 §5).
///
/// The engine reports progress and interactive prompts by publishing `AzEvent`
/// records onto an `EventStream`. Subscribers run on the emitting engine thread and
/// are responsible for re-dispatching to their own UI queue (invariant I-3); the
/// engine never touches UI state directly.
///
/// Redaction contract (invariant I-4, 05 §4): an event carries no plaintext password.
/// `NeedsPassword`/`NeedsOverwrite` expose the error code, item name and (for a
/// conflict) the destination path and comparison times so the host can render the
/// prompt; the secret itself never enters this stream.

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "az/error.h"

namespace az {

/// @brief Event kinds published by the engine (ARCHITECTURE.md §3.1).
enum class AzEventKind : int {
    Started,        ///< task accepted and running
    Progress,       ///< byte/entry progress tick
    ItemDone,       ///< a single entry finished
    Warning,        ///< non-fatal issue on an entry
    Error,          ///< fatal or per-entry failure
    NeedsPassword,  ///< reverse prompt: task parked on an encrypted entry
    NeedsOverwrite, ///< reverse prompt: task parked on a name conflict
    NeedsCodepage,  ///< reverse prompt: task parked on an ambiguous entry-name code page
    Finished,       ///< task reached a terminal state
    Cancelled,      ///< task cancelled by the user (exit 255)
};

/// @brief Stable slug for an event kind (JSON/CLI/log rendering).
/// @param kind Event kind to name.
/// @return Lowercase kebab-case slug; never null.
const char *to_slug(AzEventKind kind) noexcept;

/// @brief One event record. Plain data, safe to copy onto a UI queue.
struct AzEvent {
    AzEventKind kind = AzEventKind::Started;
    uint64_t task_id = 0;              ///< owning task handle id
    double done = 0.0;                 ///< bytes or entries completed
    double total = 0.0;                ///< denominator; <= 0 means unknown
    std::string item;                  ///< UTF-8 entry/path context (never a password)
    AzErrorCode code = AzErrorCode::Unknown;  ///< meaningful for Warning/Error/Needs*
    std::string message;               ///< optional human detail, ASCII-safe source text
    std::uint64_t prompt = 0;          ///< Needs* prompt id to answer; 0 for other kinds
    std::string target;                ///< NeedsOverwrite destination path; empty otherwise
    std::uint64_t entry_mtime = 0;     ///< NeedsOverwrite archive entry time (Unix seconds)
    std::uint64_t existing_mtime = 0;  ///< NeedsOverwrite destination time (Unix seconds)
};

/// @brief Subscriber callback; invoked on the engine thread that emitted the event.
using AzSubscriber = std::function<void(const AzEvent &)>;

/// @brief Multi-subscriber publish channel, one per running task.
///
/// Thread-safe: engine worker threads publish while front-ends add/drop subscriptions.
/// A `Subscription` unregisters on destruction (ARCHITECTURE.md §2.1), so a front-end
/// tearing down its view stops receiving events without leaking dangling callbacks.
class EventStream {
  public:
    class State;
    friend class Subscription;

    /// @brief RAII handle that unsubscribes when it goes out of scope.
    class Subscription {
      public:
        /// @brief The stream creates handles; a nested class does not expose its
        ///        private members to the enclosing class without this grant.
        friend class EventStream;

        Subscription() = default;
        ~Subscription();
        Subscription(Subscription &&other) noexcept;
        auto operator=(Subscription &&other) noexcept -> Subscription &;
        Subscription(const Subscription &) = delete;
        auto operator=(const Subscription &) -> Subscription & = delete;

        /// @brief Drop the subscription early (no-op if already dropped).
        void unsubscribe();

        /// @brief Whether the callback is still registered.
        /// @return true while attached to a live stream.
        [[nodiscard]] auto valid() const noexcept -> bool { return state_ != nullptr && token_ != 0; }

      private:
        Subscription(std::shared_ptr<State> state, uint64_t token);
        std::shared_ptr<State> state_;
        uint64_t token_ = 0;
    };

    EventStream();

    /// @brief Register a callback for every subsequent event.
    /// @param fn Callback; must not block the engine thread (re-dispatch instead).
    /// @return Handle whose lifetime controls the subscription.
    [[nodiscard]] auto subscribe(AzSubscriber fn) -> Subscription;

    /// @brief Publish an event to all current subscribers.
    ///
    /// Snapshots the subscriber list, then invokes callbacks outside the lock so a
    /// callback may safely (un)subscribe or emit again. A throwing callback is
    /// isolated: the engine logs it and continues delivering to the rest.
    /// @param event Record to fan out.
    void emit(const AzEvent &event);

    /// @brief Number of live subscribers.
    /// @return Current count (diagnostics/tests).
    [[nodiscard]] auto subscriber_count() const -> std::size_t;

    /// @brief Shared registry so a Subscription can outlive the stream reference it
    ///        was created from without holding a raw pointer to it.
    class State {
      public:
        std::size_t add(AzSubscriber fn);
        void drop(std::size_t token);
        std::vector<std::pair<std::size_t, AzSubscriber>> snapshot() const;

      private:
        mutable std::mutex mutex_;
        std::vector<std::pair<std::size_t, AzSubscriber>> subs_;
        std::size_t next_token_ = 1;
    };

  private:
    std::shared_ptr<State> state_;
};

}  // namespace az
