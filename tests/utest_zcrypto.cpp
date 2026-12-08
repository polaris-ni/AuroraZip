/// @file tests/utest_zcrypto.cpp
/// @brief zip encryption tests: WinZip AE-1 write/read, AE-2 read, ZipCrypto read,
///        wrong/missing password and MAC tampering (TASK.md T2.1, 05 §1-§2, FR-SEC-02).
///
/// Two independent directions are covered here:
///  - the AE fixtures are produced by this product's writer and read back through the
///    registry, so the framing (salt | check | CTR ciphertext | HMAC) agrees with itself;
///  - the ZipCrypto fixture is built by a second implementation of the PKZIP stream
///    cipher written in this file, which only shares the published algorithm with
///    `zip.cpp` -- a wrong key schedule on either side would not decode.
/// `tools/check_zip_crypto.py` completes the loop by decrypting the writer's AE output
/// with a pure-Python AES implementation and HMAC/PBKDF2 from hashlib.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/crypto/password.h"
#include "az/format/archive.h"
#include "az/format/registry.h"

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

/// @brief Names the external gate picks up after this test finishes.
std::string archive_path(const std::string &name) {
    const std::filesystem::path dir{AZ_INTEROP_DIR};
    std::filesystem::create_directories(dir);
    return (dir / (name + ".zip")).string();
}

void init_registry() {
    az::codec::register_builtins();
    az::codec::register_thirdparty();
    az::format::FormatRegistry::instance().reset();
    az::format::register_builtin_containers();
}

/// @brief Payload with both compressible and incompressible regions.
std::vector<uint8_t> mixed_payload(int seed) {
    std::vector<uint8_t> out;
    out.reserve(6000);
    for (int i = 0; i < 400; ++i) {
        out.push_back(static_cast<uint8_t>(65 + (i % 26)));
    }
    uint32_t state = static_cast<uint32_t>(seed) + 1U;
    for (int i = 0; i < 2000; ++i) {
        state = state * 1103515245U + 12345U;
        out.push_back(static_cast<uint8_t>(state >> 16));
    }
    for (int i = 0; i < 300; ++i) {
        out.insert(out.end(), 12, static_cast<uint8_t>('x'));
    }
    return out;
}

struct EntrySpec {
    std::string name;
    std::vector<uint8_t> bytes;
};

auto write_archive(const std::string &file, const std::vector<EntrySpec> &specs, az::PasswordRef password) -> bool {
    az::format::CreateOptions options;
    options.codec = "deflate";
    options.level = 6;
    options.password = password;
    auto created = az::format::FormatRegistry::instance().create_writer(az::format::Format::Zip, file, options);
    if (!created.ok()) {
        std::fprintf(stderr, "FAIL: create_writer: %s\n", created.error().message.c_str());
        return false;
    }
    bool ok = true;
    for (const EntrySpec &spec : specs) {
        az::format::EntryInfo info;
        info.path = spec.name;
        info.kind = az::format::EntryKind::File;
        info.size = static_cast<int64_t>(spec.bytes.size());
        info.mtime = 1700000000;
        auto source = az::format::make_memory_reader(spec.bytes);
        if (auto added = created.value()->add(info, *source); !added.ok()) {
            std::fprintf(stderr, "FAIL: add %s: %s\n", spec.name.c_str(), added.error().message.c_str());
            ok = false;
        }
    }
    if (auto finished = created.value()->finish(); !finished.ok()) {
        std::fprintf(stderr, "FAIL: finish: %s\n", finished.error().message.c_str());
        ok = false;
    }
    return ok;
}

auto open_archive(const std::string &file) -> std::unique_ptr<az::format::IArchiveReader> {
    az::format::OpenOptions options;
    options.path = file;
    auto opened = az::format::FormatRegistry::instance().open_reader(az::format::Format::Zip, options);
    if (!opened.ok()) {
        std::fprintf(stderr, "  [diag] open %s: %s\n", file.c_str(), opened.error().message.c_str());
        return nullptr;
    }
    return std::move(opened.value());
}

