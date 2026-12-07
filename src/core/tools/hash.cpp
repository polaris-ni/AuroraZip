/// @file src/core/tools/hash.cpp
/// @brief Digest registry (FR-TOOL-02, 01 §10).
///
/// Layout: one small Impl per algorithm behind `Hasher`. MD5 / SHA-1 / SHA-256 delegate to
/// the 7z SDK's public-domain C code that is already linked for the container work; CRC32
/// reuses the product table; CRC64 and BLAKE3 are product code (no dependency supplies
/// them under the terms this project accepts).
///
/// BLAKE3 follows the reference algorithm exactly: 1024-byte chunks, 64-byte blocks, a
/// 7-round compression function with the message permutation, and a binary tree of chunk
/// chaining values merged on the stack. Every step is pinned by the published test vectors
/// in `utest_hash`, including the 1024-byte and 102400-byte patterns that exercise the
/// tree and the root-output counter.

#include "az/tools/hash.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/io/stream.h"

extern "C" {
#include "Md5.h"
#include "Sha1.h"
#include "Sha256.h"
}

namespace az::tools {
namespace {

constexpr std::size_t AURORA_K_HEX = 16;
constexpr std::string_view AURORA_K_HEX_DIGITS = "0123456789abcdef";

/// @brief Bytes to lowercase hex.
/// @param bytes Digest bytes.
/// @return Hex string of length `2 * bytes.size()`.
auto to_hex(std::span<const std::uint8_t> bytes) -> std::string {
    std::string out;
    out.reserve(bytes.size() * 2U);
    for (const std::uint8_t byte : bytes) {
        out.push_back(AURORA_K_HEX_DIGITS[(byte >> 4U) & 0x0FU]);
        out.push_back(AURORA_K_HEX_DIGITS[byte & 0x0FU]);
    }
    return out;
}

// ------------------------------------------------------------------ CRC64 (ECMA-182)

/// @brief Reflected ECMA-182 table, the variant xz uses.
constexpr std::uint64_t AURORA_K_CRC64_POLY = 0xC96C5795D7870F42ULL;

struct Crc64Table {
    std::array<std::uint64_t, 256> values{};

    Crc64Table() {
        std::span<std::uint64_t, 256> table(values);
        for (std::size_t i = 0; i < table.size(); ++i) {
            std::uint64_t crc = i;
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc & 1U) != 0 ? (crc >> 1U) ^ AURORA_K_CRC64_POLY : crc >> 1U;
            }
            table[i] = crc;
        }
    }
};

auto crc64_table() -> const Crc64Table & {
    static const Crc64Table AURORA_K_TABLE;
    return AURORA_K_TABLE;
}

auto crc64_update(std::uint64_t state, std::span<const std::uint8_t> bytes) -> std::uint64_t {
    const Crc64Table &table = crc64_table();
    std::span<const std::uint64_t, 256> values(table.values);
    for (const std::uint8_t byte : bytes) {
        state = values[(state ^ byte) & 0xFFU] ^ (state >> 8U);
    }
    return state;
}

// ------------------------------------------------------------------ BLAKE3
//
// The algorithm works on fixed-size word arrays whose lengths are part of the spec (state:
// 16 words, block: 16 words, chaining value: 8 words). They are passed as `std::span`s with
// static extents so indexing stays inside a checked view without the bounds checks that
// `.at()` would add in the compression loop.

using Blake3State = std::span<std::uint32_t, 16>;
using Blake3ConstState = std::span<const std::uint32_t, 16>;
using Blake3Cv = std::span<std::uint32_t, 8>;
using Blake3ConstCv = std::span<const std::uint32_t, 8>;

constexpr std::array<std::uint32_t, 8> AURORA_K_IV = {0x6A09E667U, 0xBB67AE85U, 0x3C6EF372U, 0xA54FF53AU,
                                                     0x510E527FU, 0x9B05688CU, 0x1F83D9ABU, 0x5BE0CD19U};
constexpr std::array<std::uint8_t, 16> AURORA_K_PERM = {2, 6, 3, 10, 7, 0, 4, 13,
                                                        1, 11, 12, 5, 9, 14, 15, 8};

/// @brief Read-only view over the IV; the algorithm indexes it with a runtime counter.
auto iv_view() -> std::span<const std::uint32_t, 8> { return AURORA_K_IV; }

