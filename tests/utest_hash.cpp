/// @file tests/utest_hash.cpp
/// @brief Digest registry tests (TASK.md T1.15, FR-TOOL-02, 01 §10).
///
/// Every algorithm is pinned against published vectors for four inputs that matter:
/// the empty string, the RFC "abc" triplet, a 1024-byte pattern (one full BLAKE3 chunk),
/// and a 102400-byte pattern (100 chunks, so the tree merges and the root output runs).
/// The same inputs are fed through one-shot and through deliberately awkward chunk
/// boundaries, because a streaming hash that only agrees on whole buffers is not a hash.

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "az/tools/hash.h"

#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

namespace {

namespace fs = std::filesystem;

int g_failures = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 断言计数按本测试框架惯例集中一处

void expect(bool condition, const std::string &what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

auto bytes_of(std::string_view text) -> std::vector<std::uint8_t> {
    return {text.begin(), text.end()};
}

/// @brief `i % 251` pattern used by the BLAKE3 reference test vectors.
auto pattern(std::size_t size) -> std::vector<std::uint8_t> {
    std::vector<std::uint8_t> out(size);
    for (std::size_t i = 0; i < size; ++i) {
        out[i] = static_cast<std::uint8_t>(i % 251);
    }
    return out;
}

struct Vector {
    std::string name;
    std::vector<std::uint8_t> input;
    az::tools::Digest kind;
    std::string expected;
};

auto vectors() -> std::vector<Vector> {
    const std::vector<std::uint8_t> empty;
    const std::vector<std::uint8_t> abc = bytes_of("abc");
    const std::vector<std::uint8_t> thousand = pattern(1024);
    const std::vector<std::uint8_t> hundred_k = pattern(102400);
    std::vector<Vector> out;
    const auto add = [&out](const std::string &label, const std::vector<std::uint8_t> &input, az::tools::Digest kind,
                            const std::string &hex) {
        out.push_back(Vector{.name = label, .input = input, .kind = kind, .expected = hex});
    };
    add("empty crc32", empty, az::tools::Digest::Crc32, "00000000");
    add("abc crc32", abc, az::tools::Digest::Crc32, "352441c2");
    add("1024 crc32", thousand, az::tools::Digest::Crc32, "7be4dfd0");
    add("102400 crc32", hundred_k, az::tools::Digest::Crc32, "5cc1ce13");

    add("empty crc64", empty, az::tools::Digest::Crc64, "0000000000000000");
    add("abc crc64", abc, az::tools::Digest::Crc64, "2cd8094a1a277627");
    add("1024 crc64", thousand, az::tools::Digest::Crc64, "a9698966f9c097b2");
    add("102400 crc64", hundred_k, az::tools::Digest::Crc64, "4b11c0d1c0580595");

    add("empty md5", empty, az::tools::Digest::Md5, "d41d8cd98f00b204e9800998ecf8427e");
    add("abc md5", abc, az::tools::Digest::Md5, "900150983cd24fb0d6963f7d28e17f72");
    add("1024 md5", thousand, az::tools::Digest::Md5, "9ee0a0e0c0bc0f1ff29d663d1fdf0743");
    add("102400 md5", hundred_k, az::tools::Digest::Md5, "1a0f81547e5ba2e9c4a4b94a74731993");

    add("empty sha1", empty, az::tools::Digest::Sha1, "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    add("abc sha1", abc, az::tools::Digest::Sha1, "a9993e364706816aba3e25717850c26c9cd0d89d");
    add("1024 sha1", thousand, az::tools::Digest::Sha1, "0ac28084ff74933d05123496dafd3791684d9b53");
    add("102400 sha1", hundred_k, az::tools::Digest::Sha1, "f18b928d893ae172a000efa19b80e1c04fb36414");

    add("empty sha256", empty, az::tools::Digest::Sha256,
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    add("abc sha256", abc, az::tools::Digest::Sha256,
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    add("1024 sha256", thousand, az::tools::Digest::Sha256,
        "2bce1ba628720664be4b9fdd77aae0678e5f0f3f02fc6ff641ec879094f6a404");
    add("102400 sha256", hundred_k, az::tools::Digest::Sha256,
        "74588b7f0bcc354ac14d9cf199fa3a20c05f0c7293b9075b2f2e146e718de800");

    add("empty blake3", empty, az::tools::Digest::Blake3,
        "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262");
    add("abc blake3", abc, az::tools::Digest::Blake3,
        "6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85");
    add("1024 blake3", thousand, az::tools::Digest::Blake3,
        "42214739f095a406f3fc83deb889744ac00df831c10daa55189b5d121c855af7");
    add("102400 blake3", hundred_k, az::tools::Digest::Blake3,
        "bc3e3d41a1146b069abffad3c0d44860cf664390afce4d9661f7902e7943e085");
    return out;
}

void test_vectors() {
    for (const auto &row : vectors()) {
        const std::string one_shot = az::tools::hash_bytes(row.input, row.kind);
        expect(one_shot == row.expected,
               std::string{az::tools::digest_name(row.kind)} + " one-shot: " + row.name + " (got " + one_shot + ")");

        // Odd boundaries: 1, 7, 63, 64, 65, 1023, 1024, 1025 bytes at a time. A streaming
        // implementation that mishandles a block edge shows up here and nowhere else.
        static constexpr std::array<std::size_t, 8> AURORA_K_STEPS = {1, 7, 63, 64, 65, 1023, 1024, 1025};
        const std::span<const std::size_t, 8> steps(AURORA_K_STEPS);
        auto hasher = az::tools::Hasher::create(row.kind);
        expect(static_cast<bool>(hasher), "hasher exists");
        if (!hasher) {
            continue;
        }
        std::size_t at = 0;
        std::size_t step = 0;
        while (at < row.input.size()) {
            const std::size_t take = std::min(steps[step % 8], row.input.size() - at);
            hasher.value()->update(std::span<const std::uint8_t>(row.input).subspan(at, take));
            at += take;
            ++step;
        }
        const std::string streamed = hasher.value()->finish();
        expect(streamed == row.expected,
               std::string{az::tools::digest_name(row.kind)} + " streamed: " + row.name + " (got " + streamed + ")");
        expect(hasher.value()->finish().empty(), "a finished hasher cannot be finished twice");
    }
}

void test_names_and_sizes() {
    const az::tools::Digest kinds[] = {az::tools::Digest::Crc32, az::tools::Digest::Crc64, az::tools::Digest::Md5,
                                       az::tools::Digest::Sha1,  az::tools::Digest::Sha256, az::tools::Digest::Blake3};
    for (const az::tools::Digest kind : kinds) {
        az::tools::Digest parsed = az::tools::Digest::Crc32;
        expect(az::tools::digest_parse(az::tools::digest_name(kind), parsed), "every slug parses back");
        expect(parsed == kind, "slug round-trips");
        const std::string hex = az::tools::hash_bytes({}, kind);
        expect(hex.size() == az::tools::digest_size(kind) * 2U, "hex length matches the digest size");
    }
    az::tools::Digest ignored = az::tools::Digest::Crc32;
    expect(!az::tools::digest_parse("sha512", ignored), "an unknown slug is rejected");
    expect(az::tools::digest_parse("sha-256", ignored) && ignored == az::tools::Digest::Sha256,
           "the dashed alias is accepted");
}

/// @brief Same bytes through a file must equal the in-memory digest.
///
/// The fixture and the digest manifest double as the input of `check_tools_interop.py`,
/// which recomputes every algorithm with Python's own tables.
void test_hash_file(const std::filesystem::path &dir) {
    const fs::path path = dir / "hash_input.bin";
    const std::vector<std::uint8_t> payload = pattern(300000);
    std::FILE *file = std::fopen(path.string().c_str(), "wb");
    expect(file != nullptr, "fixture opens");
    if (file == nullptr) {
        return;
    }
    std::fwrite(payload.data(), 1, payload.size(), file);
    std::fclose(file);

    std::string manifest;
    const az::tools::Digest kinds[] = {az::tools::Digest::Crc32, az::tools::Digest::Crc64, az::tools::Digest::Md5,
                                       az::tools::Digest::Sha1, az::tools::Digest::Sha256, az::tools::Digest::Blake3};
    for (const az::tools::Digest kind : kinds) {
        const auto from_file = az::tools::hash_file(path.string(), kind);
        expect(static_cast<bool>(from_file), "file hashing succeeds");
        if (!from_file) {
            continue;
        }
        expect(from_file.value() == az::tools::hash_bytes(payload, kind), "file hashing matches in-memory hashing");
        manifest.append(az::tools::digest_name(kind)).append(" ").append(from_file.value()).append("\n");
    }
    const fs::path manifest_path = dir / "digests.txt";
    file = std::fopen(manifest_path.string().c_str(), "wb");
    if (file != nullptr) {
        std::fwrite(manifest.data(), 1, manifest.size(), file);
        std::fclose(file);
    }
    const auto missing = az::tools::hash_file((dir / "does-not-exist.bin").string(), az::tools::Digest::Sha256);
    expect(!missing, "a missing file is reported, not hashed as empty");
}

}  // namespace

int main() {
    try {
        test_vectors();
        test_names_and_sizes();
        const fs::path dir{AZ_INTEROP_DIR};
        std::error_code ec;
        fs::create_directories(dir, ec);
        test_hash_file(dir);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d hash assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_hash: all assertions passed\n");
    return 0;
}
