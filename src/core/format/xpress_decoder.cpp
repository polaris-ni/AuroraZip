/// @file src/core/format/xpress_decoder.cpp
/// @brief XPRESS (LZ77 + Huffman) chunk decoder (TASK.md T1.6, FR-FMT-05).
///
/// Bits are stored in little-endian 16-bit coding units with the bits ordered high to
/// low inside each unit, and Huffman codewords are canonical. A symbol below 256 is a
/// literal byte; anything above is a match descriptor: its low nibble adds to the match
/// length, its high nibble is the number of offset bits that follow, and the offset gets
/// an implicit leading one (`1 << n | next n bits`) so offsets stay non-zero. Lengths
/// that overflow the nibble escape to a literal byte inside the bit stream, and a 0xFF
/// byte escapes again to a 16-bit little-endian length. Both escapes are read from the
/// byte cursor rather than through the bit buffer, which is what the reference decoders
/// do; the encoder therefore places them on a coding-unit boundary.

#include "xpress_decoder.h"

#include <array>
#include <cstring>
#include <vector>

namespace az::format::xpress {
namespace {

constexpr std::size_t K_SYMBOLS = 512;
constexpr unsigned K_MAX_CODEWORD = 15;
constexpr unsigned K_TABLE_BITS = 15;  ///< full-length table: one probe per symbol
constexpr unsigned K_NUM_CHARS = 256;
constexpr unsigned K_MIN_MATCH = 3;
constexpr unsigned K_MAX_OFFSET_BITS = 15;

/// @brief Canonical Huffman decode table, filled from the 512 4-bit lengths.
class Huffman {
  public:
    /// @brief Build from nibble-packed lengths (two symbols per byte).
    auto build(const std::uint8_t *packed) -> bool {
        std::array<unsigned, K_MAX_CODEWORD + 1> counts{};
        m_lengths_.assign(K_SYMBOLS, 0);
        for (std::size_t i = 0; i < K_SYMBOLS / 2; ++i) {
            m_lengths_[2 * i] = packed[i] & 0x0FU;
            m_lengths_[2 * i + 1] = packed[i] >> 4;
        }
        for (const std::uint8_t length : m_lengths_) {
            if (length > K_MAX_CODEWORD) {
                return false;
            }
            if (length != 0) {
                ++counts[length];
            }
        }
        // Canonical codes: each length restarts at (previous end) << 1.
        std::array<unsigned, K_MAX_CODEWORD + 1> next_code{};
        unsigned code = 0;
        for (unsigned length = 1; length <= K_MAX_CODEWORD; ++length) {
            code = (code + counts[length - 1]) << 1;
            next_code[length] = code;
        }
        if (counts[0] == K_SYMBOLS) {
            return false;  // an empty code cannot decode anything
        }
        m_table_.assign(std::size_t{1} << K_TABLE_BITS, Entry{});
        for (std::size_t symbol = 0; symbol < K_SYMBOLS; ++symbol) {
            const unsigned length = m_lengths_[symbol];
            if (length == 0) {
                continue;
            }
            const unsigned assigned = next_code[length]++;
            if (assigned >= (1U << length)) {
                return false;  // over-subscribed code
            }
            const unsigned shift = K_TABLE_BITS - length;
            const unsigned start = assigned << shift;
            const unsigned span = 1U << shift;
            for (unsigned probe = 0; probe < span; ++probe) {
                m_table_[start + probe] = Entry{static_cast<std::uint16_t>(symbol),
                                                static_cast<std::uint8_t>(length)};
            }
        }
        return true;
    }

    struct Entry {
        std::uint16_t symbol = 0;
        std::uint8_t length = 0;
    };

    [[nodiscard]] auto table() const noexcept -> const std::vector<Entry> & { return m_table_; }

  private:
    std::vector<std::uint8_t> m_lengths_;
    std::vector<Entry> m_table_;
};

/// @brief Bit reader over little-endian 16-bit coding units, MSB first inside each unit.
///
/// Mirrors the byte-cursor semantics of the reference decoders: literal bytes that the
/// format embeds (the length escapes) are taken from `next`, not from the bit buffer.
class BitReader {
  public:
    BitReader(std::span<const std::uint8_t> data) : data_(data) {}

