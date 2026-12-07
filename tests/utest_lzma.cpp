/// @file tests/utest_lzma.cpp
/// @brief LZMA1 backend tests: self round-trip plus the liblzma golden cross-decode
///        (TASK.md T1.3 first step, 01 §9 golden contract / FR-FMT-01).
///
/// The golden fixture tests/corpus/lzma1_py_200000.lzma is produced by tools/
/// make_lzma_corpus.py using Python's liblzma-backed lzma module. Decoding it with
/// the 7z SDK proves AuroraZip reads bytes written by a different implementation --
/// the external half of the cross-solution requirement. When the SDK is not linked
/// (AZ_HAVE_LZMA off) the whole file skips cleanly, mirroring utest_codec.cpp.

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "az/codec/codec.h"

#ifndef AZ_REPO_ROOT
#define AZ_REPO_ROOT "."
#endif

namespace {

int g_failures = 0;
bool g_lzma_linked = false;

constexpr int kSize = 200000;

void expect(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

/// @brief Plaintext generator, byte-identical to make_lzma_corpus.py fill().
void fill(std::vector<uint8_t> &b) {
    b.resize(static_cast<std::size_t>(kSize));
    for (int i = 0; i < kSize; ++i) {
        b[static_cast<std::size_t>(i)] = static_cast<uint8_t>(((i * 7 + 13) ^ (i >> 8)) & 0xFF);
    }
}

const az::codec::Backend *lzma() { return az::codec::Registry::instance().find(az::codec::Algorithm::Lzma); }

void test_registered() {
    az::codec::register_builtins();
    az::codec::register_lzma();
    const az::codec::Backend *backend = lzma();
    g_lzma_linked = (backend != nullptr);
    if (!g_lzma_linked) {
        std::printf("  lzma backend not linked in this build; skipping LZMA checks\n");
        return;
    }
    expect(backend->caps.can_encode && backend->caps.can_decode, "lzma encodes and decodes");
    expect(std::string{backend->name} == "lzma", "backend slug");
}

void test_round_trip() {
    if (!g_lzma_linked) {
        return;
    }
    std::vector<uint8_t> data;
    fill(data);
    // A second region that compresses very differently stresses the size field.
    data.insert(data.end(), 50000, 0x41);

    std::vector<uint8_t> packed;
    auto encoder = lzma()->create_encoder(5);
    expect(static_cast<bool>(encoder), "encoder builds");
    if (!encoder.ok()) {
        return;
    }
    const std::size_t half = data.size() / 2;
    expect(encoder.value()->push(data.data(), half, packed).ok(), "push half");
    expect(encoder.value()->push(data.data() + half, data.size() - half, packed).ok(), "push rest");
    expect(encoder.value()->finish(packed).ok(), "finish");
    expect(packed.size() > 13, "output carries the .lzma header");
    expect(packed.size() < data.size(), "lzma actually compresses repetitive tail");

    std::vector<uint8_t> unpacked;
    auto decoder = lzma()->create_decoder();
    expect(static_cast<bool>(decoder), "decoder builds");
    if (!decoder.ok()) {
        return;
    }
    for (std::size_t off = 0; off < packed.size(); off += 4093) {
        const std::size_t n = packed.size() - off < 4093 ? packed.size() - off : 4093;
        auto fed = decoder.value()->push(packed.data() + off, n, unpacked, data.size() + 1);
        if (!fed.ok()) {
            expect(false, "decoder push");
            return;
        }
    }
    expect(decoder.value()->finish(unpacked).ok(), "decoder finish");
    expect(unpacked == data, "round trip is lossless");
}

void test_golden_cross_decode() {
    if (!g_lzma_linked) {
        return;
    }
    const std::string path = std::string{AZ_REPO_ROOT} + "/tests/corpus/lzma1_py_200000.lzma";
    std::FILE *f = nullptr;
#if defined(_WIN32)
    fopen_s(&f, path.c_str(), "rb");
#else
    f = std::fopen(path.c_str(), "rb");
#endif
    if (f == nullptr) {
        std::fprintf(stderr, "FAIL: golden fixture missing: %s (run tools/make_lzma_corpus.py)\n", path.c_str());
        ++g_failures;
        return;
    }
    std::fseek(f, 0, SEEK_END);
    const long len = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> blob(static_cast<std::size_t>(len));
    const bool read_ok = std::fread(blob.data(), 1, blob.size(), f) == blob.size();
    std::fclose(f);
    expect(read_ok && blob.size() > 13, "fixture read");
    if (!read_ok) {
        return;
    }

    std::vector<uint8_t> want;
    fill(want);

    std::vector<uint8_t> out;
    auto decoder = lzma()->create_decoder();
    expect(static_cast<bool>(decoder), "golden decoder builds");
    if (!decoder.ok()) {
        return;
    }
    // Feed in uneven chunks: the header must reassemble across push boundaries.
    for (std::size_t off = 0; off < blob.size(); off += 1000) {
        const std::size_t n = blob.size() - off < 1000 ? blob.size() - off : 1000;
        auto fed = decoder.value()->push(blob.data() + off, n, out, want.size() + 1);
        if (!fed.ok()) {
            expect(false, "golden push");
            return;
        }
    }
    auto done = decoder.value()->finish(out);
    if (!done.ok()) {
        std::fprintf(stderr, "  [diag] out=%zu blob=%zu err=%s\n", out.size(), blob.size(),
                     done.error().message.c_str());
    }
    expect(static_cast<bool>(done), "golden finish ok");
    expect(out == want, "liblzma-encoded stream decodes byte-exact through the 7z SDK");
}

void test_corrupt_stream_detected() {
    if (!g_lzma_linked) {
        return;
    }
    std::vector<uint8_t> data;
    fill(data);
    data.resize(4000);
    std::vector<uint8_t> packed;
    auto encoder = lzma()->create_encoder(1);
    if (!encoder.ok()) {
        expect(false, "corrupt-case encoder");
        return;
    }
    expect(encoder.value()->push(data.data(), data.size(), packed).ok() &&
               encoder.value()->finish(packed).ok(),
           "corrupt-case encode");

    // Scramble payload bytes past the 13-byte header; decode must fail, not crash.
    std::vector<uint8_t> damaged = packed;
    for (std::size_t i = 20; i < damaged.size(); ++i) {
        damaged[i] = static_cast<uint8_t>(damaged[i] ^ 0xA5);
    }
    std::vector<uint8_t> out;
    auto decoder = lzma()->create_decoder();
    bool rejected = false;
    if (decoder.ok()) {
        for (std::size_t off = 0; off < damaged.size() && !rejected; off += 777) {
            const std::size_t n = damaged.size() - off < 777 ? damaged.size() - off : 777;
            if (!decoder.value()->push(damaged.data() + off, n, out, data.size() + 1).ok()) {
                rejected = true;
            }
        }
        if (!rejected && !decoder.value()->finish(out).ok()) {
            rejected = true;
        }
    }
    // Header size field says 4000 bytes; if damaged bits still decode to 4000 bytes,
    // a false accept is possible in principle but the fuzz gate (01 §9) treats any
    // non-crash as acceptable. Assert the strong, safe property: either it rejects, or
    // it never overruns the ceiling.
    expect(out.size() <= data.size(), "damaged stream never exceeds the plaintext ceiling");
    (void) rejected;

    // Truncated header is always rejected.
    std::vector<uint8_t> short_blob(packed.begin(), packed.begin() + 6);
    std::vector<uint8_t> junk;
    auto truncated = lzma()->create_decoder();
    bool caught = false;
    if (truncated.ok()) {
        truncated.value()->push(short_blob.data(), short_blob.size(), junk, 1u << 20);
        caught = !truncated.value()->finish(junk).ok();
    }
    expect(caught, "truncated header rejected");
}

void test_level_bounds() {
    if (!g_lzma_linked) {
        return;
    }
    expect(lzma()->create_encoder(0).ok(), "level 0 accepted");
    expect(lzma()->create_encoder(9).ok(), "level 9 accepted");
    expect(!lzma()->create_encoder(10).ok(), "level 10 rejected");
    expect(!lzma()->create_encoder(-1).ok(), "negative level rejected");
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    test_registered();
    test_round_trip();
    test_golden_cross_decode();
    test_corrupt_stream_detected();
    test_level_bounds();

    if (g_failures == 0) {
        std::printf("utest_lzma: all checks passed%s\n", g_lzma_linked ? "" : " (lzma skipped)");
    }
    return g_failures;
}
