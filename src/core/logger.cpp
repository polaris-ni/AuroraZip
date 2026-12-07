/// @file src/core/logger.cpp
/// @brief Log levels, channels, sinks and the file sink (codespec/ARCHITECTURE.md §6).

#include "az/logger.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <utility>

namespace az::log {
namespace {

constexpr int kChannelCount = 3;

/// @brief Clamp a channel value into the toggle array index range.
auto channel_index(Channel channel) noexcept -> int {
    const int raw = static_cast<int>(channel);
    return std::clamp(raw, 0, kChannelCount - 1);
}

/// @brief Close a FILE* handed to ScopedFileSink's shared_ptr.
void close_file(std::FILE *handle) {
    if (handle != nullptr) {
        std::fclose(handle);
    }
}

}  // namespace

auto to_slug(Level level) noexcept -> const char * {
    switch (level) {
    case Level::Debug:
        return "debug";
    case Level::Info:
        return "info";
    case Level::Warn:
        return "warn";
    case Level::Error:
        return "error";
    }
    return "info";
}

auto to_slug(Channel channel) noexcept -> const char * {
    switch (channel) {
    case Channel::Format:
        return "format";
    case Channel::Task:
        return "task";
    case Channel::Crypto:
        return "crypto";
    }
    return "task";
}

auto now_iso8601() -> std::string {
    using clock = std::chrono::system_clock;
    const auto now = clock::now();
    const auto seconds = std::chrono::time_point_cast<std::chrono::seconds>(now);
    const auto millis =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - seconds).count();

    std::tm utc{};
    const std::time_t stamp = clock::to_time_t(now);
#if defined(_WIN32)
    gmtime_s(&utc, &stamp);
#else
    gmtime_r(&stamp, &utc);
#endif
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02d.%03lldZ", utc.tm_year + 1900,
                  utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec,
                  static_cast<long long>(millis));
    return std::string{buffer};
}

auto format(const Record &record) -> std::string {
    std::string out = record.timestamp;
    out += " [";
    out += to_slug(record.level);
    out += "] [";
    out += to_slug(record.channel);
    out += "] ";
    if (record.task_id != 0) {
        out += "task=" + std::to_string(record.task_id) + " ";
    }
    out += record.message;
    if (!record.item.empty()) {
        out += " | ";
        out += record.item;
    }
    return out;
}

auto Logger::instance() -> Logger & {
    static Logger singleton;
    return singleton;
}

auto Logger::add_sink(Sink fn) -> uint64_t {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t token = next_token_++;
    sinks_.push_back(SinkEntry{token, std::move(fn)});
    return token;
}

void Logger::remove_sink(uint64_t token) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::erase_if(sinks_, [token](const SinkEntry &entry) { return entry.token == token; });
}

void Logger::set_min_level(Level level) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    min_level_ = level;
}

auto Logger::min_level() const noexcept -> Level {
    std::lock_guard<std::mutex> lock(mutex_);
    return min_level_;
}

void Logger::set_channel_enabled(Channel channel, bool enabled) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    channel_on_[channel_index(channel)] = enabled;
}

auto Logger::channel_enabled(Channel channel) const noexcept -> bool {
    std::lock_guard<std::mutex> lock(mutex_);
    return channel_on_[channel_index(channel)];
}

auto Logger::enabled(Level level, Channel channel) const noexcept -> bool {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<int>(level) >= static_cast<int>(min_level_) &&
           channel_on_[channel_index(channel)];
}

void Logger::write(Level level, Channel channel, std::string message, uint64_t task_id, std::string item) {
    std::vector<Sink> targets;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (static_cast<int>(level) < static_cast<int>(min_level_) ||
            !channel_on_[channel_index(channel)]) {
            return;
        }
        targets.reserve(sinks_.size());
        for (const auto &entry : sinks_) {
            targets.push_back(entry.fn);
        }
    }
    // Sink callbacks run without the lock held: a file sink may block on I/O and must
    // never stall add_sink/remove_sink on another engine thread.
    Record record;
    record.level = level;
    record.channel = channel;
    record.task_id = task_id;
    record.message = std::move(message);
    record.item = std::move(item);
    record.timestamp = now_iso8601();
    for (const auto &sink : targets) {
        sink(record);
    }
}

void Logger::write_error(const Error &err, Channel channel, uint64_t task_id, Level level) {
    std::string text = std::string{az::to_slug(err.code)};
    if (!err.message.empty()) {
        text += ": " + err.message;
    }
    if (!err.suggestion.empty()) {
        text += " (hint: " + err.suggestion + ")";
    }
    write(level, channel, std::move(text), task_id, err.where);
}

void Logger::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    sinks_.clear();
    min_level_ = Level::Info;
    for (bool &flag : channel_on_) {
        flag = true;
    }
}

ScopedFileSink::~ScopedFileSink() { detach(); }

ScopedFileSink::ScopedFileSink(ScopedFileSink &&other) noexcept
    : file_(std::move(other.file_)), token_(other.token_) {
    other.token_ = 0;
}

auto ScopedFileSink::operator=(ScopedFileSink &&other) noexcept -> ScopedFileSink & {
    if (this != &other) {
        detach();
        file_ = std::move(other.file_);
        token_ = other.token_;
        other.token_ = 0;
    }
    return *this;
}

auto ScopedFileSink::open(const std::string &path) -> Result<void> {
    if (path.empty()) {
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "log path is empty",
                                               "pass --log=<file> with a target path"));
    }
    // Plain fopen on UTF-8 text: long-path and UNC handling belongs to the io layer
    // (codespec/specification/01 §6, TASK.md T1.13).
    std::FILE *handle = nullptr;
#if defined(_WIN32)
    fopen_s(&handle, path.c_str(), "a");
#else
    handle = std::fopen(path.c_str(), "a");
#endif
    if (handle == nullptr) {
        return Result<void>::failure(
            make_error(AzErrorCode::IoDiskFull, "cannot open log file: " + path,
                       "check the directory exists and has free space"));
    }
    file_ = std::shared_ptr<std::FILE>(handle, close_file);

    const std::shared_ptr<std::FILE> snapshot = file_;
    token_ = Logger::instance().add_sink([snapshot](const Record &record) {
        std::FILE *sink = snapshot.get();
        const std::string line = format(record);
        std::fputs(line.c_str(), sink);
        std::fputc('\n', sink);
        std::fflush(sink);  // a crashed run still leaves the trail behind
    });
    return Result<void>::success();
}

void ScopedFileSink::close() { detach(); }

void ScopedFileSink::detach() {
    if (token_ != 0) {
        Logger::instance().remove_sink(token_);
        token_ = 0;
    }
    file_.reset();
}

}  // namespace az::log
