/// @file src/core/format/lzx_decoder.cpp
/// @brief LZX decompressor core (TASK.md T1.6, FR-FMT-05).
///
/// Implemented from the published LZX format description as the reference decoders read
/// it, which is what makecab-produced cabinets actually contain:
///  - the stream opens with a 1-bit header: 0 means "no E8 size", 1 is followed by a
///    32-bit size;
///  - bits come MSB-first out of 16-bit little-endian words;
///  - a block is a 3-bit type plus a 24-bit length; verbatim and aligned blocks carry
///    one pretree per tree segment (main 0..256, main 256.., length), and the code
///    lengths are delta coded against the previous block;
///  - the R0/R1/R2 repeated-offset cache survives blocks;
///  - the E8 reversal runs per 32 KiB output frame, on the output copy only (the window
///    keeps the untranslated bytes so matches stay valid).
///
/// Deliberately independent of any third-party LZX implementation: the only external
/// dependency is the container that feeds bytes in.

#include "lzx_decoder.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace az::format::lzx {
namespace {

constexpr int kMaxCodeBits = 16;
constexpr int kPretreeElements = 20;
constexpr int kLengthElements = 249;
constexpr int kAlignedElements = 8;
constexpr int kMinMatch = 2;
constexpr int kFrameBytes = 32768;
constexpr int kPrimaryLengths = 256;  ///< literals end where the match symbols begin
constexpr std::uint8_t kCallOpcode = 0xE8;

/// @brief Footer bits per position slot, slots 0..50 (MS LZX 2.4 table).
constexpr std::array<int, 51> kExtraBits = {
    0,  0,  0,  0,  1,  1,  2,  2,  3,  3,  4,  4,  5,  5,  6,  6,  7,
    7,  8,  8,  9,  9,  10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15,
    16, 16, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17};

/// @brief Lowest value each position slot can encode, slots 0..50.
constexpr std::array<std::uint32_t, 51> kPositionBase = {
    0,       1,       2,       3,       4,       6,       8,       12,
    16,      24,      32,      48,      64,      96,      128,     192,
    256,     384,     512,     768,     1024,    1536,    2048,    3072,
    4096,    6144,    8192,    12288,   16384,   24576,   32768,   49152,
    65536,   98304,   131072,  196608,  262144,  393216,  524288,  655360,
    786432,  917504,  1048576, 1179648, 1310720, 1441792, 1572864, 1703936,
    1835008, 1966080, 2097152};

auto le32(const std::uint8_t *p) -> std::uint32_t {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

void store_le32(std::uint8_t *p, std::uint32_t value) {
    p[0] = static_cast<std::uint8_t>(value & 0xFFU);
    p[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFU);
    p[2] = static_cast<std::uint8_t>((value >> 16) & 0xFFU);
    p[3] = static_cast<std::uint8_t>((value >> 24) & 0xFFU);
}

auto corrupt(const char *what) -> Result<void> {
    return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, std::string{"lzx: "} + what));
}

/// @brief Canonical Huffman decoder built from code lengths.
struct Huffman {
    std::array<std::uint16_t, kMaxCodeBits + 1> count{};
    std::array<std::uint32_t, kMaxCodeBits + 1> first_code{};
    std::array<std::uint16_t, kMaxCodeBits + 1> first_index{};
    std::vector<std::uint16_t> symbols;

    /// @brief Build the decoding tables; an all-zero length set is an empty tree.
    auto build(std::span<const std::uint8_t> lens) -> bool {
        count.fill(0);
        std::uint32_t used = 0;
        for (const std::uint8_t len : lens) {
            if (len > kMaxCodeBits) {
                return false;
            }
            if (len != 0) {
                ++count[len];
                ++used;
            }
        }
        if (used == 0) {
            symbols.clear();
            return true;  // the length tree may legitimately be empty
        }
        std::uint32_t code = 0;
        std::uint16_t index = 0;
        for (int len = 1; len <= kMaxCodeBits; ++len) {
            first_code[len] = code;
            first_index[len] = index;
            code = (code + count[len]) << 1;
            index = static_cast<std::uint16_t>(index + count[len]);
        }
        if (code > (std::uint32_t{1} << (kMaxCodeBits + 1))) {
            return false;  // over-subscribed
        }
        symbols.assign(index, 0);
        std::array<std::uint16_t, kMaxCodeBits + 1> cursor = first_index;
        for (std::size_t sym = 0; sym < lens.size(); ++sym) {
            const std::uint8_t len = lens[sym];
            if (len != 0) {
                symbols[cursor[len]++] = static_cast<std::uint16_t>(sym);
            }
        }
        return true;
    }
};

}  // namespace

