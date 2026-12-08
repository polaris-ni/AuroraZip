/// @file tests/utest_secure.cpp
/// @brief Secret lifecycle and egress-ban tests (TASK.md T2.3, 05 §4, invariant I-4).
///
/// The point of this file is not "a password can be stored" but "a password cannot leak
/// through the paths the design forbids". Half of the cases are compile-time: the type
/// must not be copyable, streamable, convertible to text, acceptable to the logger, or
/// assignable to an event field. The runtime cases cover the other half: wiping on
/// release, sharing without duplication, and the serialized JobSpec never carrying the
/// secret.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <memory>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include "az/crypto/password.h"
#include "az/events.h"
#include "az/interact.h"
#include "az/jobspec.h"
#include "az/logger.h"

namespace {

int g_failures = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 断言计数按本测试框架惯例集中一处

void expect(bool condition, const std::string &what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

/// @brief Decode the buffer as raw bytes for comparisons (tests only).
auto text_of(const az::SecureBuffer &buffer) -> std::string {
    std::string out;
    for (const std::byte value : buffer.bytes()) {
        out.push_back(static_cast<char>(std::to_integer<unsigned char>(value)));
    }
    return out;
}

// ---------------------------------------------------------------- type-level bans

/// @brief Whether a value can be written to a stream (it must not be for a secret).
template <typename T>
concept Streamable = requires(const T &value, std::ostream &out) { out << value; };

/// @brief Whether a value can stand in for an event's text field.
template <typename T>
concept EventAssignable = requires(az::AzEvent &event, const T &value) { event.message = value; };

/// @brief Whether the logger has an overload that accepts the value.
template <typename T>
concept Loggable =
    requires(az::log::Logger &logger, az::log::Level level, az::log::Channel channel, const T &value) {
        logger.write(level, channel, value);
    };

static_assert(!std::is_copy_constructible_v<az::SecureBuffer>, "a secret must not be copied");
static_assert(!std::is_copy_assignable_v<az::SecureBuffer>, "a secret must not be copied");
static_assert(!std::is_move_constructible_v<az::SecureBuffer>, "a moved-from buffer would keep a stale copy");
static_assert(!std::is_constructible_v<std::string, const az::SecureBuffer &>, "no text conversion");
static_assert(!std::is_convertible_v<const az::SecureBuffer &, std::string_view>, "no text conversion");
static_assert(!Streamable<az::SecureBuffer>, "a secret must not be streamable");
static_assert(!EventAssignable<az::SecureBuffer>, "a secret must not fit an event field");
static_assert(!Loggable<az::SecureBuffer>, "the logger deletes the secret overload");

static_assert(noexcept(az::crypto::secure_wipe(nullptr, 0)), "the wipe helper never throws");

// ---------------------------------------------------------------- runtime cases

void test_construction() {
    const az::SecureBuffer buffer("s3cret");
    expect(buffer.size() == 6, "a buffer keeps its byte count");
    expect(!buffer.empty(), "a non-empty password is not empty");
    expect(text_of(buffer) == "s3cret", "the bytes round-trip unchanged");

    const az::SecureBuffer empty;
    expect(empty.empty() && empty.bytes().empty(), "a default buffer is empty");

    const az::SecureBuffer blank("");
    expect(blank.empty(), "an explicit empty password stays empty");

    const std::string longer(4096, 'k');
    const az::SecureBuffer big(longer);
    expect(big.size() == longer.size() && text_of(big) == longer, "a large password is stored whole");
}

void test_clear_wipes_in_place() {
    az::SecureBuffer buffer("top-secret");
    const std::span<const std::byte> before = buffer.bytes();
    expect(!before.empty() && before.size() == 10, "the buffer exposes its storage while it holds bytes");

    buffer.clear();
    expect(buffer.empty() && buffer.bytes().empty(), "clear empties the buffer");
    // The allocation is kept (not freed) by design, so reading the old view is defined:
    // this is the only way a test can observe that `clear()` really wiped the bytes
    // instead of merely forgetting the length.
    bool wiped = true;
    for (const std::byte value : before) {
        wiped = wiped && value == std::byte{0};
    }
    expect(wiped, "clear zeroes every byte it stops exposing");
}

void test_assign_replaces_and_reuses() {
    az::SecureBuffer buffer("first");
    expect(text_of(buffer) == "first", "the first value is stored");

    buffer.assign("second-value");
    expect(text_of(buffer) == "second-value", "assign replaces the contents");
    expect(buffer.size() == 12, "assign updates the size");

    buffer.assign("");
    expect(buffer.empty(), "assigning nothing empties the buffer");

    const std::string grown(2048, 'g');
    buffer.assign(grown);
    expect(text_of(buffer) == grown, "a larger value grows the storage");
}

void test_wipe_helper() {
    std::string sample = "wipe-me-please";
    az::crypto::secure_wipe(sample.data(), sample.size());
    bool wiped = true;
    for (const char value : sample) {
        wiped = wiped && value == '\0';
    }
    expect(wiped, "secure_wipe zeroes the range");
}

void test_jobspec_never_serializes_the_secret() {
    az::JobSpec job;
    job.archive = "locked.7z";
    job.password = std::make_shared<az::SecureBuffer>("s3cret");

    const std::string json = job.to_json();
    expect(json.find("s3cret") == std::string::npos, "the serialized spec carries no secret bytes");
    expect(json.find("\"password\":") == std::string::npos, "the schema has no password field");

    az::JobSpec copy = job;
    expect(copy.password.get() == job.password.get(), "copies share the one buffer instead of duplicating it");

    auto back = az::jobspec_from_json(json);
    expect(static_cast<bool>(back), "the serialized spec still parses");
    expect(back && back.value().password == nullptr, "parsing never resurrects a secret");

    const std::string smuggled = R"({"schema":"az.jobspec.v1","password":"s3cret"})";
    auto rejected = az::jobspec_from_json(smuggled);
    expect(!rejected && rejected.error().code == az::AzErrorCode::JobspecInvalid, "a password key is refused");
    expect(!rejected && rejected.error().message.find("not part of the JSON schema") != std::string::npos,
           "the refusal explains the schema rule");
    expect(!rejected && rejected.error().message.find("s3cret") == std::string::npos,
           "the refusal text does not echo the secret");
}

void test_gate_shares_the_buffer() {
    az::EventStream events;
    std::vector<az::AzEvent> seen;
    auto subscription = events.subscribe([&seen](const az::AzEvent &event) { seen.push_back(event); });

    auto secret = std::make_shared<az::SecureBuffer>("gate-secret");
    az::interact::Gate gate(&events, 42);
    bool answered_ok = false;
    std::thread host([&gate, &answered_ok, secret] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (gate.pending() == 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        const auto ids = gate.pending_ids();
        if (ids.empty()) {
            return;  // the ask never parked: leave the failure to the assertions below
        }
        answered_ok =
            static_cast<bool>(gate.answer(ids.front(), az::interact::Answer{.kind = az::interact::AnswerKind::Password, .secret = secret}));
    });
    const auto reply = gate.ask(az::interact::Question{.kind = az::interact::Prompt::Password, .item = "inner.txt"});
    host.join();

    expect(answered_ok, "the parked password prompt accepts a buffer");
    expect(reply.outcome == az::interact::Outcome::Answered, "the ask returns the answer");
    expect(reply.answer.secret.get() == secret.get(), "the gate hands back the same buffer, not a copy");
    for (const auto &event : seen) {
        expect(event.message.find("gate-secret") == std::string::npos, "no event text carries the secret");
        expect(event.item.find("gate-secret") == std::string::npos, "no event item carries the secret");
    }
}

}  // namespace

int main() {
    try {
        test_construction();
        test_clear_wipes_in_place();
        test_assign_replaces_and_reuses();
        test_wipe_helper();
        test_jobspec_never_serializes_the_secret();
        test_gate_shares_the_buffer();
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d secure-buffer assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_secure: all assertions passed\n");
    return 0;
}