constexpr std::uint32_t AURORA_K_CHUNK_START = 1U;
constexpr std::uint32_t AURORA_K_CHUNK_END = 2U;
constexpr std::uint32_t AURORA_K_PARENT = 4U;
constexpr std::uint32_t AURORA_K_ROOT = 8U;

constexpr std::size_t AURORA_K_BLOCK_LEN = 64;
constexpr std::size_t AURORA_K_CHUNK_LEN = 1024;
constexpr std::size_t AURORA_K_MAX_DEPTH = 54;  // 2^54 chunks is beyond any real file

auto rotr32(std::uint32_t value, unsigned bits) -> std::uint32_t {
    return (value >> bits) | (value << (32U - bits));
}

void blake3_g(Blake3State state, std::size_t a, std::size_t b, std::size_t c, std::size_t d, std::uint32_t mx,
              std::uint32_t my) {
    state[a] = state[a] + state[b] + mx;
    state[d] = rotr32(state[d] ^ state[a], 16);
    state[c] = state[c] + state[d];
    state[b] = rotr32(state[b] ^ state[c], 12);
    state[a] = state[a] + state[b] + my;
    state[d] = rotr32(state[d] ^ state[a], 8);
    state[c] = state[c] + state[d];
    state[b] = rotr32(state[b] ^ state[c], 7);
}

void blake3_round(Blake3State state, Blake3ConstState m) {
    blake3_g(state, 0, 4, 8, 12, m[0], m[1]);
    blake3_g(state, 1, 5, 9, 13, m[2], m[3]);
    blake3_g(state, 2, 6, 10, 14, m[4], m[5]);
    blake3_g(state, 3, 7, 11, 15, m[6], m[7]);
    blake3_g(state, 0, 5, 10, 15, m[8], m[9]);
    blake3_g(state, 1, 6, 11, 12, m[10], m[11]);
    blake3_g(state, 2, 7, 8, 13, m[12], m[13]);
    blake3_g(state, 3, 4, 9, 14, m[14], m[15]);
}

/// @brief One BLAKE3 compression: 7 rounds, then the feed-forward xor.
void blake3_compress(Blake3ConstCv cv, Blake3ConstState block, std::uint64_t counter, std::uint32_t block_len,
                     std::uint32_t flags, Blake3State out) {
    std::uint32_t state_buf[16];
    Blake3State state(state_buf);
    for (std::size_t i = 0; i < 8; ++i) {
        state[i] = cv[i];
    }
    for (std::size_t i = 0; i < 4; ++i) {
        state[8 + i] = iv_view()[i];
    }
    state[12] = static_cast<std::uint32_t>(counter);
    state[13] = static_cast<std::uint32_t>(counter >> 32U);
    state[14] = block_len;
    state[15] = flags;

    std::uint32_t m_buf[16];
    Blake3State m(m_buf);
    for (std::size_t i = 0; i < 16; ++i) {
        m[i] = block[i];
    }
    for (int round = 0; round < 7; ++round) {
        blake3_round(state, m);
        if (round == 6) {
            break;
        }
        std::uint32_t permuted_buf[16];
        Blake3State permuted(permuted_buf);
        const std::span<const std::uint8_t, 16> order(AURORA_K_PERM);
        for (std::size_t i = 0; i < 16; ++i) {
            permuted[i] = m[order[i]];
        }
        for (std::size_t i = 0; i < 16; ++i) {
            m[i] = permuted[i];
        }
    }
    for (std::size_t i = 0; i < 8; ++i) {
        state[i] ^= state[i + 8];
        state[i + 8] ^= cv[i];
    }
    for (std::size_t i = 0; i < 16; ++i) {
        out[i] = state[i];
    }
}

/// @brief Little-endian 32-bit word at `offset` of a byte view.
auto load_le32(std::span<const std::uint8_t> bytes, std::size_t offset) -> std::uint32_t {
    const auto word = bytes.subspan(offset, 4);
    return static_cast<std::uint32_t>(word[0]) | (static_cast<std::uint32_t>(word[1]) << 8U) |
           (static_cast<std::uint32_t>(word[2]) << 16U) | (static_cast<std::uint32_t>(word[3]) << 24U);
}

/// @brief Write a 32-bit word little-endian at `offset` of a byte view.
void store_le32(std::span<std::uint8_t> bytes, std::size_t offset, std::uint32_t value) {
    auto word = bytes.subspan(offset, 4);
    word[0] = static_cast<std::uint8_t>(value & 0xFFU);
    word[1] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    word[2] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    word[3] = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
}

