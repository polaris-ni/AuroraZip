#include "rules.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <optional>

namespace {

using aurora::cli::Arity;
using aurora::cli::CommandSpec;
using aurora::cli::OptionSchema;
using aurora::cli::ValueKind;

auto find_short(const CommandSpec &spec, char short_name) -> const OptionSchema * {
    for (const auto &option : spec.options) {
        if (option.short_name == short_name) {
            return &option;
        }
    }
    return nullptr;
}

auto find_long(const CommandSpec &spec, std::string_view name) -> const OptionSchema * {
    for (const auto &option : spec.options) {
        if (option.long_name == name) {
            return &option;
        }
    }
    return nullptr;
}

auto is_action(const CommandSpec &spec, char short_name) -> bool {
    const auto *option = find_short(spec, short_name);
    return option != nullptr && option->group == "Actions";
}

/// @brief Repeatable by design: counted verbosity and list options.
auto is_repeatable(const OptionSchema &option) -> bool {
    return option.long_name == "verbose" || option.long_name == "include" || option.long_name == "exclude" ||
           option.arity.max == Arity::AURORA_UNBOUNDED || option.arity.max > 1;
}

auto is_complete_integer(std::string_view text) -> bool {
    if (text.empty()) {
        return false;
    }
    std::size_t i = (text.front() == '-' || text.front() == '+') ? 1 : 0;
    if (i == text.size()) {
        return false;
    }
    for (; i < text.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(text[i]))) {
            return false;
        }
    }
    return true;
}

struct Event {
    const OptionSchema *option = nullptr;  // nullptr = opaque token group
    std::vector<std::string> tokens;
};

auto all_short_known(const CommandSpec &spec, std::string_view token) -> bool {
    for (std::size_t i = 1; i < token.size(); ++i) {
        if (find_short(spec, token[i]) == nullptr) {
            return false;
        }
    }
    return true;
}

/// @brief Expand argv into option events, values attached to their option.
/// @param spec Declaration table.
/// @param argc Argument count including argv[0].
/// @param argv Raw vector.
/// @return Events in original order; `--` keeps the rest as one opaque group.
auto scan_events(const CommandSpec &spec, int argc, const char *const *argv) -> std::vector<Event> {
    std::vector<Event> events;
    for (int i = 1; i < argc; ++i) {
        const std::string token = argv[i] != nullptr ? argv[i] : "";
        if (token == "--") {
            Event rest;
            for (int j = i; j < argc; ++j) {
                rest.tokens.emplace_back(argv[j] != nullptr ? argv[j] : "");
            }
            events.push_back(std::move(rest));
            break;
        }
        if (token.size() < 2 || token[0] != '-') {
            events.push_back(Event{.tokens = {token}});
            continue;
        }
        if (token[1] == '-') {
            const std::size_t eq = token.find('=');
            const std::string_view name = std::string_view{token}.substr(2, eq == std::string::npos ? std::string::npos : eq - 2);
            const OptionSchema *option = find_long(spec, name);
            if (option == nullptr) {
                events.push_back(Event{.tokens = {token}});
                continue;
            }
            Event event{.option = option, .tokens = {token}};
            if (eq == std::string::npos && option->kind != ValueKind::Bool && option->arity.min > 0 &&
                i + 1 < argc) {
                event.tokens.emplace_back(argv[++i] != nullptr ? argv[i] : "");
            }
            events.push_back(std::move(event));
            continue;
        }

        // Short group: expand into individual options so duplicates can be dropped.
        if (!all_short_known(spec, token)) {
            events.push_back(Event{.tokens = {token}});
            continue;
        }
        for (std::size_t pos = 1; pos < token.size(); ++pos) {
            const OptionSchema *option = find_short(spec, token[pos]);
            Event event{.option = option, .tokens = {"-" + std::string(1, token[pos])}};
            if (option->long_name == "password" && pos + 1 == token.size()) {
                // Bare `-p` never consumes the next token (it might be the archive):
                // rewrite it to the long-only prompt flag.
                event.option = find_long(spec, "password-prompt");
                event.tokens = {"--password-prompt"};
                events.push_back(std::move(event));
                break;
            }
            if (option->kind != ValueKind::Bool) {
                const std::string tail = token.substr(pos + 1);
                if (!tail.empty()) {
                    event.tokens.emplace_back(tail);
                } else if (option->arity.min > 0 && i + 1 < argc) {
                    event.tokens.emplace_back(argv[++i] != nullptr ? argv[i] : "");
                }
                events.push_back(std::move(event));
                break;
            }
            events.push_back(std::move(event));
        }
    }
    return events;
}

}  // namespace