auto position_slots(int window_bits) noexcept -> int {
    if (window_bits < 15 || window_bits > 21) {
        return 0;
    }
    if (window_bits == 20) {
        return 42;
    }
    if (window_bits == 21) {
        return 50;
    }
    return window_bits * 2;
}

void undo_e8(std::span<std::uint8_t> frame, std::uint64_t frame_start, std::int32_t intel_filesize) noexcept {
    if (intel_filesize <= 0 || frame.size() <= 10) {
        return;
    }
    const std::size_t limit = frame.size() - 10;
    std::int64_t position = static_cast<std::int64_t>(frame_start);
    std::size_t at = 0;
    while (at < limit) {
        if (frame[at] != kCallOpcode) {
            ++at;
            ++position;
            continue;
        }
        ++at;  // now `at` points at the 32-bit operand
        const auto absolute = static_cast<std::int32_t>(le32(frame.data() + at));
        if (absolute >= -position && absolute < intel_filesize) {
            const auto relative = absolute >= 0 ? static_cast<std::uint32_t>(absolute - position)
                                                : static_cast<std::uint32_t>(absolute + intel_filesize);
            store_le32(frame.data() + at, relative);
        }
        at += 4;
        position += 5;
    }
}

struct Decoder::Impl {
    Impl(int bits, Refill source, std::uint64_t base)
        : window_bits(bits),
          slots(position_slots(bits)),
          main_elements(kPrimaryLengths + (8 * position_slots(bits))),
          window(static_cast<std::size_t>(std::size_t{1} << bits), 0),
          output_base(base),
          frame_index(base / static_cast<std::uint64_t>(kFrameBytes)),
          refill(std::move(source)) {
        main_lens.assign(static_cast<std::size_t>(main_elements), 0);
        length_lens.assign(kLengthElements, 0);
        aligned_lens.assign(kAlignedElements, 0);
    }

    int window_bits;
    int slots;
    int main_elements;
    std::vector<std::uint8_t> window;
    /// Where this decoder's first output byte sits in the container's decoded stream.
    /// Containers that restart decoding at a reset point (CHM's LZXC reset interval)
    /// create a fresh decoder per segment: the E8 transform needs the absolute
    /// position and the frame counter, not the per-segment one.
    std::uint64_t output_base = 0;
    std::uint64_t window_pos = 0;  ///< absolute output position, never rewinds
    std::uint64_t frame_index = 0;

    std::vector<std::uint8_t> in;
    std::size_t in_pos = 0;
    std::uint64_t bit_buf = 0;
    int bit_count = 0;
    Refill refill;

    /// LZX stream header: a 1-bit flag and, when set, the E8 size.
    bool eof = false;
    int pad_bytes = 0;
    bool header_read = false;
    std::int32_t intel_filesize = 0;
    bool intel_started = false;

    std::vector<std::uint8_t> main_lens;
    std::vector<std::uint8_t> length_lens;
    std::vector<std::uint8_t> aligned_lens;
    Huffman pretree;
    Huffman main_tree;
    Huffman length_tree;
    Huffman aligned_tree;

    int block_type = 0;
    std::uint32_t block_remaining = 0;
    std::uint32_t block_size = 0;

    std::uint32_t r0 = 1;
    std::uint32_t r1 = 1;
    std::uint32_t r2 = 1;

    std::vector<std::uint8_t> pending;  ///< decoded bytes not yet handed to a frame
    std::size_t pending_pos = 0;

    /// @brief Pull more compressed bytes through the container callback.
    auto pull() -> Result<void> {
        if (in_pos > (std::size_t{1} << 20)) {
            in.erase(in.begin(), std::next(in.begin(), static_cast<std::ptrdiff_t>(in_pos)));
            in_pos = 0;
        }
        if (!refill) {
            return corrupt("compressed stream ended");
        }
        return refill();
    }

    void feed(const std::uint8_t *data, std::size_t size) {
        in.insert(in.end(), data, data + size);
    }

    auto fill(int need) -> Result<void> {
        while (bit_count < need) {
            if (in_pos + 2 > in.size()) {
                if (!eof) {
                    // A container that has no more blocks left is reported as end of
                    // input; the reference readers then read the two virtual zero bytes
                    // the encoder may not have written.
                    if (!pull()) {
                        eof = true;
                    }
                }
                if (in_pos + 2 > in.size()) {
                    if (pad_bytes >= 2) {
                        return corrupt("compressed stream ended mid-symbol");
                    }
                    in.push_back(0);
                    ++pad_bytes;
                    continue;
                }
            }
            const std::uint32_t word =
                static_cast<std::uint32_t>(in[in_pos]) | (static_cast<std::uint32_t>(in[in_pos + 1]) << 8);
            in_pos += 2;
            if (bit_count > 0) {
                bit_buf &= (std::uint64_t{1} << bit_count) - 1;
            } else {
                bit_buf = 0;
            }
            bit_buf = (bit_buf << 16) | word;
            bit_count += 16;
        }
        return Result<void>::success();
    }

