/// @file src/core/jobspec.cpp
/// @brief JobSpec serialization and validation.
///
/// The engine must not depend on any UI framework (invariant I-1), so this file
/// carries a minimal flat-JSON reader/writer instead of the framework's json module.
/// Scope is exactly what JobSpec needs: one object level, string / integer / boolean /
/// string-array values, no nesting, no unicode escapes beyond the common set.

#include "az/jobspec.h"

#include "az/format/format.h"
#include "az/io/path.h"
#include "az/version.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace az {
namespace {

// ---------------------------------------------------------------- JSON writer

void append_json_string(std::string &out, std::string_view text) {
    out += '"';
    for (const char ch : text) {
        switch (ch) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(ch) < 0x20) {
                static constexpr const char *kHex = "0123456789abcdef";
                out += "\\u00";
                out += kHex[(static_cast<unsigned char>(ch) >> 4) & 0xF];
                out += kHex[static_cast<unsigned char>(ch) & 0xF];
            } else {
                out += ch;
            }
            break;
        }
    }
    out += '"';
}

void append_key(std::string &out, bool &first, std::string_view key) {
    if (!first) {
        out += ',';
    }
    first = false;
    append_json_string(out, key);
    out += ':';
}

void append_str(std::string &out, bool &first, std::string_view key, const std::string &value) {
    append_key(out, first, key);
    append_json_string(out, value);
}

void append_int(std::string &out, bool &first, std::string_view key, long long value) {
    append_key(out, first, key);
    out += std::to_string(value);
}

void append_bool(std::string &out, bool &first, std::string_view key, bool value) {
    append_key(out, first, key);
    out += value ? "true" : "false";
}

void append_str_array(std::string &out, bool &first, std::string_view key, const std::vector<std::string> &items) {
    append_key(out, first, key);
    out += '[';
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i != 0) {
            out += ',';
        }
        append_json_string(out, items[i]);
    }
    out += ']';
}

// ---------------------------------------------------------------- JSON reader

/// @brief Flat JSON object reader: key -> typed raw token.
class FlatObject {
  public:
    /// @brief JSON value class accepted by the flat schema.
    enum class Type { String, Number, Bool, Array, Object };

    /// @brief One decoded value plus its verbatim token text.
    struct Value {
        Type type = Type::String;
        std::string text;  ///< unescaped for strings, verbatim for arrays/objects
    };