/// @brief Open entry `idx` and drain it, keeping the first failure code.
auto read_entry(const std::string &file, std::size_t idx, az::PasswordRef password)
    -> az::Result<std::vector<uint8_t>> {
    auto reader = open_archive(file);
    if (reader == nullptr) {
        return az::Result<std::vector<uint8_t>>::failure(
            az::make_error(az::AzErrorCode::Unknown, "archive did not open"));
    }
    auto sink = reader->open_entry(idx, password);
    if (!sink.ok()) {
        return az::Result<std::vector<uint8_t>>::failure(sink.error());
    }
    std::vector<uint8_t> out;
    auto drained = az::format::drain_to_vector(*sink.value(), out);
    if (!drained.ok()) {
        return az::Result<std::vector<uint8_t>>::failure(drained.error());
    }
    return az::Result<std::vector<uint8_t>>::success(std::move(out));
}

// --------------------------------------------------------------- AE fixtures

void test_ae1_roundtrip(const az::SecureBuffer &password) {
    const std::string file = archive_path("ae1_roundtrip");
    const std::vector<EntrySpec> specs{{.name = "alpha.txt", .bytes = mixed_payload(1)},
                                       {.name = "empty.txt", .bytes = {}},
                                       {.name = "beta.bin", .bytes = mixed_payload(2)}};
    if (!write_archive(file, specs, &password)) {
        return;
    }
    auto reader = open_archive(file);
    if (reader == nullptr) {
        return;
    }
    auto listed = reader->list();
    expect(listed.ok() && listed.value().size() == specs.size(), "AE archive lists every entry");
    if (!listed.ok()) {
        return;
    }
    for (std::size_t i = 0; i < specs.size(); ++i) {
        const bool empty = specs[i].bytes.empty();
        expect(listed.value()[i].encrypted == !empty, "non-empty entries are marked encrypted");
        const auto out = read_entry(file, i, &password);
        expect(out.ok(), "AE entry decrypts with the right password");
        if (out.ok()) {
            expect(std::equal(out.value().begin(), out.value().end(), specs[i].bytes.begin(), specs[i].bytes.end()),
                   "AE payload round-trips byte-exactly");
        }
    }

    // The on-disk shape must announce method 99 plus the 0x9901 extra for encrypted
    // entries; a reader that only works on our own files would still be wrong.
    std::FILE *raw = nullptr;
#if defined(_WIN32)
    fopen_s(&raw, file.c_str(), "rb");
#else
    raw = std::fopen(file.c_str(), "rb");
#endif
    if (raw != nullptr) {
        std::vector<uint8_t> blob;
        std::array<uint8_t, 4096> chunk{};
        std::size_t got = 0;
        while ((got = std::fread(chunk.data(), 1, chunk.size(), raw)) != 0) {
            blob.insert(blob.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(got));
        }
        std::fclose(raw);
        unsigned hits = 0;
        for (std::size_t i = 0; i + 4 <= blob.size(); ++i) {
            if (blob[i] == 0x01 && blob[i + 1] == 0x99 && blob[i + 2] == 0x07 && blob[i + 3] == 0x00) {
                ++hits;
            }
        }
        expect(hits >= specs.size(), "every encrypted entry carries a 0x9901 extra");
        std::size_t first_local = blob.size();
        for (std::size_t i = 0; i + 4 <= blob.size(); ++i) {
            if (blob[i] == 0x50 && blob[i + 1] == 0x4B && blob[i + 2] == 0x03 && blob[i + 3] == 0x04) {
                first_local = i;
                break;
            }
        }
        expect(first_local != blob.size() && blob[first_local + 8] == 99 && blob[first_local + 9] == 0,
               "the first local header advertises method 99");
    }
}

void test_ae_missing_and_wrong_password(const az::SecureBuffer &password, const az::SecureBuffer &wrong) {
    const std::string file = archive_path("ae1_roundtrip");
    const auto missing = read_entry(file, 0, nullptr);
    expect(!missing.ok() && missing.error().code == az::AzErrorCode::CryptoWrongPassword,
           "no password -> crypto-wrong-password (the host prompts)");
    const auto bad = read_entry(file, 0, &wrong);
    expect(!bad.ok() && bad.error().code == az::AzErrorCode::CryptoWrongPassword,
           "wrong password -> crypto-wrong-password");
    expect(bad.ok() || bad.error().message.find("does not match") != std::string::npos,
           "the refusal names the failed check");

    // Empty entries stay plaintext, so they open without any password.
    const auto empty = read_entry(file, 1, nullptr);
    expect(empty.ok() && empty.value().empty(), "a zero-length member needs no password");
}

