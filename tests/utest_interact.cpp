/// @file tests/utest_interact.cpp
/// @brief Reverse-interaction gate tests (TASK.md T1.14, AZ-CORE-05, 01 §5).
///
/// The gate is the one place where the engine waits for a human, so the cases are about
/// the *edges of that wait* rather than about dialogs:
///  - an answer that arrives before the wait, during it, and by prompt id;
///  - a deadline that expires without poisoning the task;
///  - a dismissal that releases waiters, and a cancel that releases them at once;
///  - answering with the wrong kind, and answering when nothing is pending;
///  - the redaction contract: a password reply never reaches the event stream.
///
/// Then the same channel is exercised through real extraction: overwrite conflicts are
/// parked and answered asynchronously (with "apply to all" suppressing later prompts),
/// an ambiguous legacy code page is replaced by the host's choice, and a cancel lands
/// while the task sits on a prompt rather than on a read block.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/codepage.h"
#include "az/engine.h"
#include "az/events.h"
#include "az/extract.h"
#include "az/format/archive.h"
#include "az/format/format.h"
#include "az/format/registry.h"
#include "az/interact.h"

#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

namespace {

namespace fs = std::filesystem;
using az::AzErrorCode;
using az::AzEvent;
using az::AzEventKind;
using az::interact::Answer;
using az::interact::AnswerKind;
using az::interact::Gate;
using az::interact::Outcome;
using az::interact::Prompt;
using az::interact::Question;
using az::interact::Reply;

int g_failures = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 断言计数按本测试框架惯例集中一处

void expect(bool condition, const std::string &what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

constexpr std::size_t AURORA_K_KIB = 1024;

auto work_dir() -> fs::path {
    const fs::path root{AZ_INTEROP_DIR};
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    return root;
}

/// @brief UTF-8 text to a native path without passing through the ANSI code page.
auto to_path(std::string_view utf8) -> fs::path {
    std::u8string text;
    text.reserve(utf8.size());
    for (const char byte : utf8) {
        text.push_back(static_cast<char8_t>(static_cast<unsigned char>(byte)));
    }
    return fs::path{text};
}

auto slurp(const fs::path &path) -> std::string {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

void spit(const fs::path &path, std::string_view bytes) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::FILE *file = std::fopen(path.string().c_str(), "wb");
    if (file == nullptr) {
        return;
    }
    std::fwrite(bytes.data(), 1, bytes.size(), file);
    std::fclose(file);
}

/// @brief Collect events so a test can inspect what the front-end would have seen.
class Recorder {
  public:
    explicit Recorder(az::EventStream &stream) : subscription_(stream.subscribe([this](const AzEvent &event) {
        const std::scoped_lock lock(mutex_);
        events_.push_back(event);
    })) {}

    auto all() const -> std::vector<AzEvent> {
        const std::scoped_lock lock(mutex_);
        return events_;
    }

    auto count(AzEventKind kind) const -> std::size_t {
        const std::scoped_lock lock(mutex_);
        return static_cast<std::size_t>(
            std::count_if(events_.begin(), events_.end(), [kind](const AzEvent &event) { return event.kind == kind; }));
    }

  private:
    az::EventStream::Subscription subscription_;
    mutable std::mutex mutex_;
    std::vector<AzEvent> events_;
};

/// @brief Wait until the gate has at least `want` prompts, up to a generous deadline.
/// @return true when the prompts appeared.
auto wait_for_pending(const Gate &gate, std::size_t want, std::chrono::milliseconds limit = std::chrono::seconds{5})
    -> bool {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (gate.pending() >= want) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return false;
}

/// @brief A reply kind that unambiguously means "replace", for overwrite prompts.
auto overwrite_reply() -> Answer { return Answer{.kind = AnswerKind::Overwrite}; }

void test_password_question() {
    az::EventStream events;
    Recorder recorder(events);
    Gate gate(&events, 11);
    auto secret = std::make_shared<az::SecureBuffer>("s3cret");
    std::thread host([&gate, secret] {
        if (!wait_for_pending(gate, 1)) {
            return;
        }
        const std::uint64_t id = gate.pending_ids().front();
        const auto text_only = gate.answer(id, Answer{.kind = AnswerKind::Password});
        expect(!text_only && text_only.error().code == AzErrorCode::CliOptionInvalid,
               "a password answer without a buffer is refused");
        (void)gate.answer(id, Answer{.kind = AnswerKind::Password, .secret = secret});
    });
    const Reply reply = gate.ask(Question{.kind = Prompt::Password, .item = "secret.txt"});
    host.join();
    expect(reply.outcome == Outcome::Answered, "a password prompt is answered");
    expect(reply.answer.secret != nullptr, "the buffer reaches the engine");
    expect(reply.answer.secret != nullptr && reply.answer.secret->size() == 6, "the buffer keeps its length");
    const auto held = reply.answer.secret == nullptr ? std::span<const std::byte>{} : reply.answer.secret->bytes();
    std::string seen_bytes;
    for (const std::byte value : held) {
        seen_bytes.push_back(static_cast<char>(std::to_integer<unsigned char>(value)));
    }
    expect(seen_bytes == "s3cret", "the password reaches the engine unchanged");
    expect(gate.pending() == 0, "an answered prompt leaves the queue");

    const auto seen = recorder.all();
    expect(seen.size() == 1 && seen.front().kind == AzEventKind::NeedsPassword, "the password prompt publishes one event");
    expect(!seen.empty() && seen.front().prompt != 0, "the event carries a prompt id");
    expect(!seen.empty() && seen.front().item == "secret.txt", "the event names the entry");
    for (const auto &event : seen) {
        expect(event.message.find("s3cret") == std::string::npos, "the secret never enters the event text");
        expect(event.item.find("s3cret") == std::string::npos, "the secret never enters the event item");
    }
}

void test_answer_inside_callback() {
    az::EventStream events;
    Gate gate(&events, 3);
    std::vector<AzEvent> seen;
    // A synchronous front-end may answer while the event is still being delivered. The
    // prompt is registered before publication, so this must not be lost.
    auto subscription = events.subscribe([&gate, &seen](const AzEvent &event) {
        seen.push_back(event);
        if (event.kind == AzEventKind::NeedsOverwrite) {
            (void)gate.answer(event.prompt, overwrite_reply());
        }
    });
    const Reply reply = gate.ask(Question{.kind = Prompt::Overwrite, .item = "a.txt", .target = "/tmp/a.txt",
                                          .entry_mtime = 1700000000, .existing_mtime = 1700003600});
    expect(reply.outcome == Outcome::Answered, "an answer given inside the callback is accepted");
    expect(reply.answer.kind == AnswerKind::Overwrite, "the callback's reply is delivered");
    expect(gate.pending() == 0, "the inline answer clears the prompt");
    expect(!seen.empty() && seen.front().target == "/tmp/a.txt",
           "the conflict event carries the destination path");
    expect(!seen.empty() && seen.front().entry_mtime == 1700000000,
           "the conflict event carries the archive time");
    expect(!seen.empty() && seen.front().existing_mtime == 1700003600,
           "the conflict event carries the destination time");
}

void test_timeout_does_not_poison() {
    az::EventStream events;
    Gate gate(&events, 4, std::chrono::milliseconds{60});
    const auto started = std::chrono::steady_clock::now();
    const Reply reply = gate.ask(Question{.kind = Prompt::Overwrite, .item = "b.txt"});
    const auto elapsed = std::chrono::steady_clock::now() - started;
    expect(reply.outcome == Outcome::TimedOut, "an unanswered prompt expires");
    expect(elapsed >= std::chrono::milliseconds{60}, "the deadline is honoured");
    expect(gate.pending() == 0, "an expired prompt leaves the queue");

    // The next prompt must still be answerable: a timeout is a decision, not a broken gate.
    std::thread host([&gate] {
        if (wait_for_pending(gate, 1)) {
            (void)gate.answer(Answer{.kind = AnswerKind::Skip});
        }
    });
    const Reply second = gate.ask(Question{.kind = Prompt::Overwrite, .item = "c.txt"});
    host.join();
    expect(second.outcome == Outcome::Answered, "the gate still answers after a timeout");
}

void test_dismiss_releases_waiters() {
    az::EventStream events;
    Gate gate(&events, 5);
    std::thread host([&gate] {
        if (wait_for_pending(gate, 1)) {
            gate.dismiss_all();
        }
    });
    const Reply reply = gate.ask(Question{.kind = Prompt::Overwrite, .item = "d.txt"});
    host.join();
    expect(reply.outcome == Outcome::TimedOut, "dismissing a prompt looks like an unanswered one");
    expect(gate.pending() == 0, "dismissal clears every prompt");
}

void test_cancel_is_sticky() {
    az::EventStream events;
    Recorder recorder(events);
    Gate gate(&events, 6);
    std::thread host([&gate] {
        if (wait_for_pending(gate, 1)) {
            gate.cancel();
        }
    });
    const auto started = std::chrono::steady_clock::now();
    const Reply reply = gate.ask(Question{.kind = Prompt::Password, .item = "e.txt"});
    const auto elapsed = std::chrono::steady_clock::now() - started;
    host.join();
    expect(reply.outcome == Outcome::Cancelled, "a cancel wakes a parked prompt");
    expect(elapsed < std::chrono::seconds{1}, "the cancel lands inside the one-second budget");
    expect(gate.cancelled(), "the gate records the cancel");

    const std::size_t before = recorder.all().size();
    const Reply again = gate.ask(Question{.kind = Prompt::Password, .item = "f.txt"});
    expect(again.outcome == Outcome::Cancelled, "a cancelled gate fails fast");
    expect(recorder.all().size() == before, "a cancelled gate publishes no further prompts");
}

void test_mismatched_answer_rejected() {
    az::EventStream events;
    Gate gate(&events, 7);
    std::thread host([&gate] {
        if (!wait_for_pending(gate, 1)) {
            return;
        }
        const auto wrong = gate.answer(Answer{.kind = AnswerKind::Password});
        expect(!wrong && wrong.error().code == AzErrorCode::CliOptionInvalid,
               "a password answer cannot settle an overwrite prompt");
        const auto right = gate.answer(Answer{.kind = AnswerKind::Rename});
        expect(static_cast<bool>(right), "the correct kind is still accepted afterwards");
    });
    const Reply reply = gate.ask(Question{.kind = Prompt::Overwrite, .item = "g.txt"});
    host.join();
    expect(reply.outcome == Outcome::Answered && reply.answer.kind == AnswerKind::Rename,
           "the accepted answer is the one delivered");
    const auto orphan = gate.answer(Answer{.kind = AnswerKind::Skip});
    expect(!orphan && orphan.error().code == AzErrorCode::CliOptionInvalid, "answering with nothing pending fails");
}

void test_two_prompts_by_id() {
    az::EventStream events;
    Gate gate(&events, 8);
    Reply replies[2];
    std::thread first([&gate, &replies] { replies[0] = gate.ask(Question{.kind = Prompt::Overwrite, .item = "one"}); });
    expect(wait_for_pending(gate, 1), "the first worker parks before the second starts");
    std::thread second([&gate, &replies] { replies[1] = gate.ask(Question{.kind = Prompt::Overwrite, .item = "two"}); });
    expect(wait_for_pending(gate, 2), "two workers park on their own prompts");
    const auto ids = gate.pending_ids();
    expect(ids.size() == 2, "both prompt ids are visible");
    if (ids.size() == 2) {
        // Answer the younger prompt first: ids exist so the host is not forced into order.
        expect(static_cast<bool>(gate.answer(ids[1], Answer{.kind = AnswerKind::Skip})), "the younger prompt takes its answer");
        expect(static_cast<bool>(gate.answer(ids[0], Answer{.kind = AnswerKind::Overwrite})), "the older prompt takes its answer");
    }
    first.join();
    second.join();
    expect(replies[0].answer.kind == AnswerKind::Overwrite, "the first worker got its own answer");
    expect(replies[1].answer.kind == AnswerKind::Skip, "the second worker got its own answer");
}

/// @brief One archive member for the hand-built legacy zip.
struct LegacyEntry {
    std::string name;
    std::string payload;
};

void put16(std::string &out, std::uint32_t value) {
    out.push_back(static_cast<char>(value & 0xFFU));
    out.push_back(static_cast<char>((value >> 8) & 0xFFU));
}

void put32(std::string &out, std::uint32_t value) {
    put16(out, value & 0xFFFFU);
    put16(out, (value >> 16) & 0xFFFFU);
}

/// @brief Hand-build a Store zip whose name bytes are exactly what the caller passes.
///
/// Needed because both our writer and python's `zipfile` always set the UTF-8 flag; a
/// legacy archive that predates the flag has no other way to be produced in a test.
void write_legacy_zip(const fs::path &path, const std::vector<LegacyEntry> &entries) {
    struct Central {
        std::uint32_t crc = 0;
        std::uint32_t size = 0;
        std::uint32_t offset = 0;
        std::string name;
    };
    std::string out;
    std::vector<Central> central;
    constexpr std::uint32_t dos_date = ((2026U - 1980U) << 9U) | (12U << 5U) | 7U;
    for (const auto &entry : entries) {
        Central record;
        const std::vector<std::uint8_t> payload_bytes(entry.payload.begin(), entry.payload.end());
        record.crc = az::codec::crc32(payload_bytes.data(), payload_bytes.size());
        record.size = static_cast<std::uint32_t>(entry.payload.size());
        record.offset = static_cast<std::uint32_t>(out.size());
        record.name = entry.name;
        put32(out, 0x04034b50U);
        put16(out, 20U);
        put16(out, 0U);  // flags: no UTF-8 bit
        put16(out, 0U);  // store
        put16(out, 0U);
        put16(out, dos_date);
        put32(out, record.crc);
        put32(out, record.size);
        put32(out, record.size);
        put16(out, static_cast<std::uint32_t>(entry.name.size()));
        put16(out, 0U);
        out += entry.name;
        out += entry.payload;
        central.push_back(std::move(record));
    }
    const auto central_offset = static_cast<std::uint32_t>(out.size());
    for (const auto &record : central) {
        put32(out, 0x02014b50U);
        put16(out, 20U);  // made by: MS-DOS, so no unix mode is implied
        put16(out, 20U);
        put16(out, 0U);
        put16(out, 0U);
        put16(out, 0U);
        put16(out, dos_date);
        put32(out, record.crc);
        put32(out, record.size);
        put32(out, record.size);
        put16(out, static_cast<std::uint32_t>(record.name.size()));
        put16(out, 0U);
        put16(out, 0U);
        put16(out, 0U);
        put16(out, 0U);
        put32(out, 0U);
        put32(out, record.offset);
        out += record.name;
    }
    const auto central_size = static_cast<std::uint32_t>(out.size()) - central_offset;
    put32(out, 0x06054b50U);
    put16(out, 0U);
    put16(out, 0U);
    put16(out, static_cast<std::uint32_t>(central.size()));
    put16(out, static_cast<std::uint32_t>(central.size()));
    put32(out, central_size);
    put32(out, central_offset);
    put16(out, 0U);
    spit(path, out);
}

/// @brief Write a Store zip through the product writer (UTF-8 names, one file each).
void build_zip(const fs::path &path, const std::vector<std::pair<std::string, std::string>> &files) {
    az::format::CreateOptions options;
    options.codec = "store";
    auto created = az::format::FormatRegistry::instance().create_writer(az::format::Format::Zip, path.string(), options);
    if (!created) {
        expect(false, "cannot create writer for " + path.string());
        return;
    }
    az::format::IArchiveWriter &writer = *created.value();
    for (const auto &file : files) {
        az::format::EntryInfo info;
        info.path = file.first;
        info.kind = az::format::EntryKind::File;
        info.size = static_cast<std::int64_t>(file.second.size());
        auto source = az::format::make_memory_reader(std::vector<std::uint8_t>(file.second.begin(), file.second.end()));
        auto added = writer.add(info, *source);
        expect(static_cast<bool>(added), "cannot add " + file.first);
    }
    expect(static_cast<bool>(writer.finish()), "archive finish: " + path.string());
}

/// @brief Run extraction with the gate attached (everything else at test defaults).
auto extract_with(const fs::path &archive, const fs::path &out, az::extract::Policy policy, Gate *gate,
                  az::extract::Control *control, az::EventStream *events) -> az::Result<az::extract::Report> {
    az::extract::Request request;
    request.archive = archive.string();
    request.options.mode = az::extract::Mode::Here;
    request.options.policy = policy;
    request.options.out_dir = out.string();
    request.options.gate = gate;
    request.control = control;
    request.events = events;
    request.task_id = 21;
    return az::extract::run(request);
}

void test_extract_overwrite_through_gate(const fs::path &dir) {
    const fs::path archive = dir / "conflict.zip";
    build_zip(archive, {{"a.txt", "new-a"}, {"b.txt", "new-b"}});
    const fs::path out = dir / "conflict_out";
    spit(out / "a.txt", "old-a");
    spit(out / "b.txt", "old-b");

    az::EventStream events;
    Recorder recorder(events);
    Gate gate(&events, 21);
    // The host answers once and asks for the choice to cover the rest of the session; the
    // second conflict must then resolve without another prompt.
    std::thread host([&gate] {
        if (!wait_for_pending(gate, 1)) {
            return;
        }
        (void)gate.answer(Answer{.kind = AnswerKind::Rename, .apply_to_all = true});
    });
    auto ran = extract_with(archive, out, az::extract::Policy::Ask, &gate, nullptr, &events);
    host.join();
    expect(static_cast<bool>(ran), "extraction with an asynchronous host succeeds");
    if (ran) {
        expect(ran.value().renamed == 2, "both conflicts were written under a fresh name");
        expect(ran.value().replaced == 0, "nothing overwrote the existing files");
    }
    expect(slurp(out / "a.txt") == "old-a" && slurp(out / "b.txt") == "old-b", "the existing files are untouched");
    expect(slurp(out / "a (2).txt") == "new-a" && slurp(out / "b (2).txt") == "new-b",
           "the new payloads landed under the renamed targets");
    expect(recorder.count(AzEventKind::NeedsOverwrite) == 1, "apply-to-all suppresses the second prompt");
    // Renaming itself warns by design (the entry did not land under its own name); what
    // must not appear is the "nobody could answer" fallback.
    const auto events_seen = recorder.all();
    const bool fallback_warned = std::any_of(events_seen.begin(), events_seen.end(), [](const AzEvent &event) {
        return event.kind == AzEventKind::Warning && event.message.find("no answer channel") != std::string::npos;
    });
    expect(!fallback_warned, "an answered conflict does not fall back to the skip-with-warning path");
}

void test_extract_codepage_through_gate(const fs::path &dir) {
    // 0x81 0x40 is structurally legal in GBK, Big5 and Shift_JIS, and decodes to a rare
    // character none of the frequency models know: the detector cannot clear 0.85, which
    // is exactly the case the prompt exists for.
    const std::string weak_name("\x81\x40", 2);
    std::vector<az::codepage::Sample> samples{{.bytes = weak_name, .flagged_utf8 = false}};
    const auto detected = az::codepage::detect(samples, 0, az::codepage::system_ansi());
    expect(detected.ambiguous(), "the fixture is below the confidence threshold as intended");
    expect(detected.cp == 936, "the best guess stays the first candidate (GBK)");

    const fs::path archive = dir / "legacy.zip";
    write_legacy_zip(archive, {{.name = weak_name, .payload = "legacy"}});
    const fs::path out = dir / "legacy_out";

    az::EventStream events;
    Recorder recorder(events);
    Gate gate(&events, 22);
    std::thread host([&gate] {
        if (!wait_for_pending(gate, 1)) {
            return;
        }
        (void)gate.answer(Answer{.kind = AnswerKind::Codepage, .payload = "950"});
    });
    auto ran = extract_with(archive, out, az::extract::Policy::Overwrite, &gate, nullptr, &events);
    host.join();
    expect(static_cast<bool>(ran), "an ambiguous legacy archive extracts once the host answers");
    if (ran) {
        expect(ran.value().name_codepage == 950, "the host's code page replaces the guess");
        expect(!ran.value().name_ambiguous, "an answered code page is not ambiguous any more");
        expect(ran.value().name_confidence == 1.0, "an explicit answer carries full confidence");
    }
    const std::string expected_name = az::codepage::decode(weak_name, 950);
    expect(fs::exists(out / to_path(expected_name)), "the decoded name reaches the disk");
    const auto prompts = recorder.all();
    const bool asked = std::any_of(prompts.begin(), prompts.end(), [](const AzEvent &event) {
        return event.kind == AzEventKind::NeedsCodepage && event.prompt != 0;
    });
    expect(asked, "the code page question was published with a prompt id");
    // A dialog must know which task is asking, so Started precedes the first prompt.
    const bool started_first =
        prompts.size() >= 2 && prompts[0].kind == AzEventKind::Started && prompts[1].kind == AzEventKind::NeedsCodepage;
    expect(started_first, "Started is published before the first prompt");
}

void test_extract_cancel_while_parked(const fs::path &dir) {
    const fs::path archive = dir / "cancel.zip";
    build_zip(archive, {{"only.txt", "payload"}});
    const fs::path out = dir / "cancel_out";
    spit(out / "only.txt", "existing");

    az::EventStream events;
    Gate gate(&events, 23);
    az::extract::Control control;
    auto report = az::Result<az::extract::Report>::failure(az::make_error(AzErrorCode::Unknown, "not run"));
    std::thread worker([&] {
        report = extract_with(archive, out, az::extract::Policy::Ask, &gate, &control, &events);
    });
    expect(wait_for_pending(gate, 1), "the task is parked on the conflict prompt");
    const auto started = std::chrono::steady_clock::now();
    control.cancel();
    worker.join();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    expect(elapsed < std::chrono::seconds{1}, "cancelling a parked task takes under a second");
    expect(static_cast<bool>(report), "a cancelled run still returns a report");
    if (report) {
        expect(report.value().cancelled, "the report says the task was cancelled");
        expect(report.value().extracted == 0, "nothing was written after the cancel");
    }
    expect(gate.cancelled(), "the control's waker reached the gate");
    expect(slurp(out / "only.txt") == "existing", "the existing file survived the cancelled prompt");
}

}  // namespace

int main() {
    az::engine_init();
    try {
        test_password_question();
        test_answer_inside_callback();
        test_timeout_does_not_poison();
        test_dismiss_releases_waiters();
        test_cancel_is_sticky();
        test_mismatched_answer_rejected();
        test_two_prompts_by_id();

        const fs::path dir = work_dir();
        test_extract_overwrite_through_gate(dir);
        test_extract_codepage_through_gate(dir);
        test_extract_cancel_while_parked(dir);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d interaction assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_interact: all assertions passed\n");
    return 0;
}