    [[nodiscard]] auto parse(std::string_view text) -> Result<void> {
        std::size_t i = 0;
        skip_ws(text, i);
        if (i >= text.size() || text[i] != '{') {
            return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "expected a JSON object"));
        }
        ++i;
        skip_ws(text, i);
        if (i < text.size() && text[i] == '}') {
            ++i;
            return finish(text, i);
        }
        while (i < text.size()) {
            skip_ws(text, i);
            auto key = read_string(text, i);
            if (!key) {
                return Result<void>::failure(key.error());
            }
            skip_ws(text, i);
            if (i >= text.size() || text[i] != ':') {
                return Result<void>::failure(
                    make_error(AzErrorCode::JobspecInvalid, "expected ':' after key \"" + key.value() + "\""));
            }
            ++i;
            skip_ws(text, i);
            auto value = read_value(text, i);
            if (!value) {
                return Result<void>::failure(value.error());
            }
            if (entries_.find(key.value()) != entries_.end()) {
                return Result<void>::failure(
                    make_error(AzErrorCode::JobspecInvalid, "duplicate key \"" + key.value() + "\""));
            }
            entries_.emplace(key.value(), value.value());
            skip_ws(text, i);
            if (i < text.size() && text[i] == ',') {
                ++i;
                continue;
            }
            if (i < text.size() && text[i] == '}') {
                ++i;
                return finish(text, i);
            }
            return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "expected ',' or '}'"));
        }
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "unterminated JSON object"));
    }

    /// @brief Raw token for a key (strings arrive already unescaped).
    [[nodiscard]] auto find(std::string_view key) const -> const Value * {
        auto it = entries_.find(std::string{key});
        return it == entries_.end() ? nullptr : &it->second;
    }

    /// @brief One expected key/type pair for the flat schema.
    struct Rule {
        const char *key;
        Type type;
    };

    /// @brief Type guard: every present key must carry the declared JSON type.
    [[nodiscard]] auto expect_types(std::initializer_list<Rule> rules) const -> Result<void> {
        for (const auto &rule : rules) {
            const Value *value = find(rule.key);
            if (value == nullptr) {
                continue;
            }
            if (value->type != rule.type) {
                return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid,
                                                        "key \"" + std::string{rule.key} + "\" has the wrong JSON type"));
            }
        }
        return Result<void>::success();
    }

    /// @brief Unknown-key guard: every key present must be one we consume.
    [[nodiscard]] auto reject_unknown(const std::vector<std::string> &known) const -> Result<void> {
        for (const auto &entry : entries_) {
            bool hit = false;
            for (const auto &name : known) {
                if (name == entry.first) {
                    hit = true;
                    break;
                }
            }
            if (!hit) {
                return Result<void>::failure(
                    make_error(AzErrorCode::JobspecInvalid, "unknown key \"" + entry.first + "\"",
                               "remove the key or bump the schema id"));
            }
        }
        return Result<void>::success();
    }

  protected:
    static void skip_ws(std::string_view t, std::size_t &i) {
        while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r')) {
            ++i;
        }
    }

    static auto bad(std::string_view why) -> Result<std::string> {
        return Result<std::string>::failure(make_error(AzErrorCode::JobspecInvalid, std::string{why}));
    }

    /// @brief Accept only whitespace after the top-level object.
    static auto finish(std::string_view t, std::size_t &i) -> Result<void> {
        skip_ws(t, i);
        if (i != t.size()) {
            return Result<void>::failure(
                make_error(AzErrorCode::JobspecInvalid, "unexpected trailing content after the JSON object"));
        }
        return Result<void>::success();
    }

  public:
    /// @brief Read a quoted string at `i`, advancing past the closing quote.
    /// @param t JSON text.
    /// @param i Cursor, updated on success.
    /// @return Unescaped string, or JobspecInvalid on malformed input.
    static auto read_string(std::string_view t, std::size_t &i) -> Result<std::string> {
        if (i >= t.size() || t[i] != '"') {
            return bad("expected a quoted string");
        }
        ++i;
        std::string out;
        while (i < t.size()) {
            const char ch = t[i++];
            if (ch == '"') {
                return Result<std::string>::success(std::move(out));
            }
            if (ch != '\\') {
                if (static_cast<unsigned char>(ch) < 0x20) {
                    return bad("raw control character in a string");
                }
                out += ch;
                continue;
            }
            if (i >= t.size()) {
                return bad("dangling escape");
            }
            const char esc = t[i++];
            switch (esc) {
            case '"':
                out += '"';
                break;
            case '\\':
                out += '\\';
                break;
            case '/':
                out += '/';
                break;
            case 'b':
                out += '\b';
                break;
            case 'f':
                out += '\f';
                break;
            case 'n':
                out += '\n';
                break;
            case 'r':
                out += '\r';
                break;
            case 't':
                out += '\t';
                break;
            case 'u': {
                if (i + 4 > t.size()) {
                    return bad("truncated \\u escape");
                }
                const std::string hex{t.substr(i, 4)};
                for (const char digit : hex) {
                    if (!std::isxdigit(static_cast<unsigned char>(digit))) {
                        return bad("\\u escape needs four hex digits");
                    }
                }
                i += 4;
                const long cp = std::strtol(hex.c_str(), nullptr, 16);
                if (cp >= 0xD800 && cp <= 0xDFFF) {
                    return bad("surrogate \\u escapes are not supported; send UTF-8 text");
                }
                if (cp < 0x80) {
                    out += static_cast<char>(cp);
                } else if (cp < 0x800) {
                    out += static_cast<char>(0xC0 | (cp >> 6));
                    out += static_cast<char>(0x80 | (cp & 0x3F));
                } else {
                    out += static_cast<char>(0xE0 | (cp >> 12));
                    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                    out += static_cast<char>(0x80 | (cp & 0x3F));
                }
                break;
            }
            default:
                return bad("unsupported escape character");
            }
        }
        return bad("unterminated string");
    }

    /// @brief Read any value with its JSON type; arrays/objects keep verbatim text.
    static auto read_value(std::string_view t, std::size_t &i) -> Result<Value> {
        if (i >= t.size()) {
            return Result<Value>::failure(make_error(AzErrorCode::JobspecInvalid, "expected a value"));
        }
        const char ch = t[i];
        if (ch == '"') {
            auto text = read_string(t, i);
            if (!text) {
                return Result<Value>::failure(text.error());
            }
            return Result<Value>::success(Value{Type::String, std::move(text.value())});
        }
        if (ch == '[' || ch == '{') {
            const Type type = (ch == '[') ? Type::Array : Type::Object;
            const char close = (ch == '[') ? ']' : '}';
            const char open = ch;
            std::size_t start = i;
            int depth = 0;
            bool in_string = false;
            for (; i < t.size(); ++i) {
                const char c = t[i];
                if (in_string) {
                    if (c == '\\') {
                        ++i;
                    } else if (c == '"') {
                        in_string = false;
                    }
                    continue;
                }
                if (c == '"') {
                    in_string = true;
                } else if (c == '[' || c == '{') {
                    ++depth;
                } else if (c == ']' || c == '}') {
                    --depth;
                    if (depth == 0) {
                        if (c != close || t[start] != open) {
                            return Result<Value>::failure(
                                make_error(AzErrorCode::JobspecInvalid, "mismatched bracket in a value"));
                        }
                        ++i;
                        break;
                    }
                }
            }
            if (depth != 0) {
                return Result<Value>::failure(
                    make_error(AzErrorCode::JobspecInvalid, std::string{"unterminated "} + close));
            }
            return Result<Value>::success(Value{type, std::string{t.substr(start, i - start)}});
        }
        const std::size_t start = i;
        while (i < t.size()) {
            const char c = t[i];
            if (c == ',' || c == '}' || c == ']' || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                break;
            }
            ++i;
        }
        if (i == start) {
            return Result<Value>::failure(make_error(AzErrorCode::JobspecInvalid, "empty value"));
        }
        const std::string_view token = t.substr(start, i - start);
        if (token == "true" || token == "false") {
            return Result<Value>::success(Value{Type::Bool, std::string{token}});
        }
        // The flat schema only carries signed integers; reject floats, exponents and null.
        std::size_t digit = 0;
        if (!token.empty() && token[0] == '-') {
            digit = 1;
        }
        if (digit >= token.size()) {
            return Result<Value>::failure(
                make_error(AzErrorCode::JobspecInvalid, "unsupported JSON token \"" + std::string{token} + "\""));
        }
        for (std::size_t k = digit; k < token.size(); ++k) {
            if (token[k] < '0' || token[k] > '9') {
                return Result<Value>::failure(
                    make_error(AzErrorCode::JobspecInvalid, "unsupported JSON token \"" + std::string{token} + "\""));
            }
        }
        return Result<Value>::success(Value{Type::Number, std::string{token}});
    }

  private:
    std::map<std::string, Value> entries_;
};