/// @brief Rewrite an AE-1 archive into the AE-2 shape: version 2, CRC fields zeroed.
///
/// AE-2 differs only in the extra-field version and the (unused) CRC slots; the MAC
/// covers ciphertext, so the payload stays valid and the reader must skip the CRC check.
void patch_to_ae2(const std::string &src, const std::string &dst) {
    std::FILE *in = nullptr;
#if defined(_WIN32)
    fopen_s(&in, src.c_str(), "rb");
#else
    in = std::fopen(src.c_str(), "rb");
#endif
    if (in == nullptr) {
        expect(false, "AE-2 fixture: source archive readable");
        return;
    }
    std::vector<std::uint8_t> blob;
    std::array<uint8_t, 4096> chunk{};
    std::size_t got = 0;
    while ((got = std::fread(chunk.data(), 1, chunk.size(), in)) != 0) {
        blob.insert(blob.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(got));
    }
    std::fclose(in);

    const auto u16 = [&blob](std::size_t at) {
        return static_cast<uint16_t>(blob[at] | (blob[at + 1] << 8));
    };
    const auto zero_crc = [&blob](std::size_t at) {
        std::fill(blob.begin() + static_cast<std::ptrdiff_t>(at),
                  blob.begin() + static_cast<std::ptrdiff_t>(at + 4), 0);
    };
    bool patched = false;
    for (std::size_t i = 0; i + 4 <= blob.size(); ++i) {
        const bool local = blob[i] == 0x50 && blob[i + 1] == 0x4B && blob[i + 2] == 0x03 && blob[i + 3] == 0x04;
        const bool central = blob[i] == 0x50 && blob[i + 1] == 0x4B && blob[i + 2] == 0x01 && blob[i + 3] == 0x02;
        if (!local && !central) {
            continue;
        }
        const std::size_t name_len_at = local ? i + 26 : i + 28;
        const std::size_t extra_len_at = local ? i + 28 : i + 30;
        const std::size_t fixed = local ? 30 : 46;
        const std::size_t crc_at = i + (local ? 14 : 16);
        if (i + fixed > blob.size()) {
            continue;
        }
        const std::size_t extra_at = i + fixed + u16(name_len_at);
        const std::size_t extra_len = u16(extra_len_at);
        if (extra_at + extra_len > blob.size()) {
            continue;
        }
        for (std::size_t p = extra_at; p + 4 <= extra_at + extra_len; ++p) {
            if (blob[p] == 0x01 && blob[p + 1] == 0x99 && blob[p + 2] == 0x07 && blob[p + 3] == 0x00) {
                blob[p + 4] = 2;  // version 2 = AE-2
                blob[p + 5] = 0;
                zero_crc(crc_at);
                patched = true;
            }
        }
    }
    expect(patched, "AE-2 fixture patched");

    std::FILE *out = nullptr;
#if defined(_WIN32)
    fopen_s(&out, dst.c_str(), "wb");
#else
    out = std::fopen(dst.c_str(), "wb");
#endif
    if (out == nullptr) {
        return;
    }
    std::fwrite(blob.data(), 1, blob.size(), out);
    std::fclose(out);
}

void test_ae2_read(const az::SecureBuffer &password) {
    const std::string src = archive_path("ae1_roundtrip");
    const std::string dst = archive_path("ae2_from_ae1");
    patch_to_ae2(src, dst);
    const auto out = read_entry(dst, 0, &password);
    expect(out.ok(), "AE-2 entry decrypts");
    if (out.ok()) {
        expect(out.value() == mixed_payload(1), "AE-2 payload decodes byte-exactly");
    }
    auto reader = open_archive(dst);
    if (reader != nullptr) {
        auto listed = reader->list();
        expect(listed.ok() && !listed.value()[0].has_crc, "AE-2 reports no CRC (the MAC is the integrity check)");
    }
}