    auto read_bits(int bits) -> Result<std::uint32_t> {
        if (bits == 0) {
            return Result<std::uint32_t>::success(0);
        }
        auto ready = fill(bits);
        if (!ready) {
            return Result<std::uint32_t>::failure(ready.error());
        }
        bit_count -= bits;
        const auto mask = (std::uint32_t{1} << bits) - 1;
        return Result<std::uint32_t>::success(static_cast<std::uint32_t>(bit_buf >> bit_count) & mask);
    }

    auto read_raw_byte() -> Result<std::uint8_t> {
        if (in_pos >= in.size()) {
            auto more = pull();
            if (!more) {
                return Result<std::uint8_t>::failure(more.error());
            }
            if (in_pos >= in.size()) {
                return Result<std::uint8_t>::failure(
                    make_error(AzErrorCode::FormatCorrupt, "lzx: raw block byte missing"));
            }
        }
        return Result<std::uint8_t>::success(in[in_pos++]);
    }

    /// @brief Drop the rest of the current 16-bit word before a byte-aligned section.
    ///
    /// The reference readers discard everything buffered and, when the buffer happens to
    /// be empty, consume one full word: an uncompressed block always starts 1..16 bits
    /// away from the header, never 0.
    auto align_to_byte() -> Result<void> {
        if (bit_count == 0) {
            auto primed = fill(16);
            if (!primed) {
                return primed;
            }
        }
        bit_count = 0;
        bit_buf = 0;
        return Result<void>::success();
    }

    auto decode_symbol(const Huffman &tree) -> Result<std::uint16_t> {
        if (tree.symbols.empty()) {
            return Result<std::uint16_t>::failure(
                make_error(AzErrorCode::FormatCorrupt, "lzx: symbol from an empty tree"));
        }
        std::uint32_t code = 0;
        for (int len = 1; len <= kMaxCodeBits; ++len) {
            auto bit = read_bits(1);
            if (!bit) {
                return Result<std::uint16_t>::failure(bit.error());
            }
            code = (code << 1) | bit.value();
            const std::uint16_t count = tree.count[len];
            if (count != 0) {
                const std::uint32_t delta = code - tree.first_code[len];
                if (delta < count) {
                    return Result<std::uint16_t>::success(tree.symbols[tree.first_index[len] + delta]);
                }
            }
        }
        return Result<std::uint16_t>::failure(
            make_error(AzErrorCode::FormatCorrupt, "lzx: no Huffman code matched"));
    }

    /// @brief Read one segment of code lengths: a fresh pretree, then delta-coded runs.
    auto read_lens(std::vector<std::uint8_t> &lens, std::size_t first, std::size_t last) -> Result<void> {
        std::array<std::uint8_t, kPretreeElements> pretree_lens{};
        for (auto &len : pretree_lens) {
            auto value = read_bits(4);
            if (!value) {
                return Result<void>::failure(value.error());
            }
            len = static_cast<std::uint8_t>(value.value());
        }
        if (!pretree.build(pretree_lens)) {
            return corrupt("pretree code lengths invalid");
        }
        std::size_t i = first;
        while (i < last) {
            auto zz = decode_symbol(pretree);
            if (!zz) {
                return Result<void>::failure(zz.error());
            }
            const std::uint16_t z = zz.value();
            if (z == 17 || z == 18) {
                auto extra = read_bits(z == 17 ? 4 : 5);
                if (!extra) {
                    return Result<void>::failure(extra.error());
                }
                const std::size_t run = static_cast<std::size_t>(extra.value()) + (z == 17 ? 4 : 20);
                if (i + run > last) {
                    return corrupt("zero run overruns the tree");
                }
                std::fill_n(lens.begin() + static_cast<std::ptrdiff_t>(i), run, static_cast<std::uint8_t>(0));
                i += run;
                continue;
            }
            if (z == 19) {
                auto extra = read_bits(1);
                if (!extra) {
                    return Result<void>::failure(extra.error());
                }
                const std::size_t run = static_cast<std::size_t>(extra.value()) + 4;
                auto zz2 = decode_symbol(pretree);
                if (!zz2) {
                    return Result<void>::failure(zz2.error());
                }
                const auto value = static_cast<std::uint8_t>((lens[i] + 17 - zz2.value()) % 17);
                if (i + run > last) {
                    return corrupt("repeat run overruns the tree");
                }
                std::fill_n(lens.begin() + static_cast<std::ptrdiff_t>(i), run, value);
                i += run;
                continue;
            }
            lens[i] = static_cast<std::uint8_t>((lens[i] + 17 - z) % 17);
            ++i;
        }
        return Result<void>::success();
    }

