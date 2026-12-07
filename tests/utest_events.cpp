/// @file tests/utest_events.cpp
/// @brief Unit tests for the event stream and log channel (TASK.md T1.1).
///
/// Style mirrors utest_core.cpp: a self-checking main() returning the failure count,
/// because the real runner is still TASK.md T0.3.

#include <cstdio>
#include <exception>
#include <string>
#include <utility>
#include <vector>

#include "az/events.h"
#include "az/logger.h"

namespace {

int g_failures = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 断言计数按本测试框架惯例集中一处

void expect(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

// ---- events ----------------------------------------------------------------

void test_event_slugs() {
    expect(std::string{az::to_slug(az::AzEventKind::NeedsPassword)} == "needs-password", "password slug");
    expect(std::string{az::to_slug(az::AzEventKind::NeedsOverwrite)} == "needs-overwrite", "overwrite slug");
    expect(std::string{az::to_slug(az::AzEventKind::NeedsCodepage)} == "needs-codepage", "codepage slug");
    expect(std::string{az::to_slug(az::AzEventKind::ItemDone)} == "item-done", "item slug");
    expect(std::string{az::to_slug(az::AzEventKind::Cancelled)} == "cancelled", "cancelled slug");
}

void test_fan_out() {
    az::EventStream stream;
    std::vector<std::string> a;
    std::vector<std::string> b;
    auto sub_a = stream.subscribe([&](const az::AzEvent &e) { a.emplace_back(az::to_slug(e.kind)); });
    auto sub_b = stream.subscribe([&](const az::AzEvent &e) { b.emplace_back(az::to_slug(e.kind)); });

    az::AzEvent started;
    started.kind = az::AzEventKind::Started;
    started.task_id = 7;
    stream.emit(started);

    az::AzEvent tick;
    tick.kind = az::AzEventKind::Progress;
    tick.task_id = 7;
    tick.done = 512.0;
    tick.total = 1024.0;
    tick.item = "docs/readme.md";
    stream.emit(tick);

    expect(a.size() == 2 && b.size() == 2, "both subscribers see every event");
    expect(!a.empty() && a[0] == "started" && a[1] == "progress", "order preserved");
    expect(stream.subscriber_count() == 2, "two live subscribers");
    expect(sub_a.valid() && sub_b.valid(), "handles report valid");
}

void test_unsubscribe() {
    az::EventStream stream;
    int hits = 0;
    {
        auto sub = stream.subscribe([&](const az::AzEvent &) { ++hits; });
        az::AzEvent e;
        e.kind = az::AzEventKind::ItemDone;
        stream.emit(e);
        expect(hits == 1, "subscriber receives while alive");
        expect(stream.subscriber_count() == 1, "counted while alive");
    }
    az::AzEvent e;
    e.kind = az::AzEventKind::ItemDone;
    stream.emit(e);
    expect(hits == 1, "RAII handle detached on scope exit");
    expect(stream.subscriber_count() == 0, "count back to zero");
}

void test_manual_unsubscribe_and_move() {
    az::EventStream stream;
    int first = 0;
    int second = 0;
    auto sub = stream.subscribe([&](const az::AzEvent &) { ++first; });
    sub.unsubscribe();
    stream.emit(az::AzEvent{});
    expect(first == 0, "explicit unsubscribe stops delivery");
    expect(!sub.valid(), "handle reports invalid after unsubscribe");

    {
        auto owner = stream.subscribe([&](const az::AzEvent &) { ++second; });
        auto moved = std::move(owner);
        // Only the moved-to handle is inspected: reading the moved-from one would be a
        // use-after-move, and the count below already proves the token moved with it.
        expect(moved.valid(), "move transfers ownership");
        expect(stream.subscriber_count() == 1, "the moved-to handle is the only registration");
        stream.emit(az::AzEvent{});
        expect(second == 1, "moved-to handle still subscribed");
    }
    stream.emit(az::AzEvent{});
    expect(second == 1, "moved-from empty handle did not double-unsubscribe");
    expect(stream.subscriber_count() == 0, "no leak after move scope exit");
}

void test_emit_reentrancy() {
    // A callback that re-emits and then unsubscribes mid-emit must not deadlock or
    // crash: delivery runs against a snapshot taken outside the lock.
    az::EventStream stream;
    int count = 0;
    az::EventStream::Subscription sub;
    sub = stream.subscribe([&](const az::AzEvent &) {
        ++count;
        if (count < 2) {
            az::AzEvent nested;
            nested.kind = az::AzEventKind::Finished;
            stream.emit(nested);  // re-entrant emit from inside the callback
        } else if (sub.valid()) {
            sub.unsubscribe();  // detach while the outer snapshot loop is still running
        }
    });
    stream.emit(az::AzEvent{});
    expect(count == 2, "re-entrant emit delivered once more");
    expect(stream.subscriber_count() == 0, "unsubscribe during delivery registered");
}

// ---- logger ----------------------------------------------------------------

void test_log_slugs_and_format() {
    expect(std::string{az::log::to_slug(az::log::Level::Warn)} == "warn", "level slug");
    expect(std::string{az::log::to_slug(az::log::Channel::Crypto)} == "crypto", "channel slug");

    az::log::Record rec;
    rec.level = az::log::Level::Error;
    rec.channel = az::log::Channel::Format;
    rec.task_id = 42;
    rec.message = "bad central directory";
    rec.item = "broken.zip";
    rec.timestamp = "2026-05-04T00:00:00.000Z";
    const std::string line = az::log::format(rec);
    expect(line == "2026-05-04T00:00:00.000Z [error] [format] task=42 bad central directory | broken.zip",
           "record renders one line");

    const std::string stamp = az::log::now_iso8601();
    expect(stamp.size() == 24 && stamp.back() == 'Z' && stamp[4] == '-' && stamp[10] == 'T',
           "timestamp is ISO-8601 UTC");
}

void test_level_and_channel_filters() {
    az::log::Logger::instance().reset();
    std::vector<std::string> seen;
    const uint64_t token = az::log::Logger::instance().add_sink(
        [&](const az::log::Record &r) { seen.emplace_back(az::log::to_slug(r.level)); });

    az::log::Logger::instance().set_min_level(az::log::Level::Warn);
    az::log::debug(az::log::Channel::Task, "dropped debug");
    az::log::info(az::log::Channel::Task, "dropped info");
    az::log::warn(az::log::Channel::Task, "kept warn");
    az::log::error(az::log::Channel::Task, "kept error");
    expect(seen.size() == 2, "min level filters below-threshold records");

    seen.clear();
    az::log::Logger::instance().set_channel_enabled(az::log::Channel::Crypto, false);
    az::log::error(az::log::Channel::Crypto, "crypto muted");
    az::log::error(az::log::Channel::Format, "format audible");
    expect(seen.size() == 1, "disabled channel emits nothing");
    expect(!az::log::Logger::instance().enabled(az::log::Level::Error, az::log::Channel::Crypto),
           "enabled() agrees with the filter");

    az::log::Logger::instance().remove_sink(token);
    seen.clear();
    az::log::error(az::log::Channel::Task, "after remove");
    expect(seen.empty(), "removed sink stops receiving");
    az::log::Logger::instance().reset();
}

void test_error_record_carries_slug() {
    az::log::Logger::instance().reset();
    std::vector<std::string> seen;
    const uint64_t token = az::log::Logger::instance().add_sink(
        [&](const az::log::Record &r) { seen.push_back(r.message); });

    const az::Error err =
        az::make_error(az::AzErrorCode::CryptoWrongPassword, "entry 3 unreadable", "retype the password");
    az::log::Logger::instance().write_error(err, az::log::Channel::Crypto, 9);
    expect(seen.size() == 1, "write_error emits one record");
    if (!seen.empty()) {
        expect(seen[0].starts_with("crypto-wrong-password: "), "slug prefixes the message");
        expect(seen[0].find("retype the password") != std::string::npos, "suggestion included");
    }
    az::log::Logger::instance().remove_sink(token);
    az::log::Logger::instance().reset();
}

void test_file_sink() {
    az::log::Logger::instance().reset();
    az::log::ScopedFileSink sink;
    auto missing = sink.open("");
    expect(!missing.ok(), "empty log path rejected");

    const std::string path = "utest_events_log.txt";
    auto opened = sink.open(path);
    expect(static_cast<bool>(opened), "file sink opens");
    expect(sink.is_open(), "sink reports open");
    if (!opened.ok()) {
        std::fprintf(stderr, "  open error: %s\n", opened.error().message.c_str());
        return;
    }

    az::log::Logger::instance().set_min_level(az::log::Level::Debug);
    az::log::info(az::log::Channel::Task, "hello from sink");
    sink.close();
    expect(!sink.is_open(), "close detaches");
    az::log::info(az::log::Channel::Task, "written after close must not reach the file");

    std::FILE *check = nullptr;
#ifdef _WIN32
    fopen_s(&check, path.c_str(), "rb");
#else
    check = std::fopen(path.c_str(), "rb");
#endif
    expect(check != nullptr, "log file exists");
    if (check != nullptr) {
        std::string content;
        char buffer[256];
        while (std::fgets(buffer, sizeof(buffer), check) != nullptr) {
            content += buffer;
        }
        std::fclose(check);
        expect(content.find("hello from sink") != std::string::npos, "record flushed before close");
        expect(content.find("written after close") == std::string::npos, "no write after detach");
    }
    std::remove(path.c_str());
    az::log::Logger::instance().reset();
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    try {
        test_event_slugs();
        test_fan_out();
        test_unsubscribe();
        test_manual_unsubscribe_and_move();
        test_emit_reentrancy();

        test_log_slugs_and_format();
        test_level_and_channel_filters();
        test_error_record_carries_slug();
        test_file_sink();
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }

    if (g_failures == 0) {
        std::printf("utest_events: all checks passed\n");
    }
    return g_failures;
}
