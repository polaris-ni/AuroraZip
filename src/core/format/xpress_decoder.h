#pragma once

/// @file src/core/format/xpress_decoder.h
/// @brief XPRESS (LZ77 + Huffman) chunk decoder, shared by the WIM reader (TASK.md T1.6).
///
/// WIM's "XPRESS" is the LZ77+Huffman variant of [MS-XCA], not the byte-oriented XPRESS
/// that some other Microsoft containers use. A chunk carries one 512-symbol Huffman code
/// (4-bit lengths, 256 bytes), then symbols that are either literals or match
/// descriptors. Chunks are independent: no dictionary carries over, so callers decode
/// chunk by chunk.

#include <cstdint>
#include <span>

#include "az/error.h"

namespace az::format::xpress {

/// @brief Decode one XPRESS chunk into exactly `out.size()` bytes.
/// @param in Compressed chunk bytes (the 256-byte code-length table is part of it).
/// @param out Destination; its size is the chunk's declared uncompressed length.
/// @return Success, or `FormatCorrupt` when the chunk ends mid-symbol or a match runs
///         outside the chunk.
[[nodiscard]] auto decompress(std::span<const std::uint8_t> in, std::span<std::uint8_t> out) -> Result<void>;

}  // namespace az::format::xpress