    auto read_stream_header() -> Result<void> {
        auto flag = read_bits(1);
        if (!flag) {
            return Result<void>::failure(flag.error());
        }
        if (flag.value() != 0) {
            auto high = read_bits(16);
            if (!high) {
                return Result<void>::failure(high.error());
            }
            auto low = read_bits(16);
            if (!low) {
                return Result<void>::failure(low.error());
            }
            intel_filesize = static_cast<std::int32_t>((high.value() << 16) | low.value());
        }
        header_read = true;
        return Result<void>::success();
    }

    auto read_block_header() -> Result<void> {
        auto type = read_bits(3);
        if (!type) {
            return Result<void>::failure(type.error());
        }
        block_type = static_cast<int>(type.value());
        auto high = read_bits(16);
        if (!high) {
            return Result<void>::failure(high.error());
        }
        auto low = read_bits(8);
        if (!low) {
            return Result<void>::failure(low.error());
        }
        block_size = (high.value() << 8) | low.value();
        block_remaining = block_size;
        return Result<void>::success();
    }

    auto begin_block() -> Result<void> {
        // An odd-sized uncompressed block is padded to the next 16-bit boundary; the pad
        // byte sits before the header that follows.
        if (block_type == 3 && (block_size & 1U) != 0) {
            auto pad = read_raw_byte();
            if (!pad) {
                return Result<void>::failure(pad.error());
            }
        }
        auto header = read_block_header();
        if (!header) {
            return header;
        }
        if (block_type == 3) {
            intel_started = true;  // stored data may hold call targets
            auto aligned = align_to_byte();
            if (!aligned) {
                return aligned;
            }
            std::array<std::uint8_t, 12> state{};
            for (auto &byte : state) {
                auto value = read_raw_byte();
                if (!value) {
                    return Result<void>::failure(value.error());
                }
                byte = value.value();
            }
            r0 = le32(state.data());
            r1 = le32(state.data() + 4);
            r2 = le32(state.data() + 8);
            if (r0 >= window.size() || r1 >= window.size() || r2 >= window.size()) {
                return corrupt("repeated offset beyond the window");
            }
            return Result<void>::success();
        }
        if (block_type != 1 && block_type != 2) {
            return corrupt("reserved block type");
        }
        if (block_type == 2) {
            for (auto &len : aligned_lens) {
                auto value = read_bits(3);
                if (!value) {
                    return Result<void>::failure(value.error());
                }
                len = static_cast<std::uint8_t>(value.value());
            }
            if (!aligned_tree.build(aligned_lens)) {
                return corrupt("aligned tree code lengths invalid");
            }
        }
        auto main_head = read_lens(main_lens, 0, kPrimaryLengths);
        if (!main_head) {
            return main_head;
        }
        auto main_tail = read_lens(main_lens, kPrimaryLengths, main_lens.size());
        if (!main_tail) {
            return main_tail;
        }
        if (!main_tree.build(main_lens)) {
            return corrupt("main tree code lengths invalid");
        }
        if (main_lens[kCallOpcode] != 0) {
            intel_started = true;  // the block can contain 0xE8 literals
        }
        auto length_head = read_lens(length_lens, 0, length_lens.size());
        if (!length_head) {
            return length_head;
        }
        if (!length_tree.build(length_lens)) {
            return corrupt("length tree code lengths invalid");
        }
        return Result<void>::success();
    }

    void emit(std::uint8_t byte) {
        window[static_cast<std::size_t>(window_pos) & (window.size() - 1)] = byte;
        ++window_pos;
        pending.push_back(byte);
    }

    /// @brief Drop the padding bits that close a 32 KiB frame.
    ///
    /// Cabinets store one frame per CFDATA block and every block holds an even number of
    /// bytes: the encoder pads each frame's bitstream to a 16-bit boundary, so the tail of
    /// the last word is padding and must not be read as the next frame's header.
    void align_frame() {
        const int drop = bit_count % 16;
        if (drop != 0) {
            bit_buf >>= drop;
            bit_count -= drop;
        }
    }

