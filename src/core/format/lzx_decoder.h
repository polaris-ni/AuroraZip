/// @file src/core/format/lzx_decoder.h
/// @brief LZX decompressor core, product-owned (TASK.md T1.6, FR-FMT-05).
///
/// LZX is the shared entropy layer behind Cabinet (LZX folders), CHM and WIM. This
/// class decodes the raw LZX bitstream that those containers wrap; container framing
/// (CFDATA blocks, CHM control blocks, WIM chunks) stays with each reader.
///
/// The decoder is driven frame by frame: LZX output is organised in 32 KiB frames and
/// every frame goes through the E8 (x86 CALL) reversal, which the decoder applies itself
/// because it owns the absolute output position. Compressed input is pulled through a
/// caller-supplied `Refill` callback, so a container can hand over one block at a time
/// instead of buffering the whole folder.
///
/// Supported: window 2^15..2^21, block types verbatim (1), aligned offset (2) and
/// uncompressed (3), the R0/R1/R2 repeated-offset cache and the main/length/aligned
/// Huffman trees. Stream reset intervals are handled by the container, which starts a
/// fresh decoder at every reset point and sets `output_base` accordingly; LZX DELTA
/// (wider windows, extra lengths, chunk header) is out of scope.

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "az/error.h"

namespace az::format::lzx {

/// @brief Reverse the encoder's E8 (x86 near CALL) translation over one output frame.
///
/// The encoder rewrote 32-bit near-CALL targets that point inside the original file into
/// absolute addresses so equal call sites match; the decoder restores the relative form.
/// Only values that could have been rewritten are touched: the operand must satisfy
/// `operand >= -position` and `operand < intel_filesize`, which keeps data that merely
/// happens to contain 0xE8 intact. The last ten bytes of every frame are left alone.
/// @param frame Frame bytes, modified in place.
/// @param frame_start Offset of this frame inside the decoded stream (the encoder's
///        `curpos` origin).
/// @param intel_filesize Size the encoder declared in the stream header; 0 disables the
///        transform entirely.
void undo_e8(std::span<std::uint8_t> frame, std::uint64_t frame_start, std::int32_t intel_filesize) noexcept;

/// @brief Number of position slots a window size implies (MS LZX 2.4).
/// @param window_bits log2 of the window size, 15..21.
/// @return Slot count, or 0 when the window size is not valid.
[[nodiscard]] auto position_slots(int window_bits) noexcept -> int;

/// @brief Streaming LZX decoder.
class Decoder {
  public:
    /// @brief Pulls more compressed bytes from the container.
    ///
    /// Called whenever the bit reader runs dry. The implementation must hand the next
    /// chunk to `feed()`; returning failure aborts the decode with that error.
    using Refill = std::function<Result<void>()>;

    /// @param window_bits log2 of the window size, 15..21.
    /// @param refill Input source; may be empty when all bytes are fed up front.
    /// @param output_base Offset of this decoder's first output byte inside the
    ///        container's decoded stream. Non-zero when the container restarts decoding
    ///        at a reset point (CHM resets every `reset_interval` frames): the E8
    ///        transform and its frame counter are absolute, not per-segment.
    Decoder(int window_bits, Refill refill, std::uint64_t output_base = 0);
    ~Decoder();

    Decoder(const Decoder &) = delete;
    auto operator=(const Decoder &) -> Decoder & = delete;
    Decoder(Decoder &&) = delete;
    auto operator=(Decoder &&) -> Decoder & = delete;

    /// @brief Append compressed bytes to the input buffer.
    void feed(const std::uint8_t *data, std::size_t size);

    /// @brief Decode exactly `out.size()` bytes of one frame.
    ///
    /// Bits left over from the previous frame stay pending; a match that runs past the
    /// frame boundary is carried into the next call. The E8 reversal runs on the frame
    /// before it is returned.
    /// @param out Frame buffer; filled completely on success.
    /// @return Success once the frame is full.
    auto decode_frame(std::span<std::uint8_t> out) -> Result<void>;

    /// @brief Bytes decoded so far across all frames.
    [[nodiscard]] auto bytes_out() const noexcept -> std::uint64_t;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace az::format::lzx