/// @brief Parse a verbatim `[...]` array of strings (no nested values).
auto parse_string_array(std::string_view text) -> Result<std::vector<std::string>> {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r')) {
        ++i;
    }
    if (i >= text.size() || text[i] != '[') {
        return Result<std::vector<std::string>>::failure(
            make_error(AzErrorCode::JobspecInvalid, "expected an array of strings"));
    }
    ++i;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r')) {
        ++i;
    }
    if (i < text.size() && text[i] == ']') {
        ++i;
        return Result<std::vector<std::string>>::success(std::move(out));
    }
    while (i < text.size()) {
        if (text[i] != '"') {
            return Result<std::vector<std::string>>::failure(
                make_error(AzErrorCode::JobspecInvalid, "array items must be strings"));
        }
        auto item = FlatObject::read_string(text, i);
        if (!item) {
            return Result<std::vector<std::string>>::failure(item.error());
        }
        out.push_back(std::move(item.value()));
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r')) {
            ++i;
        }
        if (i < text.size() && text[i] == ',') {
            ++i;
            while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r')) {
                ++i;
            }
            continue;
        }
        if (i < text.size() && text[i] == ']') {
            ++i;
            while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r')) {
                ++i;
            }
            if (i != text.size()) {
                return Result<std::vector<std::string>>::failure(
                    make_error(AzErrorCode::JobspecInvalid, "unexpected content after an array"));
            }
            return Result<std::vector<std::string>>::success(std::move(out));
        }
        return Result<std::vector<std::string>>::failure(
            make_error(AzErrorCode::JobspecInvalid, "expected ',' or ']' in an array"));
    }
    return Result<std::vector<std::string>>::failure(
        make_error(AzErrorCode::JobspecInvalid, "unterminated array"));
}