/// @brief A not-yet-finalized chunk or parent: the input to a compression.
struct Blake3Output {
    std::array<std::uint32_t, 8> input_cv{};
    std::array<std::uint32_t, 16> block_words{};
    std::uint64_t counter = 0;
    std::uint32_t block_len = 0;
    std::uint32_t flags = 0;

    /// @brief Chaining value of this node.
    void chaining_value(Blake3Cv out) const {
        std::uint32_t words_buf[16];
        Blake3State words(words_buf);
        blake3_compress(Blake3ConstCv(input_cv), Blake3ConstState(block_words), counter, block_len, flags, words);
        for (std::size_t i = 0; i < 8; ++i) {
            out[i] = words[i];
        }
    }

    /// @brief Root bytes, 32 at a time (the engine only ever needs the first 32).
    void root_bytes(std::span<std::uint8_t, 32> out) const {
        std::uint32_t words_buf[16];
        Blake3State words(words_buf);
        blake3_compress(Blake3ConstCv(input_cv), Blake3ConstState(block_words), 0, block_len,
                        flags | AURORA_K_ROOT, words);
        for (std::size_t i = 0; i < 8; ++i) {
            store_le32(out, i * 4, words[i]);
        }
    }
};

/// @brief BLAKE3 chunk state: 16 blocks of 64 bytes, the last one kept for CHUNK_END.
class Blake3Chunk {
  public:
    void init(std::uint64_t chunk_counter) {
        for (std::size_t i = 0; i < 8; ++i) {
            cv_span()[i] = iv_view()[i];
        }
        chunk_counter_ = chunk_counter;
        buf_len_ = 0;
        blocks_ = 0;
    }

    [[nodiscard]] auto len() const -> std::size_t {
        return (static_cast<std::size_t>(blocks_) * AURORA_K_BLOCK_LEN) + buf_len_;
    }

    void update(std::span<const std::uint8_t> bytes) {
        // A block stays buffered until more bytes arrive, so the final block can carry
        // CHUNK_END instead of being compressed as an interior block.
        if (buf_len_ == AURORA_K_BLOCK_LEN) {
            compress_buffer();
        }
        std::size_t at = 0;
        while (at < bytes.size()) {
            if (buf_len_ == AURORA_K_BLOCK_LEN) {
                compress_buffer();
            }
            const std::size_t take = std::min(AURORA_K_BLOCK_LEN - buf_len_, bytes.size() - at);
            std::span<std::uint8_t, AURORA_K_BLOCK_LEN> buffer(buf_);
            std::memcpy(buffer.subspan(buf_len_, take).data(), bytes.subspan(at, take).data(), take);
            buf_len_ += take;
            at += take;
        }
    }

    [[nodiscard]] auto output() const -> Blake3Output {
        Blake3Output out;
        std::span<std::uint32_t, 8> cv_out(out.input_cv);
        for (std::size_t i = 0; i < 8; ++i) {
            cv_out[i] = cv_span()[i];
        }
        std::uint8_t padded_buf[AURORA_K_BLOCK_LEN] = {};
        std::span<std::uint8_t, AURORA_K_BLOCK_LEN> padded(padded_buf);
        std::span<const std::uint8_t, AURORA_K_BLOCK_LEN> source(buf_);
        for (std::size_t i = 0; i < buf_len_; ++i) {
            padded[i] = source[i];
        }
        std::span<std::uint32_t, 16> words(out.block_words);
        for (std::size_t i = 0; i < 16; ++i) {
            words[i] = load_le32(padded, i * 4);
        }
        out.counter = chunk_counter_;
        out.block_len = static_cast<std::uint32_t>(buf_len_);
        out.flags = AURORA_K_CHUNK_END;
        if (blocks_ == 0) {
            out.flags |= AURORA_K_CHUNK_START;
        }
        return out;
    }

  private:
    /// @brief Writable view over the chaining value; loops index it at runtime.
    [[nodiscard]] auto cv_span() -> std::span<std::uint32_t, 8> { return cv_; }
    /// @brief Read-only view for the const output path.
    [[nodiscard]] auto cv_span() const -> std::span<const std::uint32_t, 8> { return cv_; }

