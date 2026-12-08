/// @file src/cli/env_options.cpp
/// @brief Shell-like `AURORAZIP_OPTIONS` tokenizer and policy guard (FR-CLI-10).

#include "env_options.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

#include "spec.h"

namespace az::cli {
namespace {

enum class Quote { None, Single, Double };

auto is_space(char ch) -> bool {
    return std::isspace(static_cast<unsigned char>(ch)) != 0;
}

/// @brief Short letters that select an action, including the `-?` help early view.
auto action_shorts() -> const std::vector<char> & {
    static const std::vector<char> shorts = [] {
        std::vector<char> out;
        const auto &actions = action_names();
        for (const auto &option : command_spec().options) {
            const bool is_action = std::find(actions.begin(), actions.end(), option.long_name) != actions.end();
            if (is_action && option.short_name != '\0') {
                out.push_back(option.short_name);
            }
        }
        out.push_back('?');
        out.push_back('V');
        return out;
    }();
    return shorts;
}

auto is_action_long(std::string_view name) -> bool {
    const auto &actions = action_names();
    return std::any_of(actions.begin(), actions.end(),
                       [name](std::string_view action) { return action == name; }) ||
           name == "help";
}

auto is_action_short(char letter) -> bool {
    const auto &shorts = action_shorts();
    return std::find(shorts.begin(), shorts.end(), letter) != shorts.end();
}

auto find_long(std::string_view name) -> const aurora::cli::OptionSchema * {
    for (const auto &option : command_spec().options) {
        if (option.long_name == name) {
            return &option;
        }
    }
    return nullptr;
}

auto find_short(char letter) -> const aurora::cli::OptionSchema * {
    for (const auto &option : command_spec().options) {
        if (option.short_name == letter) {
            return &option;
        }
    }
    return nullptr;
}

/// @brief Skip the separate values of an option, using its declared maximum arity.
auto skip_values(const std::vector<std::string> &tokens, std::size_t index,
                 const aurora::cli::OptionSchema &option) -> std::size_t {
    if (option.arity.min <= 0) {
        return index;
    }
    std::size_t left = option.arity.max < 0 ? tokens.size() : static_cast<std::size_t>(option.arity.max);
    while (left > 0 && index + 1 < tokens.size()) {
        const std::string &next = tokens[index + 1];
        const bool negative_number = next.size() > 1 && next[0] == '-' &&
                                     std::isdigit(static_cast<unsigned char>(next[1])) != 0;
        if (next.starts_with("-") && !negative_number) {
            break;
        }
        ++index;
        --left;
    }
    return index;
}

}  // namespace

auto parse_environment_options(std::string_view value, std::vector<std::string> &tokens) -> std::string {
    std::string current;
    bool started = false;
    Quote quote = Quote::None;

    for (std::size_t i = 0; i < value.size(); ++i) {
        const char ch = value[i];
        if (quote == Quote::None) {
            if (is_space(ch)) {
                if (started) {
                    tokens.push_back(current);
                    current.clear();
                    started = false;
                }
                continue;
            }
            if (ch == '\'') {
                quote = Quote::Single;
                started = true;
                continue;
            }
            if (ch == '"') {
                quote = Quote::Double;
                started = true;
                continue;
            }
            if (ch == '\\') {
                if (++i >= value.size()) {
                    return "AURORAZIP_OPTIONS: trailing backslash";
                }
                current.push_back(value[i]);
                started = true;
                continue;
            }
            current.push_back(ch);
            started = true;
            continue;
        }
        if (quote == Quote::Single) {
            if (ch == '\'') {
                quote = Quote::None;
            } else {
                current.push_back(ch);
            }
            continue;
        }
        if (ch == '"') {
            quote = Quote::None;
            continue;
        }
        if (ch == '\\' && i + 1 < value.size() && (value[i + 1] == '"' || value[i + 1] == '\\')) {
            current.push_back(value[++i]);
            continue;
        }
        current.push_back(ch);
    }

    if (quote != Quote::None) {
        return quote == Quote::Single ? "AURORAZIP_OPTIONS: unterminated single quote"
                                      : "AURORAZIP_OPTIONS: unterminated double quote";
    }
    if (started) {
        tokens.push_back(std::move(current));
    }
    return {};
}

auto environment_option_error(const std::vector<std::string> &tokens) -> std::string {
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const std::string &token = tokens[i];
        if (token.empty()) {
            return "AURORAZIP_OPTIONS: empty token";
        }
        if (token == "--") {
            return "AURORAZIP_OPTIONS: '--' is not allowed; policy may only add options";
        }
        if (token.size() > 2 && token[0] == '-' && token[1] == '-') {
            const std::size_t equal = token.find('=');
            const std::string_view name(token.data() + 2, (equal == std::string::npos ? token.size() : equal) - 2);
            if (name == "version") {
                return "AURORAZIP_OPTIONS: --version is not allowed";
            }
            if (is_action_long(name)) {
                return "AURORAZIP_OPTIONS: --" + std::string(name) + " selects an action";
            }
            if (const auto *option = find_long(name); option != nullptr && equal == std::string::npos) {
                i = skip_values(tokens, i, *option);
            }
            continue;
        }
        if (token.size() > 1 && token[0] == '-') {
            for (std::size_t j = 1; j < token.size(); ++j) {
                const char letter = token[j];
                if (is_action_short(letter)) {
                    return "AURORAZIP_OPTIONS: -" + std::string(1, letter) + " selects an action";
                }
                const auto *option = find_short(letter);
                if (option == nullptr) {
                    continue;
                }
                if (option->arity.min > 0) {
                    if (j + 1 == token.size()) {
                        i = skip_values(tokens, i, *option);
                    }
                    break;  // attached tail is the value; the remaining chars are not flags
                }
            }
            continue;
        }
        return "AURORAZIP_OPTIONS: positional token '" + token + "' is not allowed";
    }
    return {};
}

}  // namespace az::cli