void read_str(const FlatObject &obj, const char *key, std::string &dst) {
    if (const FlatObject::Value *raw = obj.find(key); raw != nullptr) {
        dst = raw->text;
    }
}

void read_bool(const FlatObject &obj, const char *key, bool &dst) {
    if (const FlatObject::Value *raw = obj.find(key); raw != nullptr) {
        dst = (raw->text == "true");
    }
}

void read_int(const FlatObject &obj, const char *key, int &dst) {
    if (const FlatObject::Value *raw = obj.find(key); raw != nullptr) {
        dst = static_cast<int>(std::strtol(raw->text.c_str(), nullptr, 10));
    }
}

auto read_array(const FlatObject &obj, const char *key, std::vector<std::string> &dst) -> Result<void> {
    if (const FlatObject::Value *raw = obj.find(key); raw != nullptr) {
        auto parsed = parse_string_array(raw->text);
        if (!parsed) {
            return Result<void>::failure(parsed.error());
        }
        dst = std::move(parsed.value());
    }
    return Result<void>::success();
}

/// @brief Overwrite / extract-mode name table (reverse lookup).
struct ModeRow {
    const char *name;
    AzOverwrite overwrite;
};

constexpr ModeRow kOverwriteRows[] = {
    {"ask", AzOverwrite::Ask},
    {"skip", AzOverwrite::Skip},
    {"overwrite", AzOverwrite::Overwrite},
    {"keep-old", AzOverwrite::KeepOld},
    {"keep-newer", AzOverwrite::KeepNewer},
};

template <typename T, std::size_t N>
auto find_mode(const T (&rows)[N], const std::string &name) -> std::optional<decltype(rows[0].overwrite)> {
    for (const auto &row : rows) {
        if (name == row.name) {
            return row.overwrite;
        }
    }
    return std::nullopt;
}

/// @brief Compare two user paths after making both absolute and lexically normal.
auto same_path(const std::string &left, const std::string &right) -> bool {
    std::error_code ec;
    const auto a = std::filesystem::absolute(io::to_path(left), ec).lexically_normal();
    if (ec) {
        return left == right;
    }
    ec.clear();
    const auto b = std::filesystem::absolute(io::to_path(right), ec).lexically_normal();
    if (ec) {
        return left == right;
    }
    return a == b;
}

}  // namespace

auto JobSpec::action_name(AzAction action) noexcept -> const char * {
    switch (action) {
    case AzAction::Add:
        return "add";
    case AzAction::Update:
        return "update";
    case AzAction::Sync:
        return "sync";
    case AzAction::Delete:
        return "delete";
    case AzAction::Extract:
        return "extract";
    case AzAction::ExtractFlat:
        return "extract-flat";
    case AzAction::List:
        return "list";
    case AzAction::Test:
        return "test";
    case AzAction::Benchmark:
        return "benchmark";
    case AzAction::Checksum:
        return "checksum";
    case AzAction::Info:
        return "info";
    case AzAction::Convert:
        return "convert";
    case AzAction::Merge:
        return "merge";
    }
    return "add";
}

