/// @file tests/utest_z7crypto.cpp
/// @brief 7z AES-256 tests: writer output, real 7-Zip fixtures, wrong/missing password
///        (TASK.md T2.1 batch 2, 05 §1-§2, FR-SEC-02).
///
/// Three independent directions:
///  - this product's writer creates AES archives (content-only and `-mhe`-style header
///    encryption) and the reader extracts them;
///  - fixtures `tests/corpus/sevenz_7z_aes_content.7z` and `..._header.7z` were written by
///    real 7-Zip 26.01, so the reader is graded by another producer;
///  - `tools/check_7z_crypto.py` runs the same writer outputs through 7z.exe when one is
///    installed, closing the loop on our side of the format.
///
/// The archives carry `alpha.txt` (1000 × 'A') and `beta.txt` (500 × 'B'); the password is
/// `aurora-7z-aes-test`. The two fixtures were produced by real 7-Zip 26.01:
///   7z a -t7z -mLZMA2 -p"aurora-7z-aes-test" sevenz_7z_aes_content.7z alpha.txt beta.txt
///   7z a -t7z -mLZMA2 -mhe=on -p"aurora-7z-aes-test" sevenz_7z_aes_header.7z alpha.txt beta.txt

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "az/codec/codec.h"
#include "az/crypto/password.h"
#include "az/format/archive.h"
#include "az/format/registry.h"

#ifndef AZ_REPO_ROOT
#define AZ_REPO_ROOT "."
#endif
#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

