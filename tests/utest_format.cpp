/// @file tests/utest_format.cpp
/// @brief Container abstraction and format registry tests (TASK.md T1.2, 01 §2).
///
/// The RAR ban is asserted against the registry itself, not only the caps table: a
/// *working* writer stub must still be refused for Rar4/Rar5, which is what makes the
/// "no create path" claim structural (01 §2, AGENTS.md rule 7).

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/format/archive.h"
#include "az/format/registry.h"

namespace {

int g_failures = 0;

void expect(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

// ---- stubs exercising the interfaces ---------------------------------------

/// @brief Minimal reader so the abstract base is proven constructible and callable.
class StubReader final : public az::format::IArchiveReader {
  public:
    auto list() -> az::Result<std::vector<az::format::EntryInfo>> override {
        az::format::EntryInfo info;
        info.path = "hello.txt";
        info.size = 5;
        info.has_crc = true;
        info.crc32 = az::codec::crc32(reinterpret_cast<const uint8_t *>("hello"), 5);
        return az::Result<std::vector<az::format::EntryInfo>>::success(std::vector<az::format::EntryInfo>{info});
    }
    auto open_entry(std::size_t idx, const az::PasswordRef &)
        -> az::Result<std::unique_ptr<az::format::DecompressSink>> override {
        if (idx != 0) {
            return az::Result<std::unique_ptr<az::format::DecompressSink>>::failure(
                az::make_error(az::AzErrorCode::JobspecInvalid, "stub has one entry"));
        }
        return az::Result<std::unique_ptr<az::format::DecompressSink>>::success(
            std::make_unique<StubSink>("hello"));
    }
    [[nodiscard]] auto meta() const -> az::Result<az::format::ArchiveMeta> override {
        az::format::ArchiveMeta m;
        m.format = az::format::Format::Tar;
        m.entry_count = 1;
        m.total_size = 5;
        return az::Result<az::format::ArchiveMeta>::success(m);
    }

    /// @brief Sink that replays fixed plaintext and validates CRC in finish().
    class StubSink final : public az::format::DecompressSink {
      public:
        explicit StubSink(std::string text) : text_(std::move(text)) {}
        auto read(uint8_t *out, std::size_t want, std::size_t &got) -> az::Result<void> override {
            const std::size_t left = text_.size() - pos_;
            got = want < left ? want : left;
            std::memcpy(out, text_.data() + pos_, got);
            pos_ += got;
            return az::Result<void>::success();
        }
        auto finish() -> az::Result<void> override {
            const uint32_t crc = az::codec::crc32(reinterpret_cast<const uint8_t *>(text_.data()), text_.size());
            if (crc != az::codec::crc32(reinterpret_cast<const uint8_t *>("hello"), 5)) {
                return az::Result<void>::failure(az::make_error(az::AzErrorCode::FormatCorrupt, "stub crc mismatch"));
            }
            return az::Result<void>::success();
        }
        [[nodiscard]] auto bytes_done() const noexcept -> uint64_t override { return pos_; }

      private:
        std::string text_;
        std::size_t pos_ = 0;
    };
};

/// @brief Minimal writer counting adds; proves the interface is implementable.
class StubWriter final : public az::format::IArchiveWriter {
  public:
    auto add(const az::format::EntryInfo &info, az::format::ByteReader &source) -> az::Result<void> override {
        uint8_t scratch[4096];
        std::size_t got = 0;
        do {
            if (auto stepped = source.read(scratch, sizeof(scratch), got); !stepped) {
                return stepped;
            }
            bytes_ += got;
        } while (got != 0);
        ++count_;
        return info.path.empty() ? az::Result<void>::failure(
                                       az::make_error(az::AzErrorCode::JobspecInvalid, "entry path empty"))
                                 : az::Result<void>::success();
    }
    auto finish() -> az::Result<void> override {
        finished_ = true;
        return az::Result<void>::success();
    }
    int count_ = 0;
    uint64_t bytes_ = 0;
    bool finished_ = false;
};

auto make_stub_reader(const az::format::OpenOptions &) -> az::Result<std::unique_ptr<az::format::IArchiveReader>> {
    return az::Result<std::unique_ptr<az::format::IArchiveReader>>::success(std::make_unique<StubReader>());
}

auto make_stub_writer(const std::string &, const az::format::CreateOptions &)
    -> az::Result<std::unique_ptr<az::format::IArchiveWriter>> {
    return az::Result<std::unique_ptr<az::format::IArchiveWriter>>::success(std::make_unique<StubWriter>());
}

// ---- registry ---------------------------------------------------------------

void test_writer_gate_is_structural() {
    auto &reg = az::format::FormatRegistry::instance();
    reg.reset();

    // Even a perfectly working writer factory must be refused for RAR and decode-only
    // containers: the ban is enforced at registration, not by convention.
    expect(!reg.register_writer(az::format::Format::Rar4, make_stub_writer).ok(), "Rar4 writer refused");
    expect(!reg.register_writer(az::format::Format::Rar5, make_stub_writer).ok(), "Rar5 writer refused");
    expect(!reg.register_writer(az::format::Format::Cab, make_stub_writer).ok(), "Cab writer refused");
    expect(!reg.register_writer(az::format::Format::Iso, make_stub_writer).ok(), "Iso writer refused");
    expect(!reg.has_writer(az::format::Format::Rar4), "Rar4 has no writer entry");

    expect(reg.register_writer(az::format::Format::Zip, make_stub_writer).ok(), "zip writer accepted");
    expect(reg.register_writer(az::format::Format::SevenZip, make_stub_writer).ok(), "7z writer accepted");

    const auto writable = reg.writable_formats();
    expect(std::find(writable.begin(), writable.end(), "rar") == writable.end() &&
               std::find(writable.begin(), writable.end(), "rar5") == writable.end(),
           "writable list never contains rar");

    // create_writer for RAR fails even though the request is otherwise well-formed.
    auto attempt = reg.create_writer(az::format::Format::Rar5, "out.rar", {});
    expect(!attempt.ok() && attempt.error().code == az::AzErrorCode::FormatUnsupported,
           "create_writer(rar) reports format-unsupported");

    reg.reset();
}

void test_reader_registration_rules() {
    auto &reg = az::format::FormatRegistry::instance();
    reg.reset();

    // A reader for a format whose caps deny extraction would make the capability
    // report lie, so registration rejects it.
    expect(!reg.register_reader(az::format::Format::Unknown, make_stub_reader).ok(), "unknown reader refused");
    expect(!reg.register_reader(az::format::Format::Rar5, nullptr).ok(), "null factory refused");

    expect(reg.register_reader(az::format::Format::Tar, make_stub_reader).ok(), "tar reader accepted");
    expect(reg.has_reader(az::format::Format::Tar), "tar reports readable");
    expect(!reg.has_reader(az::format::Format::Zip), "zip reader not yet registered");

    // Empty path is caught before the factory runs.
    az::format::OpenOptions bad;
    expect(!reg.open_reader(az::format::Format::Tar, bad).ok(), "empty archive path rejected");

    // Unregistered-but-readable formats say the implementation has not landed.
    az::format::OpenOptions ok;
    ok.path = "x.zip";
    auto miss = reg.open_reader(az::format::Format::Zip, ok);
    expect(!miss.ok() && miss.error().code == az::AzErrorCode::FormatUnsupported, "unregistered zip reader honest");

    const auto readable = reg.readable_formats();
    expect(readable.size() == 1 && readable[0] == "tar", "readable list reflects registrations");

    reg.reset();
}

void test_registered_objects_work() {
    auto &reg = az::format::FormatRegistry::instance();
    reg.reset();
    expect(reg.register_reader(az::format::Format::Tar, make_stub_reader).ok(), "reader registered");
    expect(reg.register_writer(az::format::Format::Tar, make_stub_writer).ok(), "writer registered");

    az::format::OpenOptions opts;
    opts.path = "t.tar";
    auto opened = reg.open_reader(az::format::Format::Tar, opts);
    expect(static_cast<bool>(opened), "open_reader produced an object");
    if (opened) {
        auto entries = opened.value()->list();
        expect(static_cast<bool>(entries) && entries.value().size() == 1 && entries.value()[0].path == "hello.txt",
               "list() surfaces entry metadata");

        auto meta = opened.value()->meta();
        expect(static_cast<bool>(meta) && meta.value().format == az::format::Format::Tar &&
                   meta.value().entry_count == 1,
               "meta() is the -i data source");
        expect(!opened.value()->supports_repair(), "stub honestly reports no repair path");

        auto sink = opened.value()->open_entry(0, nullptr);
        expect(static_cast<bool>(sink), "open_entry produced a sink");
        if (sink) {
            std::vector<uint8_t> out;
            auto drained = az::format::drain_to_vector(*sink.value(), out);
            expect(static_cast<bool>(drained) && std::string(out.begin(), out.end()) == "hello",
                   "drain_to_vector collects plaintext through the interface");
        }
        auto bad_idx = opened.value()->open_entry(9, nullptr);
        expect(!bad_idx.ok(), "out-of-range entry index rejected");
    }

    auto writer = reg.create_writer(az::format::Format::Tar, "out.tar", {});
    expect(static_cast<bool>(writer), "create_writer produced an object");
    if (writer) {
        az::format::EntryInfo info;
        info.path = "hello.txt";
        auto source = az::format::make_memory_reader(std::vector<uint8_t>{'h', 'e', 'l', 'l', 'o'});
        auto added = writer.value()->add(info, *source);
        expect(static_cast<bool>(added), "add() pulls the whole payload");
        auto pathless = az::format::make_memory_reader({});
        az::format::EntryInfo bad;
        expect(!writer.value()->add(bad, *pathless).ok(), "empty entry path rejected by add");
        expect(static_cast<bool>(writer.value()->finish()), "finish() closes the container");
    }
    reg.reset();
}

// ---- helpers ----------------------------------------------------------------

void test_memory_reader() {
    std::vector<uint8_t> data;
    data.reserve(100);
    for (int i = 0; i < 100; ++i) {
        data.push_back(static_cast<uint8_t>(i));
    }
    auto reader = az::format::make_memory_reader(data);
    uint8_t buffer[64];

    std::size_t got = 0;
    expect(reader->read(buffer, 64, got) && got == 64, "first chunk full");
    expect(buffer[0] == 0 && buffer[63] == 63, "bytes handed back unmodified");
    expect(reader->read(buffer, 64, got) && got == 36, "second chunk short at end");
    expect(reader->read(buffer, 64, got) && got == 0, "EOF reports zero");

    auto empty = az::format::make_memory_reader({});
    expect(empty->read(buffer, 8, got) && got == 0, "empty reader yields nothing");
}

void test_ensure_extractable() {
    expect(az::format::ensure_extractable("").ok(), "empty means infer, passes");
    expect(az::format::ensure_extractable("zip").ok(), "zip extractable");
    expect(az::format::ensure_extractable("rar").ok(), "rar still extractable (read-only format)");
    expect(!az::format::ensure_extractable("nonsense").ok(), "unknown slug rejected");
}

void test_builtin_registration_is_honest() {
    auto &reg = az::format::FormatRegistry::instance();
    reg.reset();
    az::format::register_builtin_containers();
    // The landed set (TASK.md T1.3-T1.5) must appear; containers whose tasks have not
    // landed (T1.7 rar, T1.2 br/lz4) may not claim a factory. The RAR gate is structural:
    // no writer row for it can ever exist.
    const auto readable = reg.readable_formats();
    const auto writable = reg.writable_formats();
    const std::vector<const char *> landed_readers = {"7z", "zip", "tar", "gz", "bz2", "xz", "zstd"};
    for (const char *slug : landed_readers) {
        expect(std::find(readable.begin(), readable.end(), slug) != readable.end(),
               (std::string{slug} + " reader registered once its sources link").c_str());
        expect(std::find(writable.begin(), writable.end(), slug) != writable.end(),
               (std::string{slug} + " writer registered once its sources link").c_str());
    }
    // T1.6 wide-format batches: read-only containers, no writer row exists for them.
    const std::vector<const char *> read_only = {"cab", "rpm", "deb", "iso", "cpio", "ar", "msi", "chm", "wim"};
    for (const char *slug : read_only) {
        expect(std::find(readable.begin(), readable.end(), slug) != readable.end(),
               (std::string{slug} + " reader registered with the wide-format batch").c_str());
        expect(std::find(writable.begin(), writable.end(), slug) == writable.end(),
               (std::string{slug} + " has no writer").c_str());
    }
    // T1.7: the RAR readers appear once the unRAR backend is linked; a writer row still
    // cannot exist for either generation (AGENTS.md rule 7).
    if (reg.has_reader(az::format::Format::Rar4)) {
        expect(std::find(readable.begin(), readable.end(), "rar") != readable.end(),
               "rar reader registered with the unRAR backend");
        expect(std::find(readable.begin(), readable.end(), "rar5") != readable.end(),
               "rar5 reader registered with the unRAR backend");
    }
    expect(std::find(writable.begin(), writable.end(), "rar") == writable.end(), "rar has no writer");
    expect(std::find(writable.begin(), writable.end(), "rar5") == writable.end(), "rar5 has no writer");
    const std::vector<const char *> not_landed = {"br", "lz4"};
    for (const char *slug : not_landed) {
        expect(std::find(readable.begin(), readable.end(), slug) == readable.end(),
               (std::string{slug} + " stays unregistered before its task lands").c_str());
        expect(std::find(writable.begin(), writable.end(), slug) == writable.end(),
               (std::string{slug} + " has no writer").c_str());
    }
    az::format::register_builtin_containers();  // idempotent
    expect(reg.readable_formats() == readable, "re-registration stays idempotent");
    // The registered 7z reader must refuse a missing file rather than crash (01 §9).
    az::format::OpenOptions missing;
    missing.path = "definitely-not-here-9182.7z";
    expect(!reg.open_reader(az::format::Format::SevenZip, missing).ok(), "missing 7z file rejected");
    reg.reset();
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    try {
        test_writer_gate_is_structural();
        test_reader_registration_rules();
        test_registered_objects_work();
        test_memory_reader();
        test_ensure_extractable();
        test_builtin_registration_is_honest();
    } catch (const std::exception &e) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", e.what());
        ++g_failures;
    } catch (...) {
        std::fprintf(stderr, "FAIL: unexpected non-standard exception\n");
        ++g_failures;
    }

    if (g_failures == 0) {
        std::printf("utest_format: all checks passed\n");
    }
    return g_failures;
}
