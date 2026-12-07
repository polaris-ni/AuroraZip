/// @file tests/utest_codec.cpp
/// @brief Engine-owned codec + format registry tests (the layer that must not depend
///        on aurora -- codespec/DESIGN.md AZ-DES-03, AGENTS.md rule 1).

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "az/codec/codec.h"
#include "az/format/format.h"

namespace {

int g_failures = 0;

void expect(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

void test_registry_has_store() {
    az::codec::register_builtins();
    const az::codec::Backend *store = az::codec::Registry::instance().find(az::codec::Algorithm::Store);
    expect(store != nullptr, "store codec is registered");
    if (store != nullptr) {
        expect(store->caps.can_encode && store->caps.can_decode, "store round-trips both directions");
        auto encoder = store->create_encoder(0);
        expect(static_cast<bool>(encoder), "store encoder builds");
        auto bad = store->create_encoder(5);
        expect(!bad.ok(), "store rejects non-zero level");
    }
}

void test_store_round_trip() {
    az::codec::register_builtins();
    const std::vector<uint8_t> data{'a', 'b', 'c', 'd', 'e', 'f'};
    std::vector<uint8_t> packed;
    auto encoder = az::codec::Registry::instance().find(az::codec::Algorithm::Store)->create_encoder(0);
    expect(static_cast<bool>(encoder), "encoder ok");
    if (!encoder.ok()) {
        return;
    }
    expect(encoder.value()->push(data.data(), data.size(), packed).ok(), "push ok");
    expect(encoder.value()->finish(packed).ok(), "finish ok");
    expect(packed == data, "store output equals input (identity codec)");
}

void test_crc32_vectors() {
    // Standard CRC-32 test vectors.
    const std::string check = "123456789";
    const auto *bytes = reinterpret_cast<const uint8_t *>(check.data());
    expect(az::codec::crc32(bytes, check.size()) == 0xCBF43926u, "CRC32(\"123456789\") == 0xCBF43926");
    const std::string empty;
    expect(az::codec::crc32(reinterpret_cast<const uint8_t *>(empty.data()), 0) == 0x00000000u, "CRC32(\"\") == 0");
    // Chunked continuation must match the one-shot result.
    const std::string text = "The quick brown fox";
    const auto *t = reinterpret_cast<const uint8_t *>(text.data());
    uint32_t running = az::codec::crc32_continue(0u, t, 5);
    running = az::codec::crc32_continue(running, t + 5, text.size() - 5);
    expect(running == az::codec::crc32(t, text.size()), "chunked CRC32 matches whole-buffer");
}

void test_probe_magic() {
    const std::vector<uint8_t> zip{0x50, 0x4B, 0x03, 0x04, 0, 0};
    expect(az::format::probe(zip, "whatever") == az::format::Format::Zip, "zip magic wins over name");
    const std::vector<uint8_t> sevenzip{0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C};
    expect(az::format::probe(sevenzip, "x") == az::format::Format::SevenZip, "7z magic");
    const std::vector<uint8_t> gz{0x1F, 0x8B, 0x08};
    expect(az::format::probe(gz, "x") == az::format::Format::Gzip, "gzip magic");
    const std::vector<uint8_t> zstd{0x28, 0xB5, 0x2F, 0xFD};
    expect(az::format::probe(zstd, "x") == az::format::Format::Zstd, "zstd magic");
    // RAR5 signature is distinct from RAR4.
    const std::vector<uint8_t> rar5{0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x01, 0x00};
    expect(az::format::probe(rar5, "x") == az::format::Format::Rar5, "rar5 signature");
    // Extension fallback only when there is no magic.
    expect(az::format::probe({}, "report.tar") == az::format::Format::Tar, "extension fallback");
    expect(az::format::probe({}, "mystery") == az::format::Format::Unknown, "unknown when nothing matches");
    // tar "ustar" lives at offset 257, not at the file start.
    std::vector<uint8_t> tar_block(300, 0);
    tar_block[257] = 'u';
    tar_block[258] = 's';
    tar_block[259] = 't';
    tar_block[260] = 'a';
    tar_block[261] = 'r';
    expect(az::format::probe(tar_block, "x") == az::format::Format::Tar, "ustar at offset 257");
}

void test_rar_cannot_be_created() {
    // The whole point of the structural constraint (01 §2 / 05 §1 / AGENTS rule 7).
    expect(!az::format::can_create(az::format::Format::Rar4), "RAR4 has no writer row");
    expect(!az::format::can_create(az::format::Format::Rar5), "RAR5 has no writer row");
    expect(az::format::caps_of(az::format::Format::Rar4).can_extract, "RAR is still extractable");
    expect(!az::format::ensure_creatable("rar").ok(), "ensure_creatable rejects rar by slug");
    expect(!az::format::ensure_creatable("cab").ok(), "ensure_creatable rejects decode-only cab");
    expect(az::format::ensure_creatable("zip").ok(), "zip is creatable");
    expect(az::format::ensure_creatable("").ok(), "empty means infer, allowed here");
    expect(!az::format::ensure_creatable("nonsense").ok(), "unknown slug rejected");
}

void test_slug_round_trip() {
    for (const char *name : {"zip", "7z", "tar", "gz", "bz2", "xz", "zstd", "lz4", "br"}) {
        az::format::Format fmt = az::format::Format::Unknown;
        expect(az::format::from_slug(name, fmt), std::string{name}.append(" resolves").c_str());
    }
    expect(az::format::slug(az::format::Format::SevenZip) == std::string{"7z"}, "7z slug stable");
}

}  // namespace

namespace {

/// @brief Round-trip a buffer through whichever registry backend answers.
///
/// Runs against whatever third-party links are present (AZ_HAVE_* at az_core build
/// time); a missing backend simply skips. This is why the test queries the registry
/// instead of including third-party headers itself.
void round_trip(az::codec::Algorithm algo, int level, const char *what) {
    az::codec::register_builtins();
    az::codec::register_thirdparty();
    const az::codec::Backend *backend = az::codec::Registry::instance().find(algo);
    if (backend == nullptr) {
        std::printf("  skip %s (backend not linked)\n", what);
        return;
    }
    expect(backend->caps.can_encode && backend->caps.can_decode, what);

    // Incompressible-ish but small: round-trip correctness must not depend on
    // whether the payload actually shrinks.
    std::vector<uint8_t> data;
    for (int i = 0; i < 70000; ++i) {
        data.push_back(static_cast<uint8_t>((i * 31 + (i >> 8)) & 0xFF));
    }
    for (int i = 0; i < 4000; ++i) {
        data.push_back(static_cast<uint8_t>(i & 0x7F));
    }

    std::vector<uint8_t> packed;
    auto encoder = backend->create_encoder(level);
    expect(static_cast<bool>(encoder), "backend encoder builds");
    if (!encoder.ok()) {
        return;
    }
    const std::size_t half = data.size() / 2;
    expect(encoder.value()->push(data.data(), half, packed).ok(), "encoder push half");
    expect(encoder.value()->push(data.data() + half, data.size() - half, packed).ok(), "encoder push rest");
    expect(encoder.value()->finish(packed).ok(), "encoder finish");

    std::vector<uint8_t> unpacked;
    auto decoder = backend->create_decoder();
    expect(static_cast<bool>(decoder), "backend decoder builds");
    if (!decoder.ok()) {
        return;
    }
    // Feed in awkward small chunks to exercise the streaming paths.
    for (std::size_t off = 0; off < packed.size(); off += 9973) {
        const std::size_t n = std::min<std::size_t>(9973, packed.size() - off);
        auto fed = decoder.value()->push(packed.data() + off, n, unpacked, data.size() + 1);
        if (!fed.ok()) {
            expect(false, "decoder push");
            return;
        }
    }
    expect(decoder.value()->finish(unpacked).ok(), "decoder finish");
    expect(unpacked == data, "third-party round trip is lossless");
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    test_registry_has_store();
    test_store_round_trip();
    test_crc32_vectors();
    test_probe_magic();
    test_rar_cannot_be_created();
    test_slug_round_trip();

    round_trip(az::codec::Algorithm::Deflate, 5, "deflate");
    round_trip(az::codec::Algorithm::BZip2, 5, "bzip2");
    round_trip(az::codec::Algorithm::Zstd, 5, "zstd");
    round_trip(az::codec::Algorithm::Lz4, 3, "lz4");
    round_trip(az::codec::Algorithm::Lzma, 5, "lzma");

    if (g_failures == 0) {
        std::printf("utest_codec: all checks passed\n");
    }
    return g_failures;
}
