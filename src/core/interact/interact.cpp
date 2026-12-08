/// @file src/core/interact/interact.cpp
/// @brief Reverse-interaction gate (AZ-CORE-05, 01 §5).
///
/// The whole mechanism is one condition variable and a list of parked prompts. The
/// design notes that matter:
///  - the prompt is registered *before* the event is published, so a subscriber that
///    answers from inside the callback is not lost in a race;
///  - the event is published with the lock released, so an answering thread never has to
///    wait for the engine thread to finish bookkeeping;
///  - waiters re-resolve their slot by id after every wake-up, because another worker
///    asking concurrently may have moved the vector's storage.

#include "az/interact.h"

#include <algorithm>
#include <string>
#include <utility>

namespace az::interact {
namespace {

/// @brief Compose the default event text; deliberately free of any secret.
/// @param question Prompt being published.
/// @return ASCII-safe description for the dialog/log.
auto default_message(const Question &question) -> std::string {
    switch (question.kind) {
    case Prompt::Password:
        return "entry is encrypted; a password is required";
    case Prompt::Codepage:
        return "entry names are not UTF-8; pick the code page";
    case Prompt::Overwrite:
        return "destination already exists: " + question.target;
    }
    return "decision required";
}

}  // namespace

Gate::Gate(EventStream *events, std::uint64_t task_id, std::chrono::milliseconds timeout)
    : events_(events), task_id_(task_id), timeout_(timeout) {}

auto Gate::event_kind(Prompt kind) noexcept -> AzEventKind {
    switch (kind) {
    case Prompt::Password:
        return AzEventKind::NeedsPassword;
    case Prompt::Codepage:
        return AzEventKind::NeedsCodepage;
    case Prompt::Overwrite:
        return AzEventKind::NeedsOverwrite;
    }
    return AzEventKind::NeedsOverwrite;
}

auto Gate::fits(Prompt prompt, const Answer &answer) noexcept -> bool {
    switch (prompt) {
    case Prompt::Password:
        // A password reply without a buffer is not an answer: the engine will not invent
        // an empty secret, and a plain string is not a password channel (05 §4).
        return answer.kind == AnswerKind::Password && answer.secret != nullptr;
    case Prompt::Codepage:
        return answer.kind == AnswerKind::Codepage;
    case Prompt::Overwrite:
        return answer.kind == AnswerKind::Skip || answer.kind == AnswerKind::Overwrite ||
               answer.kind == AnswerKind::Rename || answer.kind == AnswerKind::KeepNewer;
    }
    return false;
}

auto Gate::find(std::uint64_t id) -> Pending * {
    for (auto &slot : pending_) {
        if (slot.id == id) {
            return &slot;
        }
    }
    return nullptr;
}

auto Gate::ask(const Question &question) -> Reply {
    std::uint64_t id = 0;
    {
        std::unique_lock lock(mutex_);
        if (cancelled_) {
            return Reply{.outcome = Outcome::Cancelled};
        }
        id = next_id_++;
        pending_.push_back(Pending{.id = id, .kind = question.kind});
    }

    if (events_ != nullptr) {
        AzEvent event;
        event.kind = event_kind(question.kind);
        event.task_id = task_id_;
        event.prompt = id;
        event.item = question.item;
        event.code = question.code;
        event.message = question.message.empty() ? default_message(question) : question.message;
        event.target = question.target;
        event.entry_mtime = question.entry_mtime > 0
                                ? static_cast<std::uint64_t>(question.entry_mtime)
                                : 0;
        event.existing_mtime = question.existing_mtime > 0
                                   ? static_cast<std::uint64_t>(question.existing_mtime)
                                   : 0;
        events_->emit(event);
    }

    std::unique_lock lock(mutex_);
    const auto deadline = std::chrono::steady_clock::now() + timeout_;
    bool expired = false;
    for (;;) {
        Pending *slot = find(id);
        if (slot == nullptr) {
            // `dismiss_all` dropped the prompt: the host is gone, so this is an unanswered
            // prompt rather than a cancellation.
            return Reply{.outcome = Outcome::TimedOut};
        }
        if (slot->answered) {
            const Answer answer = slot->answer;
            pending_.erase(std::find_if(pending_.begin(), pending_.end(),
                                        [id](const Pending &item) { return item.id == id; }));
            return Reply{.outcome = Outcome::Answered, .answer = answer};
        }
        if (cancelled_) {
            pending_.erase(std::find_if(pending_.begin(), pending_.end(),
                                        [id](const Pending &item) { return item.id == id; }));
            return Reply{.outcome = Outcome::Cancelled};
        }
        if (expired) {
            pending_.erase(std::find_if(pending_.begin(), pending_.end(),
                                        [id](const Pending &item) { return item.id == id; }));
            return Reply{.outcome = Outcome::TimedOut};
        }
        if (timeout_ == std::chrono::milliseconds{0}) {
            wake_.wait(lock);
        } else if (wake_.wait_until(lock, deadline) == std::cv_status::timeout) {
            // One more trip through the loop so an answer that landed exactly on the
            // deadline still counts; only then does the prompt expire.
            expired = true;
        }
    }
}

auto Gate::answer(const Answer &answer) -> Result<void> {
    std::unique_lock lock(mutex_);
    for (auto &slot : pending_) {
        if (slot.answered) {
            continue;
        }
        if (!fits(slot.kind, answer)) {
            return Result<void>::failure(make_error(AzErrorCode::CliOptionInvalid,
                                                    "interact: this answer does not fit the pending prompt",
                                                    "answer with the kind carried by the Needs* event"));
        }
        slot.answered = true;
        slot.answer = answer;
        wake_.notify_all();
        return Result<void>::success();
    }
    return Result<void>::failure(make_error(AzErrorCode::CliOptionInvalid,
                                            "interact: no prompt is waiting for an answer",
                                            "prompts appear as Needs* events; answer after receiving one"));
}

auto Gate::answer(std::uint64_t id, const Answer &answer) -> Result<void> {
    std::unique_lock lock(mutex_);
    Pending *slot = find(id);
    if (slot == nullptr) {
        return Result<void>::failure(make_error(AzErrorCode::CliOptionInvalid,
                                                "interact: no pending prompt with id " + std::to_string(id),
                                                "use the prompt id from the Needs* event"));
    }
    if (slot->answered) {
        return Result<void>::failure(make_error(AzErrorCode::CliOptionInvalid,
                                                "interact: prompt " + std::to_string(id) + " was already answered",
                                                "each prompt accepts exactly one answer"));
    }
    if (!fits(slot->kind, answer)) {
        return Result<void>::failure(make_error(AzErrorCode::CliOptionInvalid,
                                                "interact: this answer does not fit prompt " + std::to_string(id),
                                                "answer with the kind carried by the Needs* event"));
    }
    slot->answered = true;
    slot->answer = answer;
    wake_.notify_all();
    return Result<void>::success();
}

void Gate::dismiss_all() {
    {
        const std::scoped_lock lock(mutex_);
        pending_.clear();
    }
    wake_.notify_all();
}

void Gate::cancel() {
    {
        const std::scoped_lock lock(mutex_);
        cancelled_ = true;
    }
    wake_.notify_all();
}

auto Gate::pending() const -> std::size_t {
    const std::scoped_lock lock(mutex_);
    return static_cast<std::size_t>(
        std::count_if(pending_.begin(), pending_.end(), [](const Pending &slot) { return !slot.answered; }));
}

auto Gate::pending_ids() const -> std::vector<std::uint64_t> {
    const std::scoped_lock lock(mutex_);
    std::vector<std::uint64_t> ids;
    ids.reserve(pending_.size());
    for (const auto &slot : pending_) {
        if (!slot.answered) {
            ids.push_back(slot.id);
        }
    }
    return ids;
}

auto Gate::cancelled() const -> bool {
    const std::scoped_lock lock(mutex_);
    return cancelled_;
}

}  // namespace az::interact