    /// @brief Decode one token (or one raw byte) into `pending`.
    auto step() -> Result<void> {
        while (block_remaining == 0) {
            auto opened = begin_block();
            if (!opened) {
                return opened;
            }
        }
        if (block_type == 3) {
            auto byte = read_raw_byte();
            if (!byte) {
                return Result<void>::failure(byte.error());
            }
            emit(byte.value());
            --block_remaining;
            return Result<void>::success();
        }

        auto symbol = decode_symbol(main_tree);
        if (!symbol) {
            return Result<void>::failure(symbol.error());
        }
        if (symbol.value() < kPrimaryLengths) {
            emit(static_cast<std::uint8_t>(symbol.value()));
            --block_remaining;
            return Result<void>::success();
        }
        const std::uint16_t match = static_cast<std::uint16_t>(symbol.value() - kPrimaryLengths);
        std::uint32_t length = match & 7U;
        const std::uint32_t slot = static_cast<std::uint32_t>(match) >> 3;
        if (slot >= static_cast<std::uint32_t>(slots)) {
            return corrupt("position slot beyond the window");
        }
        if (length == 7) {
            auto extra = decode_symbol(length_tree);
            if (!extra) {
                return Result<void>::failure(extra.error());
            }
            length += extra.value();
        }
        length += kMinMatch;

        std::uint32_t offset = 0;
        if (slot == 0) {
            offset = r0;
        } else if (slot == 1) {
            offset = r1;
            r1 = r0;
            r0 = offset;
        } else if (slot == 2) {
            // The reference decoders (mspack lzxd.c, chmlib lzx.c) only refill R0 and
            // leave R1 untouched for the R2 slot; the LRU rotation the LZX prose
            // describes is not what encoders implement.
            offset = r2;
            r2 = r0;
            r0 = offset;
        } else {
            const int extra_bits = kExtraBits[slot];
            std::uint32_t value = kPositionBase[slot];
            if (block_type == 2 && extra_bits >= 3) {
                if (extra_bits > 3) {
                    auto high = read_bits(extra_bits - 3);
                    if (!high) {
                        return Result<void>::failure(high.error());
                    }
                    value += high.value() << 3;
                }
                auto low = decode_symbol(aligned_tree);
                if (!low) {
                    return Result<void>::failure(low.error());
                }
                value += low.value();
            } else if (extra_bits > 0) {
                auto footer = read_bits(extra_bits);
                if (!footer) {
                    return Result<void>::failure(footer.error());
                }
                value += footer.value();
            }
            offset = value - 2;
            r2 = r1;
            r1 = r0;
            r0 = offset;
        }

        if (offset == 0 || offset > window_pos || offset > window.size()) {
            return corrupt("match offset outside the window");
        }
        if (length > block_remaining) {
            return corrupt("match runs past its block");
        }
        for (std::uint32_t i = 0; i < length; ++i) {
            const std::uint8_t byte =
                window[static_cast<std::size_t>(window_pos - offset) & (window.size() - 1)];
            emit(byte);
        }
        block_remaining -= length;
        return Result<void>::success();
    }
};

Decoder::Decoder(int window_bits, Refill refill, std::uint64_t output_base)
    : impl_(std::make_unique<Impl>(window_bits, std::move(refill), output_base)) {}

Decoder::~Decoder() = default;

void Decoder::feed(const std::uint8_t *data, std::size_t size) { impl_->feed(data, size); }

auto Decoder::decode_frame(std::span<std::uint8_t> out) -> Result<void> {
    if (!impl_->header_read) {
        auto header = impl_->read_stream_header();
        if (!header) {
            return header;
        }
    }
    std::size_t produced = 0;
    while (produced < out.size()) {
        if (impl_->pending_pos < impl_->pending.size()) {
            const std::size_t take = std::min(impl_->pending.size() - impl_->pending_pos, out.size() - produced);
            std::memcpy(out.data() + produced, impl_->pending.data() + impl_->pending_pos, take);
            impl_->pending_pos += take;
            produced += take;
            continue;
        }
        impl_->pending.clear();
        impl_->pending_pos = 0;
        auto stepped = impl_->step();
        if (!stepped) {
            return stepped;
        }
    }
    impl_->align_frame();
    const std::uint64_t frame_start = impl_->output_base + impl_->window_pos - out.size();
    if (impl_->intel_started && impl_->intel_filesize != 0 && impl_->frame_index < 32768) {
        undo_e8(out, frame_start, impl_->intel_filesize);
    }
    ++impl_->frame_index;
    return Result<void>::success();
}

auto Decoder::bytes_out() const noexcept -> std::uint64_t { return impl_->window_pos; }

}  // namespace az::format::lzx