auto az::cli::short_group_error(const CommandSpec &spec, int argc, const char *const *argv) -> std::string {
    for (int i = 1; i < argc; ++i) {
        const std::string_view token = argv[i] != nullptr ? argv[i] : "";
        if (token.size() < 3 || token[0] != '-' || token[1] == '-') {
            continue;  // a lone `-`, a long option or a positional is not a group
        }
        const auto *first = find_short(spec, token[1]);
        if (first == nullptr || first->kind != ValueKind::Bool) {
            continue;  // unknown (parser reports) or an attached value option
        }
        if (is_action(spec, token[1])) {
            continue;
        }
        const bool repeated_same = std::all_of(token.begin() + 2, token.end(),
                                               [&](char c) { return c == token[1]; });
        if (repeated_same) {
            continue;  // `-vv` / `-qq`: one flag repeated, not a mixed group
        }
        return std::string{"short group '"} + std::string{token} +
               "' must start with an action command (-a/-u/-s/-d/-x/-e/-l/-t/-b/-c/-i/-?)";
    }
    return {};
}

auto az::cli::attached_value_error(const CommandSpec &spec, std::string_view token) -> std::string {
    if (token.size() < 2 || token[0] != '-' || token[1] == '-') {
        return {};
    }
    const auto *first = find_short(spec, token[1]);
    if (first == nullptr) {
        return {};
    }

    // A value option may lead (`-z5`, `-psecret`); its tail must convert cleanly.
    if (first->kind == ValueKind::Int && token.size() > 2) {
        if (!is_complete_integer(token.substr(2))) {
            return std::string{"attached value '"} + std::string{token.substr(2)} + "' for '-" +
                   std::string(1, token[1]) + "' must be a complete integer; the value option ends the group";
        }
        return {};
    }
    if (first->kind != ValueKind::Bool) {
        return {};
    }

    // In a boolean group the first value-taking option must swallow the whole tail.
    for (std::size_t i = 1; i < token.size(); ++i) {
        const auto *option = find_short(spec, token[i]);
        if (option == nullptr) {
            return {};
        }
        if (option->kind == ValueKind::Bool) {
            continue;
        }
        if (i + 1 < token.size() && option->kind == ValueKind::Int &&
            !is_complete_integer(token.substr(i + 1))) {
            return std::string{"attached value '"} + std::string{token.substr(i + 1)} + "' for '-" +
                   std::string(1, token[i]) + "' must be a complete integer; the value option ends the group";
        }
        return {};
    }
    return {};
}

auto az::cli::normalize_last_wins(const CommandSpec &spec, int argc, const char *const *argv)
    -> std::vector<std::string> {
    auto events = scan_events(spec, argc, argv);
    std::vector<std::pair<std::string, std::size_t>> last_seen;  // option name -> event index

    for (auto &event : events) {
        if (event.option == nullptr || is_repeatable(*event.option)) {
            continue;
        }
        const std::size_t index = static_cast<std::size_t>(&event - events.data());
        const auto found = std::find_if(last_seen.begin(), last_seen.end(),
                                        [&](const auto &entry) { return entry.first == event.option->long_name; });
        if (found != last_seen.end()) {
            events[found->second].tokens.clear();  // a later occurrence overrides this one
            found->second = index;
        } else {
            last_seen.emplace_back(event.option->long_name, index);
        }
    }

    std::vector<std::string> tokens;
    for (const auto &event : events) {
        tokens.insert(tokens.end(), event.tokens.begin(), event.tokens.end());
    }
    return tokens;
}

auto az::cli::last_wins_warnings(const CommandSpec &spec, int argc, const char *const *argv)
    -> std::vector<std::string> {
    const auto events = scan_events(spec, argc, argv);
    std::vector<std::string> warnings;
    for (const auto &option : spec.options) {
        if (is_repeatable(option)) {
            continue;
        }
        const int occurrences = static_cast<int>(
            std::count_if(events.begin(), events.end(),
                          [&](const Event &event) { return event.option != nullptr &&
                                                    event.option->long_name == option.long_name; }));
        if (occurrences > 1) {
            warnings.push_back("option '--" + option.long_name + "' was given " + std::to_string(occurrences) +
                               " times; the last value wins");
        }
    }
    return warnings;
}
