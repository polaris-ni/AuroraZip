/// @file src/core/events.cpp
/// @brief Event stream publish channel (codespec/ARCHITECTURE.md §3.1).

#include "az/events.h"

#include <utility>

namespace az {

auto to_slug(AzEventKind kind) noexcept -> const char * {
    switch (kind) {
    case AzEventKind::Started:
        return "started";
    case AzEventKind::Progress:
        return "progress";
    case AzEventKind::ItemDone:
        return "item-done";
    case AzEventKind::Warning:
        return "warning";
    case AzEventKind::Error:
        return "error";
    case AzEventKind::NeedsPassword:
        return "needs-password";
    case AzEventKind::NeedsOverwrite:
        return "needs-overwrite";
    case AzEventKind::NeedsCodepage:
        return "needs-codepage";
    case AzEventKind::Finished:
        return "finished";
    case AzEventKind::Cancelled:
        return "cancelled";
    }
    return "unknown";
}

auto EventStream::State::add(AzSubscriber fn) -> std::size_t {
    const std::scoped_lock lock(mutex_);
    const std::size_t token = next_token_++;
    subs_.emplace_back(token, std::move(fn));
    return token;
}

void EventStream::State::drop(std::size_t token) {
    const std::scoped_lock lock(mutex_);
    for (auto it = subs_.begin(); it != subs_.end(); ++it) {
        if (it->first == token) {
            subs_.erase(it);
            return;
        }
    }
}

auto EventStream::State::snapshot() const -> std::vector<std::pair<std::size_t, AzSubscriber>> {
    const std::scoped_lock lock(mutex_);
    return subs_;
}

EventStream::EventStream() : state_(std::make_shared<State>()) {}

auto EventStream::subscribe(AzSubscriber fn) -> Subscription {
    return Subscription{state_, state_->add(std::move(fn))};
}

void EventStream::emit(const AzEvent &event) {
    // Deliver against a snapshot taken outside the lock: a callback may safely
    // unsubscribe, subscribe, or re-emit without deadlocking the engine thread.
    for (const auto &entry : state_->snapshot()) {
        entry.second(event);
    }
}

auto EventStream::subscriber_count() const -> std::size_t { return state_->snapshot().size(); }

EventStream::Subscription::Subscription(std::shared_ptr<State> state, uint64_t token)
    : state_(std::move(state)), token_(token) {}

EventStream::Subscription::~Subscription() { unsubscribe(); }

EventStream::Subscription::Subscription(Subscription &&other) noexcept
    : state_(std::move(other.state_)), token_(other.token_) {
    other.token_ = 0;
}

auto EventStream::Subscription::operator=(Subscription &&other) noexcept -> Subscription & {
    if (this != &other) {
        unsubscribe();
        state_ = std::move(other.state_);
        token_ = other.token_;
        other.token_ = 0;
    }
    return *this;
}

void EventStream::Subscription::unsubscribe() {
    if (state_ != nullptr && token_ != 0) {
        state_->drop(token_);
        token_ = 0;
    }
}

}  // namespace az