/// @brief Flip the last byte of the payload MAC of the first entry.
void tamper_mac(const std::string &src, const std::string &dst) {
    std::FILE *in = nullptr;
#if defined(_WIN32)
    fopen_s(&in, src.c_str(), "rb");
#else
    in = std::fopen(src.c_str(), "rb");
#endif
    if (in == nullptr) {
        expect(false, "tamper fixture: source readable");
        return;
    }
    std::vector<uint8_t> blob;
    std::array<uint8_t, 4096> chunk{};
    std::size_t got = 0;
    while ((got = std::fread(chunk.data(), 1, chunk.size(), in)) != 0) {
        blob.insert(blob.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(got));
    }
    std::fclose(in);
    const auto u16 = [&blob](std::size_t at) { return static_cast<uint16_t>(blob[at] | (blob[at + 1] << 8)); };
    const auto u32 = [&blob](std::size_t at) {
        return static_cast<std::uint32_t>(blob[at]) | (static_cast<std::uint32_t>(blob[at + 1]) << 8) |
               (static_cast<std::uint32_t>(blob[at + 2]) << 16) | (static_cast<std::uint32_t>(blob[at + 3]) << 24);
    };
    std::size_t at = blob.size();
    for (std::size_t i = 0; i + 4 <= blob.size(); ++i) {
        if (blob[i] == 0x50 && blob[i + 1] == 0x4B && blob[i + 2] == 0x03 && blob[i + 3] == 0x04) {
            at = i;
            break;
        }
    }
    if (at != blob.size()) {
        const std::size_t packed = u32(at + 18);
        const std::size_t data = at + 30 + u16(at + 26) + u16(at + 28);
        if (packed >= 10 && data + packed <= blob.size()) {
            blob[data + packed - 1] ^= 0xFFU;  // last MAC byte
        }
    }
    std::FILE *out = nullptr;
#if defined(_WIN32)
    fopen_s(&out, dst.c_str(), "wb");
#else
    out = std::fopen(dst.c_str(), "wb");
#endif
    if (out == nullptr) {
        return;
    }
    std::fwrite(blob.data(), 1, blob.size(), out);
    std::fclose(out);
}

void test_ae_mac_tamper(const az::SecureBuffer &password) {
    const std::string src = archive_path("ae1_roundtrip");
    const std::string dst = archive_path("ae1_tampered");
    tamper_mac(src, dst);
    const auto out = read_entry(dst, 0, &password);
    expect(!out.ok(), "a flipped MAC byte is refused");
    expect(out.ok() || out.error().code == az::AzErrorCode::FormatCorrupt,
           "MAC mismatch reports format-corrupt, not a silent success");
}

// --------------------------------------------------------- ZipCrypto fixture

/// @brief Independent PKZIP stream-cipher implementation for fixture generation.
struct PkzipKeys {
    std::uint32_t key0 = 0x12345678U;
    std::uint32_t key1 = 0x23456789U;
    std::uint32_t key2 = 0x34567890U;

    static auto step(std::uint32_t crc, std::uint8_t value) -> std::uint32_t {
        crc ^= value;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1U) != 0 ? (crc >> 1) ^ 0xEDB88320U : crc >> 1;
        }
        return crc;
    }

    void update(std::uint8_t value) {
        key0 = step(key0, value);
        key1 = (key1 + (key0 & 0xFFU)) * 134775813U + 1U;
        key2 = step(key2, static_cast<std::uint8_t>(key1 >> 24));
    }

    [[nodiscard]] auto keystream() const -> std::uint8_t {
        const std::uint32_t temp = (key2 | 2U) & 0xFFFFU;
        return static_cast<std::uint8_t>((temp * (temp ^ 1U)) >> 8);
    }

    /// @brief Encrypt one byte: XOR with the keystream, then fold the *plaintext* in.
    auto encrypt(std::uint8_t plain) -> std::uint8_t {
        const std::uint8_t cipher = static_cast<std::uint8_t>(plain ^ keystream());
        update(plain);
        return cipher;
    }
};

auto deflate_bytes(const std::vector<uint8_t> &input) -> std::vector<uint8_t> {
    const auto *backend = az::codec::Registry::instance().find(az::codec::Algorithm::Deflate);
    if (backend == nullptr) {
        return {};
    }
    auto encoder = backend->create_encoder(6);
    if (!encoder.ok()) {
        return {};
    }
    std::vector<uint8_t> out;
    if (!encoder.value()->push(input.data(), input.size(), out).ok()) {
        return {};
    }
    if (!encoder.value()->finish(out).ok()) {
        return {};
    }
    return out;
}

