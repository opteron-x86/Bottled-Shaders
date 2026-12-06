#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace streamlod
{
// Self-contained RFC 1951 raw DEFLATE decompressor (zero external library dependency).
// If `expectedSize > 0`, reserves/validates output without letting malformed input allocate unbounded memory.
[[nodiscard]] std::optional<std::vector<std::uint8_t>> InflateRaw(
    std::span<const std::uint8_t> compressed,
    std::size_t expectedSize = 0u,
    std::size_t maxOutputBytes = 256u * 1024u * 1024u);

// Self-contained RFC 1950 zlib stream decompressor (used by TES4 compressed records and BSA v104).
[[nodiscard]] std::optional<std::vector<std::uint8_t>> DecompressZlib(
    std::span<const std::uint8_t> compressed,
    std::size_t expectedSize = 0u,
    std::size_t maxOutputBytes = 256u * 1024u * 1024u);

// Self-contained LZ4 raw block compressor & decompressor.
[[nodiscard]] std::vector<std::uint8_t> CompressLz4Block(
    std::span<const std::uint8_t> uncompressed);

[[nodiscard]] std::optional<std::vector<std::uint8_t>> DecompressLz4Block(
    std::span<const std::uint8_t> compressed,
    std::size_t expectedSize);

// Self-contained LZ4 Frame Format v1.6 decompressor (used by Skyrim SE BSA v105).
[[nodiscard]] std::optional<std::vector<std::uint8_t>> DecompressLz4Frame(
    std::span<const std::uint8_t> compressed,
    std::size_t expectedSize = 0u,
    std::size_t maxOutputBytes = 256u * 1024u * 1024u);

} // namespace streamlod