    void compress_buffer() {
        std::uint32_t words_buf[16];
        Blake3State words(words_buf);
        std::span<const std::uint8_t, AURORA_K_BLOCK_LEN> source(buf_);
        for (std::size_t i = 0; i < 16; ++i) {
            words[i] = load_le32(source, i * 4);
        }
        const std::uint32_t start = blocks_ == 0 ? AURORA_K_CHUNK_START : 0U;
        std::uint32_t out_buf[16];
        Blake3State out(out_buf);
        blake3_compress(Blake3ConstCv(cv_), words, chunk_counter_, static_cast<std::uint32_t>(AURORA_K_BLOCK_LEN),
                        start, out);
        for (std::size_t i = 0; i < 8; ++i) {
            cv_span()[i] = out[i];
        }
        ++blocks_;
        buf_len_ = 0;
    }

    std::array<std::uint32_t, 8> cv_{};
    std::uint64_t chunk_counter_ = 0;
    std::uint8_t buf_[AURORA_K_BLOCK_LEN] = {};
    std::size_t buf_len_ = 0;
    std::size_t blocks_ = 0;
};

/// @brief BLAKE3 tree hasher over an arbitrary byte stream.
class Blake3 {
  public:
    Blake3() { chunk_.init(0); }  // the first chunk starts from the IV

    void update(std::span<const std::uint8_t> bytes) {
        std::size_t at = 0;
        while (at < bytes.size()) {
            if (chunk_.len() == AURORA_K_CHUNK_LEN) {
                std::uint32_t cv_buf[8];
                Blake3Cv cv(cv_buf);
                chunk_.output().chaining_value(cv);
                add_chunk_cv(cv, chunk_counter_ + 1);
                ++chunk_counter_;
                chunk_.init(chunk_counter_);
            }
            const std::size_t take = std::min(AURORA_K_CHUNK_LEN - chunk_.len(), bytes.size() - at);
            chunk_.update(bytes.subspan(at, take));
            at += take;
        }
    }

    [[nodiscard]] auto finish() -> std::string {
        Blake3Output output = chunk_.output();
        std::size_t depth = stack_len_;
        while (depth > 0) {
            --depth;
            std::uint32_t right_buf[8];
            Blake3Cv right(right_buf);
            output.chaining_value(right);
            output = parent_output(stack_row(depth), right);
        }
        std::uint8_t digest_buf[32];
        std::span<std::uint8_t, 32> digest(digest_buf);
        output.root_bytes(digest);
        return to_hex(digest);
    }

  private:
    /// @brief One chaining-value row of the stack.
    auto stack_row(std::size_t depth) -> Blake3Cv {
        std::span<std::uint32_t> all(stack_);
        return all.subspan(depth * 8).first<8>();
    }

    auto parent_output(Blake3ConstCv left, Blake3ConstCv right) -> Blake3Output {
        Blake3Output out;
        std::span<std::uint32_t, 8> cv_out(out.input_cv);
        for (std::size_t i = 0; i < 8; ++i) {
            cv_out[i] = iv_view()[i];
        }
        std::span<std::uint32_t, 16> words(out.block_words);
        for (std::size_t i = 0; i < 8; ++i) {
            words[i] = left[i];
            words[8 + i] = right[i];
        }
        out.counter = 0;
        out.block_len = static_cast<std::uint32_t>(AURORA_K_BLOCK_LEN);
        out.flags = AURORA_K_PARENT;
        return out;
    }

    void add_chunk_cv(Blake3ConstCv cv, std::uint64_t total_chunks) {
        std::uint32_t new_cv_buf[8];
        Blake3Cv new_cv(new_cv_buf);
        for (std::size_t i = 0; i < 8; ++i) {
            new_cv[i] = cv[i];
        }
        while ((total_chunks & 1U) == 0U) {
            --stack_len_;
            const Blake3Output merged = parent_output(stack_row(stack_len_), new_cv);
            merged.chaining_value(new_cv);
            total_chunks >>= 1U;
        }
        Blake3Cv slot = stack_row(stack_len_);
        for (std::size_t i = 0; i < 8; ++i) {
            slot[i] = new_cv[i];
        }
        ++stack_len_;
    }

    Blake3Chunk chunk_;
    std::uint64_t chunk_counter_ = 0;
    std::array<std::uint32_t, AURORA_K_MAX_DEPTH * 8> stack_{};
    std::size_t stack_len_ = 0;
};

// ------------------------------------------------------------------ Impl

constexpr std::size_t AURORA_K_MAX_DIGEST = 32;

}  // namespace