struct BuildEntry {
    std::string name;
    std::vector<uint8_t> plain;
    std::vector<uint8_t> stored;
    std::uint16_t method = 0;
};

auto build_zipcrypto(const std::string &file, const std::vector<BuildEntry> &entries, const std::string &password)
    -> bool {
    std::vector<std::uint8_t> out;
    std::vector<std::uint32_t> offsets;
    const auto u16 = [](std::vector<std::uint8_t> &v, std::uint16_t value) {
        v.push_back(static_cast<std::uint8_t>(value));
        v.push_back(static_cast<std::uint8_t>(value >> 8));
    };
    const auto u32 = [](std::vector<std::uint8_t> &v, std::uint32_t value) {
        v.push_back(static_cast<std::uint8_t>(value));
        v.push_back(static_cast<std::uint8_t>(value >> 8));
        v.push_back(static_cast<std::uint8_t>(value >> 16));
        v.push_back(static_cast<std::uint8_t>(value >> 24));
    };

    struct Central {
        std::string name;
        std::uint16_t method = 0;
        std::uint32_t crc = 0;
        std::uint32_t packed = 0;
        std::uint32_t unpacked = 0;
        std::uint32_t offset = 0;
    };
    std::vector<Central> centrals;

    for (const BuildEntry &entry : entries) {
        // Each entry starts from a fresh key schedule: the 12-byte header is per entry.
        PkzipKeys keys;
        for (const char ch : password) {
            keys.update(static_cast<std::uint8_t>(ch));
        }
        const std::uint32_t crc = az::codec::crc32(entry.plain.data(), entry.plain.size());
        std::vector<std::uint8_t> payload = entry.stored;
        if (payload.empty()) {
            payload = entry.plain;
        }
        // 12-byte header: 11 filler bytes plus the check byte (CRC high byte).
        std::array<std::uint8_t, 12> header{};
        for (std::size_t i = 0; i < 11; ++i) {
            header[i] = static_cast<std::uint8_t>(0x30U + i * 7U);
        }
        header[11] = static_cast<std::uint8_t>(crc >> 24);
        std::array<std::uint8_t, 12> enc_header{};
        for (std::size_t i = 0; i < header.size(); ++i) {
            enc_header[i] = keys.encrypt(header[i]);
        }
        std::vector<std::uint8_t> enc_payload(payload.size());
        for (std::size_t i = 0; i < payload.size(); ++i) {
            enc_payload[i] = keys.encrypt(payload[i]);
        }

        const std::uint32_t offset = static_cast<std::uint32_t>(out.size());
        const std::uint32_t packed = static_cast<std::uint32_t>(enc_header.size() + enc_payload.size());
        u32(out, 0x04034B50U);
        u16(out, 20);
        u16(out, 0x0801);  // encrypted + UTF-8 names
        u16(out, entry.method);
        u16(out, 0);
        u16(out, 0);
        u32(out, crc);
        u32(out, packed);
        u32(out, static_cast<std::uint32_t>(entry.plain.size()));
        u16(out, static_cast<std::uint16_t>(entry.name.size()));
        u16(out, 0);
        out.insert(out.end(), entry.name.begin(), entry.name.end());
        out.insert(out.end(), enc_header.begin(), enc_header.end());
        out.insert(out.end(), enc_payload.begin(), enc_payload.end());

        centrals.push_back(Central{.name = entry.name,
                                   .method = entry.method,
                                   .crc = crc,
                                   .packed = packed,
                                   .unpacked = static_cast<std::uint32_t>(entry.plain.size()),
                                   .offset = offset});
    }

    const std::uint32_t cd_offset = static_cast<std::uint32_t>(out.size());
    for (const Central &record : centrals) {
        u32(out, 0x02014B50U);
        u16(out, 0x0314);  // unix host, version 2.0
        u16(out, 20);
        u16(out, 0x0801);
        u16(out, record.method);
        u16(out, 0);
        u16(out, 0);
        u32(out, record.crc);
        u32(out, record.packed);
        u32(out, record.unpacked);
        u16(out, static_cast<std::uint16_t>(record.name.size()));
        u16(out, 0);
        u16(out, 0);
        u16(out, 0);
        u16(out, 0);
        u32(out, 0x81A40000U);  // 0644 regular file
        u32(out, record.offset);
        out.insert(out.end(), record.name.begin(), record.name.end());
    }
    const std::uint32_t cd_size = static_cast<std::uint32_t>(out.size()) - cd_offset;
    u32(out, 0x06054B50U);
    u16(out, 0);
    u16(out, 0);
    u16(out, static_cast<std::uint16_t>(centrals.size()));
    u16(out, static_cast<std::uint16_t>(centrals.size()));
    u32(out, cd_size);
    u32(out, cd_offset);
    u16(out, 0);

    std::FILE *handle = nullptr;
#if defined(_WIN32)
    fopen_s(&handle, file.c_str(), "wb");
#else
    handle = std::fopen(file.c_str(), "wb");
#endif
    if (handle == nullptr) {
        return false;
    }
    const bool wrote = std::fwrite(out.data(), 1, out.size(), handle) == out.size();
    std::fclose(handle);
    return wrote;
}