namespace {

int g_failures = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 断言计数按本测试框架惯例集中一处

void expect(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

constexpr std::string_view kPassword = "aurora-7z-aes-test";

std::vector<uint8_t> repeated(char byte, std::size_t count) { return std::vector<uint8_t>(count, static_cast<uint8_t>(byte)); }

void init_registry() {
    az::codec::register_builtins();
    az::codec::register_thirdparty();
    az::format::FormatRegistry::instance().reset();
    az::format::register_builtin_containers();
}

struct Item {
    std::string path;
    std::vector<uint8_t> bytes;
};

/// @brief Create one encrypted 7z archive through the registry.
auto write_encrypted(const std::string &file, const std::vector<Item> &items, const az::SecureBuffer &password,
                     bool encrypt_header) -> bool {
    az::format::CreateOptions options;
    options.codec = "lzma2";
    options.level = 5;
    options.password = &password;
    options.encrypt_header = encrypt_header;
    auto created = az::format::FormatRegistry::instance().create_writer(az::format::Format::SevenZip, file, options);
    if (!created.ok()) {
        std::fprintf(stderr, "FAIL: create_writer: %s\n", created.error().message.c_str());
        return false;
    }
    for (const Item &item : items) {
        az::format::EntryInfo info;
        info.path = item.path;
        info.kind = az::format::EntryKind::File;
        info.size = static_cast<int64_t>(item.bytes.size());
        info.mtime = 1700000000;
        auto source = az::format::make_memory_reader(item.bytes);
        if (auto added = created.value()->add(info, *source); !added.ok()) {
            std::fprintf(stderr, "FAIL: add %s: %s\n", item.path.c_str(), added.error().message.c_str());
            return false;
        }
    }
    if (auto finished = created.value()->finish(); !finished.ok()) {
        std::fprintf(stderr, "FAIL: finish: %s\n", finished.error().message.c_str());
        return false;
    }
    return true;
}

auto open_archive(const std::string &file, az::PasswordRef password)
    -> std::unique_ptr<az::format::IArchiveReader> {
    az::format::OpenOptions options;
    options.path = file;
    options.password = password;
    auto opened = az::format::FormatRegistry::instance().open_reader(az::format::Format::SevenZip, options);
    if (!opened.ok()) {
        std::fprintf(stderr, "  [diag] open %s: %s\n", file.c_str(), opened.error().message.c_str());
        return nullptr;
    }
    return std::move(opened.value());
}

auto open_archive_error(const std::string &file, az::PasswordRef password) -> az::Error {
    az::format::OpenOptions options;
    options.path = file;
    options.password = password;
    auto opened = az::format::FormatRegistry::instance().open_reader(az::format::Format::SevenZip, options);
    if (opened.ok()) {
        return az::Error{};
    }
    return opened.error();
}

auto extract(az::format::IArchiveReader &reader, const std::string &path, az::PasswordRef password)
    -> std::vector<uint8_t> {
    auto listed = reader.list();
    if (!listed.ok()) {
        std::fprintf(stderr, "FAIL: list: %s\n", listed.error().message.c_str());
        return {};
    }
    std::size_t index = listed.value().size();
    for (std::size_t i = 0; i < listed.value().size(); ++i) {
        if (listed.value()[i].path == path) {
            index = i;
            break;
        }
    }
    if (index == listed.value().size()) {
        std::fprintf(stderr, "FAIL: %s absent from listing\n", path.c_str());
        return {};
    }
    auto sink = reader.open_entry(index, password);
    if (!sink.ok()) {
        std::fprintf(stderr, "FAIL: open_entry(%s): %s\n", path.c_str(), sink.error().message.c_str());
        return {};
    }
    std::vector<uint8_t> out;
    if (auto drained = az::format::drain_to_vector(*sink.value(), out); !drained.ok()) {
        std::fprintf(stderr, "FAIL: extract(%s): %s\n", path.c_str(), drained.error().message.c_str());
        return {};
    }
    return out;
}

void test_writer_roundtrip(bool encrypt_header, const std::string &name) {
    init_registry();
    const std::string file = (std::filesystem::path{AZ_INTEROP_DIR} / name).string();
    std::filesystem::create_directories(std::filesystem::path{AZ_INTEROP_DIR});
    const std::vector<Item> items = {{.path = "alpha.txt", .bytes = repeated('A', 1000)},
                                     {.path = "beta.txt", .bytes = repeated('B', 500)}};
    const az::SecureBuffer password{kPassword};
    if (!write_encrypted(file, items, password, encrypt_header)) {
        return;
    }
    auto reader = open_archive(file, &password);
    expect(reader != nullptr, encrypt_header ? "header-encrypted archive opens" : "content-encrypted archive opens");
    if (reader == nullptr) {
        return;
    }
    for (const Item &item : items) {
        const auto out = extract(*reader, item.path, &password);
        expect(out == item.bytes, "encrypted entry decodes byte-exact");
    }
}

void test_missing_password() {
    init_registry();
    const std::vector<Item> items = {{.path = "alpha.txt", .bytes = repeated('A', 1000)}};
    const az::SecureBuffer password{kPassword};
    const std::string content = (std::filesystem::path{AZ_INTEROP_DIR} / "missing_pwd_content.7z").string();
    const std::string header = (std::filesystem::path{AZ_INTEROP_DIR} / "missing_pwd_header.7z").string();
    std::filesystem::create_directories(std::filesystem::path{AZ_INTEROP_DIR});
    if (!write_encrypted(content, items, password, false) || !write_encrypted(header, items, password, true)) {
        return;
    }

    // Content-only: names stay readable; the password is demanded at open_entry.
    auto reader = open_archive(content, nullptr);
    expect(reader != nullptr, "content-encrypted archive lists without a password");
    if (reader != nullptr) {
        auto listed = reader->list();
        expect(listed.ok() && listed.value().size() == 1, "names visible without a password");
        auto sink = reader->open_entry(0, nullptr);
        expect(!sink.ok() && sink.error().code == az::AzErrorCode::CryptoWrongPassword,
               "open_entry without a password reports CryptoWrongPassword");
    }

    // Header-encrypted: names are unavailable, so open itself must ask for the password.
    const auto error = open_archive_error(header, nullptr);
    expect(error.code == az::AzErrorCode::CryptoHeadEncrypted,
           "header-encrypted archive without a password reports CryptoHeadEncrypted");
}

void test_wrong_password() {
    init_registry();
    const std::vector<Item> items = {{.path = "alpha.txt", .bytes = repeated('A', 1000)}};
    const az::SecureBuffer right{kPassword};
    const az::SecureBuffer wrong{"not-the-password"};
    const std::string content = (std::filesystem::path{AZ_INTEROP_DIR} / "wrong_pwd_content.7z").string();
    const std::string header = (std::filesystem::path{AZ_INTEROP_DIR} / "wrong_pwd_header.7z").string();
    std::filesystem::create_directories(std::filesystem::path{AZ_INTEROP_DIR});
    if (!write_encrypted(content, items, right, false) || !write_encrypted(header, items, right, true)) {
        return;
    }
    const auto header_error = open_archive_error(header, &wrong);
    expect(header_error.code == az::AzErrorCode::CryptoWrongPassword,
           "wrong password on an encrypted header reports CryptoWrongPassword");

    auto reader = open_archive(content, nullptr);
    expect(reader != nullptr, "content-encrypted archive opens before the password is used");
    if (reader != nullptr) {
        auto sink = reader->open_entry(0, &wrong);
        if (sink.ok()) {
            std::vector<uint8_t> out;
            auto drained = az::format::drain_to_vector(*sink.value(), out);
            expect(!drained.ok() && drained.error().code == az::AzErrorCode::CryptoWrongPassword,
                   "wrong password fails extraction with CryptoWrongPassword");
        } else {
            expect(sink.error().code == az::AzErrorCode::CryptoWrongPassword,
                   "wrong password reports CryptoWrongPassword");
        }
    }
}

void test_option_refusals() {
    init_registry();
    const std::string file = (std::filesystem::path{AZ_INTEROP_DIR} / "refused.7z").string();
    az::format::CreateOptions options;
    options.codec = "lzma2";
    const az::SecureBuffer empty{""};
    options.password = &empty;
    auto rejected = az::format::FormatRegistry::instance().create_writer(az::format::Format::SevenZip, file, options);
    expect(!rejected.ok() && rejected.error().code == az::AzErrorCode::CliOptionInvalid,
           "empty 7z password is rejected");

    const az::SecureBuffer password{kPassword};
    options.password = &password;
    options.codec = "bcj2";
    auto bcj2 = az::format::FormatRegistry::instance().create_writer(az::format::Format::SevenZip, file, options);
    expect(!bcj2.ok() && bcj2.error().code == az::AzErrorCode::FormatUnsupported,
           "bcj2 with a password is refused instead of emitting an untested graph");

    options.codec = "lzma2";
    options.password = nullptr;
    options.encrypt_header = true;
    auto header = az::format::FormatRegistry::instance().create_writer(az::format::Format::SevenZip, file, options);
    expect(!header.ok() && header.error().code == az::AzErrorCode::CliOptionInvalid,
           "header encryption without a password is rejected");
}

void test_seven_zip_fixtures() {
    init_registry();
    const az::SecureBuffer password{kPassword};
    const std::filesystem::path root{AZ_REPO_ROOT};
    struct Fixture {
        const char *file;
        bool header_encrypted;
        const char *label;
    };
    const Fixture fixtures[] = {
        {.file = "sevenz_7z_aes_content.7z", .header_encrypted = false, .label = "content"},
        {.file = "sevenz_7z_aes_header.7z", .header_encrypted = true, .label = "header"},
    };
    for (const Fixture &fixture : fixtures) {
        const std::string path = (root / "tests" / "corpus" / fixture.file).string();
        auto reader = open_archive(path, &password);
        expect(reader != nullptr, "real 7-Zip fixture opens with the password");
        if (reader == nullptr) {
            continue;
        }
        auto meta = reader->meta();
        expect(meta.ok() && meta.value().encrypted_names == fixture.header_encrypted,
               fixture.header_encrypted ? "meta reports encrypted names" : "meta names stay clear");
        const auto alpha = extract(*reader, "alpha.txt", &password);
        expect(alpha == repeated('A', 1000), "real 7-Zip payload decrypts byte-exact (alpha.txt)");
        const auto beta = extract(*reader, "beta.txt", &password);
        expect(beta == repeated('B', 500), "real 7-Zip payload decrypts byte-exact (beta.txt)");
        std::fprintf(stderr, "  [info] %s fixture verified\n", fixture.label);
    }

    const az::SecureBuffer wrong{"not-the-password"};
    const std::string header_path = (root / "tests" / "corpus" / "sevenz_7z_aes_header.7z").string();
    const auto error = open_archive_error(header_path, &wrong);
    expect(error.code == az::AzErrorCode::CryptoWrongPassword,
           "real header-encrypted fixture rejects a wrong password");
}

}  // namespace

auto main() -> int {
    test_writer_roundtrip(false, "content_aes.7z");
    test_writer_roundtrip(true, "header_aes.7z");
    test_missing_password();
    test_wrong_password();
    test_option_refusals();
    test_seven_zip_fixtures();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d 7z AES check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("7z AES checks passed\n");
    return 0;
}