// `Hasher::Impl` is a member type, so it has to be defined in the enclosing namespace
// rather than in the anonymous one the helpers above live in.
struct Hasher::Impl {
    Impl() = default;
    Impl(const Impl &) = delete;
    auto operator=(const Impl &) -> Impl & = delete;
    Impl(Impl &&) = delete;
    auto operator=(Impl &&) -> Impl & = delete;
    virtual ~Impl() = default;
    virtual void update(std::span<const std::uint8_t> bytes) = 0;
    virtual auto finish() -> std::string = 0;
};

namespace {

struct Crc32Impl final : Hasher::Impl {
    std::uint32_t state = 0;
    void update(std::span<const std::uint8_t> bytes) override { state = codec::crc32_continue(state, bytes.data(), bytes.size()); }
    auto finish() -> std::string override {
        // Textual form is the conventional big-endian hex, not the little-endian byte
        // order the value is stored in.
        std::uint8_t out_buf[4];
        std::span<std::uint8_t, 4> out(out_buf);
        for (std::size_t i = 0; i < out.size(); ++i) {
            out[i] = static_cast<std::uint8_t>((state >> (8U * (3 - i))) & 0xFFU);
        }
        return to_hex(out);
    }
};

struct Crc64Impl final : Hasher::Impl {
    std::uint64_t state = ~0ULL;
    void update(std::span<const std::uint8_t> bytes) override { state = crc64_update(state, bytes); }
    auto finish() -> std::string override {
        const std::uint64_t final = ~state;
        std::uint8_t out_buf[8];
        std::span<std::uint8_t, 8> out(out_buf);
        for (std::size_t i = 0; i < out.size(); ++i) {
            out[i] = static_cast<std::uint8_t>((final >> (8U * (7 - i))) & 0xFFU);
        }
        return to_hex(out);
    }
};

struct Md5Impl final : Hasher::Impl {
    CMd5 state{};
    Md5Impl() { Md5_Init(&state); }
    void update(std::span<const std::uint8_t> bytes) override { Md5_Update(&state, bytes.data(), bytes.size()); }
    auto finish() -> std::string override {
        std::uint8_t out[AURORA_K_MAX_DIGEST] = {};
        Md5_Final(&state, out);
        return to_hex(std::span<const std::uint8_t>(out, 16));
    }
};

struct Sha1Impl final : Hasher::Impl {
    CSha1 state{};
    Sha1Impl() { Sha1_Init(&state); }
    void update(std::span<const std::uint8_t> bytes) override { Sha1_Update(&state, bytes.data(), bytes.size()); }
    auto finish() -> std::string override {
        std::uint8_t out[AURORA_K_MAX_DIGEST] = {};
        Sha1_Final(&state, out);
        return to_hex(std::span<const std::uint8_t>(out, 20));
    }
};

struct Sha256Impl final : Hasher::Impl {
    CSha256 state{};
    Sha256Impl() {
        // The SDK's CPU dispatch is process-wide and documented as a one-time setup.
        static std::once_flag once;
        std::call_once(once, [] { Sha256Prepare(); });
        Sha256_Init(&state);
    }
    void update(std::span<const std::uint8_t> bytes) override { Sha256_Update(&state, bytes.data(), bytes.size()); }
    auto finish() -> std::string override {
        std::uint8_t out[AURORA_K_MAX_DIGEST] = {};
        Sha256_Final(&state, out);
        return to_hex(std::span<const std::uint8_t>(out, 32));
    }
};

struct Blake3Impl final : Hasher::Impl {
    Blake3 state;
    void update(std::span<const std::uint8_t> bytes) override { state.update(bytes); }
    auto finish() -> std::string override { return state.finish(); }
};

}  // namespace

auto digest_name(Digest kind) noexcept -> const char * {
    switch (kind) {
    case Digest::Crc32:
        return "crc32";
    case Digest::Crc64:
        return "crc64";
    case Digest::Md5:
        return "md5";
    case Digest::Sha1:
        return "sha1";
    case Digest::Sha256:
        return "sha256";
    case Digest::Blake3:
        return "blake3";
    }
    return "unknown";
}

auto digest_size(Digest kind) noexcept -> std::size_t {
    switch (kind) {
    case Digest::Crc32:
        return 4;
    case Digest::Crc64:
        return 8;
    case Digest::Md5:
        return 16;
    case Digest::Sha1:
        return 20;
    case Digest::Sha256:
    case Digest::Blake3:
        return 32;
    }
    return 0;
}