auto JobSpec::action_from_name(const std::string &name, AzAction &out) noexcept -> bool {
    static constexpr const struct {
        const char *name;
        AzAction action;
    } kActions[] = {
        {"add", AzAction::Add},
        {"update", AzAction::Update},
        {"sync", AzAction::Sync},
        {"delete", AzAction::Delete},
        {"extract", AzAction::Extract},
        {"extract-flat", AzAction::ExtractFlat},
        {"list", AzAction::List},
        {"test", AzAction::Test},
        {"benchmark", AzAction::Benchmark},
        {"checksum", AzAction::Checksum},
        {"info", AzAction::Info},
        {"convert", AzAction::Convert},
        {"merge", AzAction::Merge},
    };
    for (const auto &row : kActions) {
        if (name == row.name) {
            out = row.action;
            return true;
        }
    }
    return false;
}

auto JobSpec::overwrite_name() const noexcept -> const char * {
    switch (overwrite) {
    case AzOverwrite::Ask:
        return "ask";
    case AzOverwrite::Skip:
        return "skip";
    case AzOverwrite::Overwrite:
        return "overwrite";
    case AzOverwrite::KeepOld:
        return "keep-old";
    case AzOverwrite::KeepNewer:
        return "keep-newer";
    }
    return "ask";
}

auto JobSpec::extract_mode_name() const noexcept -> const char * {
    switch (extract_mode) {
    case AzExtractMode::Smart:
        return "smart";
    case AzExtractMode::Here:
        return "here";
    case AzExtractMode::NamedDir:
        return "named-dir";
    case AzExtractMode::Flat:
        return "flat";
    }
    return "smart";
}

auto JobSpec::to_json() const -> std::string {
    std::string out = "{";
    bool first = true;
    const bool v2 = action == AzAction::Convert || action == AzAction::Merge;
    append_str(out, first, "schema", v2 ? kJobspecSchemaV2 : kJobspecSchema);
    append_str(out, first, "action", action_name(action));
    append_str(out, first, "archive", archive);
    append_str_array(out, first, "inputs", inputs);
    append_str(out, first, "format", format);
    append_int(out, first, "level", level);
    append_str(out, first, "preset", preset);
    append_int(out, first, "threads", threads);
    append_str(out, first, "dict", dict);
    append_str(out, first, "out", out_dir);
    append_bool(out, first, "solid", solid);
    append_bool(out, first, "recursive", recursive);
    append_bool(out, first, "yes", assume_yes);
    append_bool(out, first, "quiet", quiet);
    append_int(out, first, "verbose", verbosity);
    append_str(out, first, "overwrite", overwrite_name());
    append_str(out, first, "extract_mode", extract_mode_name());
    append_str_array(out, first, "include", include_patterns);
    append_str_array(out, first, "exclude", exclude_patterns);
    append_str(out, first, "volume", volume);
    append_str(out, first, "algorithm", algorithm);
    append_str(out, first, "codepage", codepage);
    append_bool(out, first, "password_prompt", password_prompt);
    append_str(out, first, "password_file", password_file);
    append_bool(out, first, "stdin", use_stdin);
    append_bool(out, first, "stdout", use_stdout);
    append_bool(out, first, "json", json_output);
    append_str(out, first, "progress", progress);
    append_str(out, first, "log", log_path);
    append_str(out, first, "comment", comment);
    append_str(out, first, "post_action", post_action);
    // The password is deliberately absent: a secret never enters the serialized form
    // (05 §4, invariant I-4). A journal snapshot is this same document, so the exclusion
    // covers the crash-recovery path as well.
    out += '}';
    return out;
}