void test_zipcrypto_read(const std::string &password_text) {
    const std::string file = archive_path("zipcrypto_store");
    const std::vector<uint8_t> stored = mixed_payload(3);
    const std::vector<uint8_t> raw = mixed_payload(4);
    std::vector<uint8_t> deflated = deflate_bytes(raw);
    if (deflated.empty()) {
        std::fprintf(stderr, "SKIP: deflate backend unavailable for the ZipCrypto fixture\n");
        return;
    }
    const std::vector<BuildEntry> entries{{.name = "store.txt", .plain = stored, .stored = {}, .method = 0},
                                          {.name = "deflate.txt", .plain = raw, .stored = deflated, .method = 8}};
    if (!build_zipcrypto(file, entries, password_text)) {
        expect(false, "ZipCrypto fixture written");
        return;
    }
    const az::SecureBuffer password(password_text);

    auto reader = open_archive(file);
    if (reader == nullptr) {
        return;
    }
    auto listed = reader->list();
    expect(listed.ok() && listed.value().size() == 2, "ZipCrypto fixture lists both entries");
    if (!listed.ok()) {
        return;
    }
    expect(listed.value()[0].encrypted && listed.value()[1].encrypted, "ZipCrypto entries report encrypted");

    const auto first = read_entry(file, 0, &password);
    expect(first.ok() && first.value() == stored, "stored ZipCrypto entry decrypts byte-exactly");
    const auto second = read_entry(file, 1, &password);
    expect(second.ok() && second.value() == raw, "deflated ZipCrypto entry decrypts and inflates byte-exactly");

    const az::SecureBuffer wrong("wrong-password");
    const auto refused = read_entry(file, 0, &wrong);
    expect(!refused.ok() && refused.error().code == az::AzErrorCode::CryptoWrongPassword,
           "ZipCrypto wrong password -> crypto-wrong-password");
    const auto missing = read_entry(file, 0, nullptr);
    expect(!missing.ok() && missing.error().code == az::AzErrorCode::CryptoWrongPassword,
           "ZipCrypto without a password -> crypto-wrong-password");
}

void test_writer_refuses_empty_password() {
    az::SecureBuffer empty;
    const az::format::CreateOptions options{.password = &empty};
    const auto created = az::format::FormatRegistry::instance().create_writer(
        az::format::Format::Zip, archive_path("refused_empty_password"), options);
    expect(!created.ok() && created.error().code == az::AzErrorCode::CliOptionInvalid,
           "an empty password is refused instead of sealing an archive with nothing");
}

}  // namespace

/// @brief Test entry.
auto main() -> int {
    init_registry();
    if (!az::format::FormatRegistry::instance().has_reader(az::format::Format::Zip) ||
        !az::format::FormatRegistry::instance().has_writer(az::format::Format::Zip)) {
        std::fprintf(stderr, "SKIP utest_zcrypto: zip backend not linked\n");
        return 0;
    }

    const az::SecureBuffer password("aurora-ae-256-test");
    const az::SecureBuffer wrong("aurora-ae-256-wrong");

    test_writer_refuses_empty_password();
    test_ae1_roundtrip(password);
    test_ae_missing_and_wrong_password(password, wrong);
    test_ae2_read(password);
    test_ae_mac_tamper(password);
    test_zipcrypto_read("aurora-zipcrypto-test");

    if (g_failures != 0) {
        std::fprintf(stderr, "utest_zcrypto: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("utest_zcrypto: all checks passed\n");
    return 0;
}