auto digest_parse(std::string_view name, Digest &out) noexcept -> bool {
    static constexpr struct {
        std::string_view name;
        Digest kind;
    } AURORA_K_TABLE[] = {{.name = "crc32", .kind = Digest::Crc32},   {.name = "crc64", .kind = Digest::Crc64}, {.name = "md5", .kind = Digest::Md5},
                          {.name = "sha1", .kind = Digest::Sha1},      {.name = "sha-1", .kind = Digest::Sha1},  {.name = "sha256", .kind = Digest::Sha256},
                          {.name = "sha-256", .kind = Digest::Sha256}, {.name = "blake3", .kind = Digest::Blake3}};
    for (const auto &row : AURORA_K_TABLE) {
        if (name == row.name) {
            out = row.kind;
            return true;
        }
    }
    return false;
}

Hasher::Hasher(Digest kind, std::unique_ptr<Impl> impl) : kind_(kind), impl_(std::move(impl)) {}

Hasher::Hasher(Hasher &&other) noexcept = default;

auto Hasher::operator=(Hasher &&other) noexcept -> Hasher & = default;

Hasher::~Hasher() = default;

auto Hasher::create(Digest kind) -> Result<std::unique_ptr<Hasher>> {
    switch (kind) {
    case Digest::Crc32:
        return Result<std::unique_ptr<Hasher>>::success(std::unique_ptr<Hasher>(new Hasher(kind, std::make_unique<Crc32Impl>())));
    case Digest::Crc64:
        return Result<std::unique_ptr<Hasher>>::success(std::unique_ptr<Hasher>(new Hasher(kind, std::make_unique<Crc64Impl>())));
    case Digest::Md5:
        return Result<std::unique_ptr<Hasher>>::success(std::unique_ptr<Hasher>(new Hasher(kind, std::make_unique<Md5Impl>())));
    case Digest::Sha1:
        return Result<std::unique_ptr<Hasher>>::success(std::unique_ptr<Hasher>(new Hasher(kind, std::make_unique<Sha1Impl>())));
    case Digest::Sha256:
        return Result<std::unique_ptr<Hasher>>::success(std::unique_ptr<Hasher>(new Hasher(kind, std::make_unique<Sha256Impl>())));
    case Digest::Blake3:
        return Result<std::unique_ptr<Hasher>>::success(std::unique_ptr<Hasher>(new Hasher(kind, std::make_unique<Blake3Impl>())));
    }
    return Result<std::unique_ptr<Hasher>>::failure(
        make_error(AzErrorCode::FormatUnsupported, "hash: unknown algorithm", "pick one of crc32/crc64/md5/sha1/sha256/blake3"));
}

void Hasher::update(std::span<const std::uint8_t> bytes) {
    if (impl_ != nullptr && !bytes.empty()) {
        impl_->update(bytes);
    }
}

auto Hasher::finish() -> std::string {
    if (impl_ == nullptr) {
        return {};
    }
    std::string hex = impl_->finish();
    impl_.reset();  // consume: a second finish() would hash the final state twice
    return hex;
}

auto Hasher::kind() const noexcept -> Digest { return kind_; }

auto hash_bytes(std::span<const std::uint8_t> bytes, Digest kind) -> std::string {
    auto hasher = Hasher::create(kind);
    if (!hasher) {
        return {};
    }
    hasher.value()->update(bytes);
    return hasher.value()->finish();
}

auto hash_file(const std::string &path, Digest kind) -> Result<std::string> {
    auto hasher = Hasher::create(kind);
    if (!hasher) {
        return Result<std::string>::failure(hasher.error());
    }
    auto reader = io::FileReader::open(path);
    if (!reader) {
        return Result<std::string>::failure(reader.error());
    }
    // Heap, not stack: 1 MiB on the stack overflows the default 1 MB thread stack.
    std::vector<std::uint8_t> buffer(1U << 20);
    std::size_t got = 0;
    do {
        got = 0;
        auto read = reader.value()->read(buffer.data(), buffer.size(), got);
        if (!read) {
            return Result<std::string>::failure(read.error());
        }
        hasher.value()->update(std::span<const std::uint8_t>(buffer.data(), got));
    } while (got != 0);
    return Result<std::string>::success(hasher.value()->finish());
}

}  // namespace az::tools