auto JobSpec::validate() const -> Result<void> {
    if (level < 0 || level > 9) {
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "level must be within 0..9",
                                                "use --level=0..9 or --preset=fast|normal|max"));
    }
    if (threads < 0) {
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "threads must not be negative"));
    }
    if (verbosity < 0) {
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "verbose count must not be negative"));
    }

    const bool needs_archive = (action != AzAction::Benchmark);
    if (needs_archive && archive.empty()) {
        return Result<void>::failure(
            make_error(AzErrorCode::JobspecInvalid, "this action needs an archive path", "pass <archive> as the first positional argument"));
    }
    if ((action == AzAction::Add || action == AzAction::Update || action == AzAction::Sync ||
         action == AzAction::Delete) &&
        inputs.empty() && !use_stdin) {
        return Result<void>::failure(
            make_error(AzErrorCode::JobspecInvalid, "no input paths given", "add paths, a wildcard, or @listfile"));
    }
    if (action == AzAction::Convert) {
        if (inputs.size() != 1) {
            return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid,
                                                    "convert needs exactly one source archive",
                                                    "pass the source after the output path"));
        }
        if (same_path(archive, inputs.front())) {
            return Result<void>::failure(
                make_error(AzErrorCode::JobspecInvalid, "convert source and target are the same file"));
        }
        format::Format target = format::Format::Unknown;
        if (!format.empty()) {
            if (!format::from_slug(format, target)) {
                return Result<void>::failure(make_error(AzErrorCode::CliOptionInvalid,
                                                        "unknown archive format \"" + format + "\""));
            }
        } else {
            target = format::probe({}, archive);
        }
        if (target == format::Format::Unknown) {
            return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                    "cannot infer the target format from \"" + archive + "\"",
                                                    "pass --format or use a known archive extension"));
        }
        if (auto creatable = format::ensure_creatable(format::slug(target)); !creatable) {
            return creatable;
        }
    }
    if (action == AzAction::Merge) {
        if (inputs.empty()) {
            return Result<void>::failure(
                make_error(AzErrorCode::JobspecInvalid, "merge needs at least one volume entry point"));
        }
        for (const std::string &input : inputs) {
            if (same_path(archive, input)) {
                return Result<void>::failure(
                    make_error(AzErrorCode::JobspecInvalid, "merge output must not overwrite an input volume"));
            }
        }
    }

    if (!preset.empty() && preset != "fast" && preset != "normal" && preset != "max") {
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "preset must be fast, normal or max"));
    }
    if (progress != "auto" && progress != "none" && progress != "bar") {
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "progress must be auto, none or bar"));
    }
    if (post_action != "none" && post_action != "shutdown" && post_action != "sleep" && post_action != "exit") {
        return Result<void>::failure(
            make_error(AzErrorCode::JobspecInvalid, "post_action must be none, shutdown, sleep or exit"));
    }
    if (algorithm != "crc32" && algorithm != "crc64" && algorithm != "md5" && algorithm != "sha1" &&
        algorithm != "sha256" && algorithm != "blake2sp") {
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "unsupported checksum algorithm",
                                                "crc32|crc64|md5|sha1|sha256|blake2sp"));
    }
    // Structural guard: the create path is defined by the format registry, and
    // formats without a writer row (RAR family, decode-only containers) simply have
    // no creation entry at all (codespec/specification/01 §2, 05 §1; AGENTS.md rule 7).
    if (action == AzAction::Add || action == AzAction::Update || action == AzAction::Sync) {
        if (auto creatable = az::format::ensure_creatable(format); !creatable) {
            return creatable;
        }
    }
    // Read-side mirror of the guard above (AZ-CORE-02): a create-only format never
    // reaches the pipeline as an extract target either.
    if (action == AzAction::Extract || action == AzAction::ExtractFlat || action == AzAction::List ||
        action == AzAction::Test || action == AzAction::Info || action == AzAction::Delete) {
        if (auto extractable = az::format::ensure_extractable(format); !extractable) {
            return extractable;
        }
    }
    if (use_stdin && use_stdout) {
        return Result<void>::failure(
            make_error(AzErrorCode::CliOptionConflict, "--stdin and --stdout cannot both be set"));
    }
    if (use_stdin && action != AzAction::Add) {
        return Result<void>::failure(
            make_error(AzErrorCode::CliOptionConflict, "--stdin is only available for -a/--add"));
    }
    if (use_stdout && action != AzAction::Extract && action != AzAction::ExtractFlat) {
        return Result<void>::failure(
            make_error(AzErrorCode::CliOptionConflict, "--stdout is only available for -x/-e"));
    }
    if (json_output && action != AzAction::List && action != AzAction::Test && action != AzAction::Info) {
        return Result<void>::failure(
            make_error(AzErrorCode::CliOptionConflict, "--json is only available for -l, -t and -i"));
    }
    if (json_output && (use_stdin || use_stdout)) {
        return Result<void>::failure(
            make_error(AzErrorCode::CliOptionConflict, "--json cannot be combined with --stdin/--stdout"));
    }
    return Result<void>::success();
}

