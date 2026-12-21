#pragma once

// A raw LZMA (LZMA1) stream decoder for the game's TLZC archive items, whose chunks are raw streams without an end
// marker. Decoding stops when `output_size` bytes have been written.

#include <cstdint>
#include <span>
#include <vector>

namespace tox2 {

// `props` is the 5-byte LZMA properties block (lc/lp/pb byte, little-endian dictionary size). Returns false on
// malformed input; `output` then holds what was decoded so far.
bool lzmaDecodeRaw(std::span<const std::uint8_t> props, std::span<const std::uint8_t> input, std::size_t output_size,
                   std::vector<std::uint8_t>& output);

}  // namespace tox2