    void ensure(unsigned bits) {
        while (bits_left_ < bits) {
            const std::uint16_t unit = unit_at(next_);
            next_ += 2;
            buffer_ |= static_cast<std::uint32_t>(unit) << (16 - bits_left_);
            bits_left_ += 16;
        }
    }

    [[nodiscard]] auto peek(unsigned bits) const noexcept -> std::uint32_t {
        return (buffer_ >> 1) >> (32 - bits - 1);
    }

    void drop(unsigned bits) noexcept {
        buffer_ <<= bits;
        bits_left_ -= bits;
    }

    [[nodiscard]] auto read(unsigned bits) -> std::uint32_t {
        ensure(bits);
        const std::uint32_t value = peek(bits);
        drop(bits);
        return value;
    }

    [[nodiscard]] auto byte() -> std::uint8_t {
        if (next_ >= data_.size()) {
            return 0;
        }
        return data_[next_++];
    }

    [[nodiscard]] auto u16() -> std::uint16_t {
        if (next_ + 2 > data_.size()) {
            return 0;
        }
        const std::uint16_t value =
            static_cast<std::uint16_t>(data_[next_] | (static_cast<std::uint16_t>(data_[next_ + 1]) << 8));
        next_ += 2;
        return value;
    }

  private:
    [[nodiscard]] auto unit_at(std::size_t at) const noexcept -> std::uint16_t {
        if (at + 2 > data_.size()) {
            return 0;  // past the end the reference treats missing bits as zeroes
        }
        return static_cast<std::uint16_t>(data_[at] | (static_cast<std::uint16_t>(data_[at + 1]) << 8));
    }

    std::span<const std::uint8_t> data_;
    std::uint32_t buffer_ = 0;   ///< bits are left-justified; the next bit is bit 31
    unsigned bits_left_ = 0;
    std::size_t next_ = 0;       ///< next coding unit
};

}  // namespace

auto decompress(std::span<const std::uint8_t> in, std::span<std::uint8_t> out) -> Result<void> {
    if (out.empty()) {
        return Result<void>::success();
    }
    if (in.size() < K_SYMBOLS / 2) {
        return Result<void>::failure(
            make_error(AzErrorCode::FormatCorrupt, "xpress: chunk shorter than its code-length table"));
    }
    Huffman code;
    if (!code.build(in.data())) {
        return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "xpress: chunk declares an invalid Huffman code"));
    }
    const auto &table = code.table();
    BitReader bits(in.subspan(K_SYMBOLS / 2));
    std::size_t produced = 0;
    while (produced < out.size()) {
        bits.ensure(K_MAX_CODEWORD);
        const Huffman::Entry entry = table[bits.peek(K_TABLE_BITS)];
        if (entry.length == 0) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "xpress: chunk hits an unused codeword"));
        }
        bits.drop(entry.length);
        const unsigned symbol = entry.symbol;
        if (symbol < K_NUM_CHARS) {
            out[produced++] = static_cast<std::uint8_t>(symbol);
            continue;
        }
        unsigned length = symbol & 0x0FU;
        const unsigned offset_bits = (symbol >> 4) & 0x0FU;
        if (offset_bits > K_MAX_OFFSET_BITS) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "xpress: match offset wider than 2^15"));
        }
        // wimlib ensures a full 16 bits here whether or not the offset needs them; the byte
        // cursor therefore moves on even for a one-bit offset, and a later length escape reads
        // from where that left it.
        bits.ensure(16);
        const std::uint32_t offset = (1U << offset_bits) | bits.read(offset_bits);
        if (length == 0x0FU) {
            length += bits.byte();
            if (length == 0x0FU + 0xFFU) {
                length = bits.u16();
            }
        }
        length += K_MIN_MATCH;
        if (offset > produced || length > out.size() - produced) {
            return Result<void>::failure(make_error(AzErrorCode::FormatCorrupt, "xpress: match runs outside the chunk"));
        }
        if (offset >= length) {
            std::memcpy(out.data() + produced, out.data() + produced - offset, length);
            produced += length;
        } else {
            // Overlapping copy: the source itself advances, so byte at a time.
            for (unsigned i = 0; i < length; ++i) {
                out[produced] = out[produced - offset];
                ++produced;
            }
        }
    }
    return Result<void>::success();
}

}  // namespace az::format::xpress