auto jobspec_from_json(const std::string &text) -> Result<JobSpec> {
    FlatObject obj;
    if (auto parsed = obj.parse(text); !parsed) {
        return Result<JobSpec>::failure(parsed.error());
    }

    // A secret is not a JSON field: refuse it by name before the generic unknown-key
    // guard so the message says why instead of "unknown key" (05 §4, invariant I-4).
    if (obj.find("password") != nullptr) {
        return Result<JobSpec>::failure(
            make_error(AzErrorCode::JobspecInvalid, "password is not part of the JSON schema",
                       "supply the secret through the SecureBuffer/azapi channel, never as text"));
    }

    static const std::vector<std::string> kKnown = {
        "schema",   "action",     "archive",   "inputs",      "format",     "level",       "preset",   "threads",
        "dict",     "out",        "solid",     "recursive",   "yes",        "quiet",       "verbose",  "overwrite",
        "extract_mode", "include", "exclude",  "volume",      "algorithm",  "codepage",    "password_prompt",
        "password_file", "stdin",   "stdout",  "json",        "progress",   "log",         "comment",  "post_action"};
    if (auto known = obj.reject_unknown(kKnown); !known) {
        return Result<JobSpec>::failure(known.error());
    }
    if (auto typed = obj.expect_types({
            {"schema", FlatObject::Type::String},
            {"action", FlatObject::Type::String},
            {"archive", FlatObject::Type::String},
            {"inputs", FlatObject::Type::Array},
            {"format", FlatObject::Type::String},
            {"level", FlatObject::Type::Number},
            {"preset", FlatObject::Type::String},
            {"threads", FlatObject::Type::Number},
            {"dict", FlatObject::Type::String},
            {"out", FlatObject::Type::String},
            {"solid", FlatObject::Type::Bool},
            {"recursive", FlatObject::Type::Bool},
            {"yes", FlatObject::Type::Bool},
            {"quiet", FlatObject::Type::Bool},
            {"verbose", FlatObject::Type::Number},
            {"overwrite", FlatObject::Type::String},
            {"extract_mode", FlatObject::Type::String},
            {"include", FlatObject::Type::Array},
            {"exclude", FlatObject::Type::Array},
            {"volume", FlatObject::Type::String},
            {"algorithm", FlatObject::Type::String},
            {"codepage", FlatObject::Type::String},
            {"password_prompt", FlatObject::Type::Bool},
            {"password_file", FlatObject::Type::String},
            {"stdin", FlatObject::Type::Bool},
            {"stdout", FlatObject::Type::Bool},
            {"json", FlatObject::Type::Bool},
            {"progress", FlatObject::Type::String},
            {"log", FlatObject::Type::String},
            {"comment", FlatObject::Type::String},
            {"post_action", FlatObject::Type::String},
        });
        !typed) {
        return Result<JobSpec>::failure(typed.error());
    }

    const FlatObject::Value *schema = obj.find("schema");
    if (schema == nullptr) {
        return Result<JobSpec>::failure(
            make_error(AzErrorCode::JobspecInvalid, "missing required key \"schema\"",
                       "emit az.jobspec.v1 from JobSpec::to_json()"));
    }
    if (schema->text != kJobspecSchema && schema->text != kJobspecSchemaV2) {
        return Result<JobSpec>::failure(
            make_error(AzErrorCode::JobspecInvalid, "schema mismatch: expected " + std::string{kJobspecSchema} + " or " +
                                                        std::string{kJobspecSchemaV2},
                       "rebuild the producer against the current engine"));
    }
    const FlatObject::Value *action = obj.find("action");
    if (action == nullptr) {
        return Result<JobSpec>::failure(
            make_error(AzErrorCode::JobspecInvalid, "missing required key \"action\"",
                       "name one action, e.g. \"add\" or \"extract\""));
    }

    JobSpec job;
    if (!JobSpec::action_from_name(action->text, job.action)) {
        return Result<JobSpec>::failure(
            make_error(AzErrorCode::JobspecInvalid, "unknown action \"" + action->text + "\""));
    }
    read_str(obj, "archive", job.archive);
    if (auto inputs = read_array(obj, "inputs", job.inputs); !inputs) {
        return Result<JobSpec>::failure(inputs.error());
    }
    read_str(obj, "format", job.format);
    read_int(obj, "level", job.level);
    read_str(obj, "preset", job.preset);
    read_int(obj, "threads", job.threads);
    read_str(obj, "dict", job.dict);
    read_str(obj, "out", job.out_dir);
    read_bool(obj, "solid", job.solid);
    read_bool(obj, "recursive", job.recursive);
    read_bool(obj, "yes", job.assume_yes);
    read_bool(obj, "quiet", job.quiet);
    read_int(obj, "verbose", job.verbosity);
    if (const FlatObject::Value *mode = obj.find("overwrite"); mode != nullptr) {
        if (auto hit = find_mode(kOverwriteRows, mode->text); hit.has_value()) {
            job.overwrite = *hit;
        } else {
            return Result<JobSpec>::failure(
                make_error(AzErrorCode::JobspecInvalid, "unknown overwrite policy \"" + mode->text + "\""));
        }
    }
    static constexpr const struct {
        const char *name;
        AzExtractMode mode;
    } kExtractModes[] = {
        {"smart", AzExtractMode::Smart},
        {"here", AzExtractMode::Here},
        {"named-dir", AzExtractMode::NamedDir},
        {"flat", AzExtractMode::Flat},
    };
    if (const FlatObject::Value *mode = obj.find("extract_mode"); mode != nullptr) {
        bool hit = false;
        for (const auto &row : kExtractModes) {
            if (mode->text == row.name) {
                job.extract_mode = row.mode;
                hit = true;
                break;
            }
        }
        if (!hit) {
            return Result<JobSpec>::failure(
                make_error(AzErrorCode::JobspecInvalid, "unknown extract mode \"" + mode->text + "\""));
        }
    }
    if (auto include = read_array(obj, "include", job.include_patterns); !include) {
        return Result<JobSpec>::failure(include.error());
    }
    if (auto exclude = read_array(obj, "exclude", job.exclude_patterns); !exclude) {
        return Result<JobSpec>::failure(exclude.error());
    }
    read_str(obj, "volume", job.volume);
    read_str(obj, "algorithm", job.algorithm);
    read_str(obj, "codepage", job.codepage);
    read_bool(obj, "password_prompt", job.password_prompt);
    read_str(obj, "password_file", job.password_file);
    read_bool(obj, "stdin", job.use_stdin);
    read_bool(obj, "stdout", job.use_stdout);
    read_bool(obj, "json", job.json_output);
    read_str(obj, "progress", job.progress);
    read_str(obj, "log", job.log_path);
    read_str(obj, "comment", job.comment);
    read_str(obj, "post_action", job.post_action);
    return Result<JobSpec>::success(std::move(job));
}

}  // namespace az
