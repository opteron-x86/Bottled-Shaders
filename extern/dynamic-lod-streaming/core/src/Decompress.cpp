#include "streamlod/Decompress.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace streamlod
{
namespace
{
// ---------------------------------------------------------------------------
// RFC 1951 DEFLATE Inflate implementation (clean, bounds-checked, zero-dep)
// ---------------------------------------------------------------------------
class BitReader
{
public:
    explicit BitReader(std::span<const std::uint8_t> data) noexcept
        : data_(data)
    {
    }

    [[nodiscard]] bool EnsureBits(int count) noexcept
    {
        while (bitCount_ < count)
        {
            if (bytePos_ >= data_.size())
            {
                return false;
            }
            bitBuf_ |= static_cast<std::uint64_t>(data_[bytePos_++]) << bitCount_;
            bitCount_ += 8;
        }
        return true;
    }

    [[nodiscard]] std::uint32_t PeekBits(int count) noexcept
    {
        while (bitCount_ < count && bytePos_ < data_.size())
        {
            bitBuf_ |= static_cast<std::uint64_t>(data_[bytePos_++]) << bitCount_;
            bitCount_ += 8;
        }
        return static_cast<std::uint32_t>(bitBuf_ & ((1ull << count) - 1ull));
    }

    void DropBits(int count) noexcept
    {
        bitBuf_ >>= count;
        bitCount_ -= count;
    }

    [[nodiscard]] bool ReadBits(int count, std::uint32_t& out) noexcept
    {
        if (count == 0)
        {
            out = 0u;
            return true;
        }
        if (!EnsureBits(count))
        {
            return false;
        }
        out = static_cast<std::uint32_t>(bitBuf_ & ((1ull << count) - 1ull));
        DropBits(count);
        return true;
    }

    void AlignToByte() noexcept
    {
        const int discard = bitCount_ & 7;
        DropBits(discard);
    }

    [[nodiscard]] bool ReadAlignedBytes(std::uint8_t* dst, std::size_t count) noexcept
    {
        AlignToByte();
        std::size_t written = 0u;
        while (written < count && bitCount_ >= 8)
        {
            dst[written++] = static_cast<std::uint8_t>(bitBuf_ & 0xFFu);
            DropBits(8);
        }
        const std::size_t rem = count - written;
        if (rem > 0u)
        {
            if (bytePos_ + rem > data_.size())
            {
                return false;
            }
            std::memcpy(dst + written, data_.data() + bytePos_, rem);
            bytePos_ += rem;
        }
        return true;
    }

    [[nodiscard]] int BitCount() const noexcept { return bitCount_; }

private:
    std::span<const std::uint8_t> data_;
    std::size_t bytePos_ = 0u;
    std::uint64_t bitBuf_ = 0ull;
    int bitCount_ = 0;
};

struct HuffmanTree
{
    static constexpr int kMaxBits = 15;
    static constexpr int kMaxSymbols = 288;

    std::array<std::uint16_t, kMaxBits + 1> count{};
    std::array<std::uint16_t, kMaxSymbols> symbols{};

    [[nodiscard]] bool Build(std::span<const std::uint8_t> lengths) noexcept
    {
        count.fill(0u);
        for (const std::uint8_t len : lengths)
        {
            if (len > kMaxBits)
            {
                return false;
            }
            ++count[len];
        }
        if (count[0] == lengths.size())
        {
            return true;
        }

        // Verify code tree is not over-subscribed.
        int left = 1;
        for (int len = 1; len <= kMaxBits; ++len)
        {
            left <<= 1;
            left -= count[len];
            if (left < 0)
            {
                return false;
            }
        }

        std::array<std::uint16_t, kMaxBits + 1> offsets{};
        for (int len = 1; len < kMaxBits; ++len)
        {
            offsets[len + 1] = static_cast<std::uint16_t>(offsets[len] + count[len]);
        }

        for (std::size_t sym = 0; sym < lengths.size(); ++sym)
        {
            const std::uint8_t len = lengths[sym];
            if (len != 0u)
            {
                symbols[offsets[len]++] = static_cast<std::uint16_t>(sym);
            }
        }
        return true;
    }

    [[nodiscard]] bool Decode(BitReader& br, std::uint16_t& outSym) const noexcept
    {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= kMaxBits; ++len)
        {
            std::uint32_t bit = 0u;
            if (!br.ReadBits(1, bit))
            {
                return false;
            }
            code |= static_cast<int>(bit);
            const int cnt = count[len];
            if (code - cnt < first)
            {
                outSym = symbols[static_cast<std::size_t>(index + (code - first))];
                return true;
            }
            index += cnt;
            first += cnt;
            first <<= 1;
            code <<= 1;
        }
        return false;
    }
};

[[nodiscard]] bool DecodeCompressedBlock(
    BitReader& br,
    const HuffmanTree& litLenTree,
    const HuffmanTree& distTree,
    std::vector<std::uint8_t>& out,
    std::size_t maxOutputBytes)
{
    static constexpr std::uint16_t kLenBase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static constexpr std::uint8_t kLenExtra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static constexpr std::uint16_t kDistBase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
        8193, 12289, 16385, 24577
    };
    static constexpr std::uint8_t kDistExtra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };

    while (true)
    {
        std::uint16_t sym = 0u;
        if (!litLenTree.Decode(br, sym))
        {
            return false;
        }
        if (sym < 256u)
        {
            if (out.size() >= maxOutputBytes)
            {
                return false;
            }
            out.push_back(static_cast<std::uint8_t>(sym));
        }
        else if (sym == 256u)
        {
            return true;
        }
        else
        {
            const std::uint32_t lenIdx = sym - 257u;
            if (lenIdx >= 29u)
            {
                return false;
            }
            std::uint32_t extra = 0u;
            if (!br.ReadBits(kLenExtra[lenIdx], extra))
            {
                return false;
            }
            const std::size_t length = static_cast<std::size_t>(kLenBase[lenIdx]) + extra;

            std::uint16_t distSym = 0u;
            if (!distTree.Decode(br, distSym) || distSym >= 30u)
            {
                return false;
            }
            std::uint32_t distExtra = 0u;
            if (!br.ReadBits(kDistExtra[distSym], distExtra))
            {
                return false;
            }
            const std::size_t distance = static_cast<std::size_t>(kDistBase[distSym]) + distExtra;
            if (distance == 0u || distance > out.size() || out.size() + length > maxOutputBytes)
            {
                return false;
            }

            const std::size_t startOut = out.size();
            out.resize(startOut + length);
            std::uint8_t* dst = out.data() + startOut;
            const std::uint8_t* src = dst - distance;
            for (std::size_t i = 0; i < length; ++i)
            {
                dst[i] = src[i];
            }
        }
    }
}

[[nodiscard]] std::uint32_t ReadLe32(const std::uint8_t* p) noexcept
{
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8u) |
           (static_cast<std::uint32_t>(p[2]) << 16u) |
           (static_cast<std::uint32_t>(p[3]) << 24u);
}

[[nodiscard]] bool DecompressLz4BlockAppend(
    std::span<const std::uint8_t> src,
    std::vector<std::uint8_t>& out,
    std::size_t maxOutputBytes)
{
    std::size_t pos = 0u;
    const std::size_t end = src.size();

    while (pos < end)
    {
        const std::uint8_t token = src[pos++];
        std::size_t litLen = (token >> 4u) & 0x0Fu;
        if (litLen == 15u)
        {
            while (true)
            {
                if (pos >= end)
                {
                    return false;
                }
                const std::uint8_t add = src[pos++];
                litLen += add;
                if (litLen > maxOutputBytes)
                {
                    return false;
                }
                if (add != 255u)
                {
                    break;
                }
            }
        }

        if (pos + litLen > end || out.size() + litLen > maxOutputBytes)
        {
            return false;
        }
        if (litLen > 0u)
        {
            const std::size_t base = out.size();
            out.resize(base + litLen);
            std::memcpy(out.data() + base, src.data() + pos, litLen);
            pos += litLen;
        }

        // Last sequence ends immediately after literals (no offset/match).
        if (pos >= end)
        {
            break;
        }

        if (pos + 2u > end)
        {
            return false;
        }
        const std::size_t offset =
            static_cast<std::size_t>(src[pos]) | (static_cast<std::size_t>(src[pos + 1u]) << 8u);
        pos += 2u;
        if (offset == 0u || offset > out.size())
        {
            return false;
        }

        std::size_t matchLen = (token & 0x0Fu) + 4u;
        if ((token & 0x0Fu) == 15u)
        {
            while (true)
            {
                if (pos >= end)
                {
                    return false;
                }
                const std::uint8_t add = src[pos++];
                matchLen += add;
                if (matchLen > maxOutputBytes)
                {
                    return false;
                }
                if (add != 255u)
                {
                    break;
                }
            }
        }

        if (out.size() + matchLen > maxOutputBytes)
        {
            return false;
        }
        const std::size_t base = out.size();
        out.resize(base + matchLen);
        std::uint8_t* dst = out.data() + base;
        const std::uint8_t* ref = dst - offset;
        for (std::size_t i = 0; i < matchLen; ++i)
        {
            dst[i] = ref[i];
        }
    }

    return true;
}
} // namespace

std::optional<std::vector<std::uint8_t>> InflateRaw(
    std::span<const std::uint8_t> compressed,
    std::size_t expectedSize,
    std::size_t maxOutputBytes)
{
    if (expectedSize > maxOutputBytes)
    {
        return std::nullopt;
    }

    std::vector<std::uint8_t> out;
    if (expectedSize > 0u)
    {
        out.reserve(expectedSize);
    }

    // Build fixed Huffman trees lazily on first use.
    HuffmanTree fixedLitLen{};
    HuffmanTree fixedDist{};
    bool fixedBuilt = false;

    BitReader br(compressed);
    bool isFinal = false;

    while (!isFinal)
    {
        std::uint32_t bfinal = 0u;
        std::uint32_t btype = 0u;
        if (!br.ReadBits(1, bfinal) || !br.ReadBits(2, btype))
        {
            return std::nullopt;
        }
        isFinal = bfinal != 0u;

        if (btype == 0u)
        {
            // Stored (uncompressed) block
            std::uint8_t hdr[4]{};
            if (!br.ReadAlignedBytes(hdr, 4u))
            {
                return std::nullopt;
            }
            const std::uint16_t len = static_cast<std::uint16_t>(hdr[0] | (hdr[1] << 8u));
            const std::uint16_t nlen = static_cast<std::uint16_t>(hdr[2] | (hdr[3] << 8u));
            if (static_cast<std::uint16_t>(len ^ 0xFFFFu) != nlen)
            {
                return std::nullopt;
            }
            if (out.size() + len > maxOutputBytes)
            {
                return std::nullopt;
            }
            const std::size_t base = out.size();
            out.resize(base + len);
            if (len > 0u && !br.ReadAlignedBytes(out.data() + base, len))
            {
                return std::nullopt;
            }
        }
        else if (btype == 1u)
        {
            // Fixed Huffman codes
            if (!fixedBuilt)
            {
                std::array<std::uint8_t, 288> litLens{};
                for (std::size_t i = 0; i <= 143; ++i) litLens[i] = 8u;
                for (std::size_t i = 144; i <= 255; ++i) litLens[i] = 9u;
                for (std::size_t i = 256; i <= 279; ++i) litLens[i] = 7u;
                for (std::size_t i = 280; i <= 287; ++i) litLens[i] = 8u;

                std::array<std::uint8_t, 32> distLens{};
                distLens.fill(5u);

                if (!fixedLitLen.Build(litLens) || !fixedDist.Build(distLens))
                {
                    return std::nullopt;
                }
                fixedBuilt = true;
            }

            if (!DecodeCompressedBlock(br, fixedLitLen, fixedDist, out, maxOutputBytes))
            {
                return std::nullopt;
            }
        }
        else if (btype == 2u)
        {
            // Dynamic Huffman codes
            std::uint32_t hlit = 0u;
            std::uint32_t hdist = 0u;
            std::uint32_t hclen = 0u;
            if (!br.ReadBits(5, hlit) || !br.ReadBits(5, hdist) || !br.ReadBits(4, hclen))
            {
                return std::nullopt;
            }
            const std::size_t numLit = static_cast<std::size_t>(hlit) + 257u;
            const std::size_t numDist = static_cast<std::size_t>(hdist) + 1u;
            const std::size_t numCode = static_cast<std::size_t>(hclen) + 4u;
            if (numLit > 286u || numDist > 30u)
            {
                return std::nullopt;
            }

            static constexpr std::uint8_t kCodeOrder[19] = {
                16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
            };
            std::array<std::uint8_t, 19> codeLens{};
            for (std::size_t i = 0; i < numCode; ++i)
            {
                std::uint32_t v = 0u;
                if (!br.ReadBits(3, v))
                {
                    return std::nullopt;
                }
                codeLens[kCodeOrder[i]] = static_cast<std::uint8_t>(v);
            }

            HuffmanTree codeTree{};
            if (!codeTree.Build(codeLens))
            {
                return std::nullopt;
            }

            std::array<std::uint8_t, 286 + 30> lengths{};
            const std::size_t totalLens = numLit + numDist;
            std::size_t idx = 0u;
            while (idx < totalLens)
            {
                std::uint16_t sym = 0u;
                if (!codeTree.Decode(br, sym))
                {
                    return std::nullopt;
                }
                if (sym < 16u)
                {
                    lengths[idx++] = static_cast<std::uint8_t>(sym);
                }
                else
                {
                    std::uint32_t repeat = 0u;
                    std::uint8_t fillVal = 0u;
                    if (sym == 16u)
                    {
                        if (idx == 0u || !br.ReadBits(2, repeat))
                        {
                            return std::nullopt;
                        }
                        repeat += 3u;
                        fillVal = lengths[idx - 1u];
                    }
                    else if (sym == 17u)
                    {
                        if (!br.ReadBits(3, repeat))
                        {
                            return std::nullopt;
                        }
                        repeat += 3u;
                    }
                    else if (sym == 18u)
                    {
                        if (!br.ReadBits(7, repeat))
                        {
                            return std::nullopt;
                        }
                        repeat += 11u;
                    }
                    else
                    {
                        return std::nullopt;
                    }

                    if (idx + repeat > totalLens)
                    {
                        return std::nullopt;
                    }
                    for (std::uint32_t r = 0; r < repeat; ++r)
                    {
                        lengths[idx++] = fillVal;
                    }
                }
            }

            HuffmanTree litLenTree{};
            HuffmanTree distTree{};
            if (!litLenTree.Build({ lengths.data(), numLit }) ||
                !distTree.Build({ lengths.data() + numLit, numDist }))
            {
                return std::nullopt;
            }

            if (!DecodeCompressedBlock(br, litLenTree, distTree, out, maxOutputBytes))
            {
                return std::nullopt;
            }
        }
        else
        {
            return std::nullopt;
        }
    }

    if (expectedSize > 0u && out.size() != expectedSize)
    {
        return std::nullopt;
    }
    return out;
}

std::optional<std::vector<std::uint8_t>> DecompressZlib(
    std::span<const std::uint8_t> compressed,
    std::size_t expectedSize,
    std::size_t maxOutputBytes)
{
    if (compressed.size() < 6u)
    {
        return std::nullopt;
    }

    const std::uint8_t cmf = compressed[0];
    const std::uint8_t flg = compressed[1];
    // RFC 1950 header check: CM == 8 (DEFLATE), CINFO <= 7, (CMF*256 + FLG) % 31 == 0
    if ((cmf & 0x0Fu) != 8u || (cmf >> 4u) > 7u || (((cmf << 8u) | flg) % 31u) != 0u)
    {
        return std::nullopt;
    }

    std::size_t headerBytes = 2u;
    if ((flg & 0x20u) != 0u)
    {
        // Preset dictionary flag (rare in TES4/BSA, skip 4-byte dict ID)
        headerBytes += 4u;
        if (compressed.size() < headerBytes + 4u)
        {
            return std::nullopt;
        }
    }

    return InflateRaw(compressed.subspan(headerBytes), expectedSize, maxOutputBytes);
}

std::vector<std::uint8_t> CompressLz4Block(std::span<const std::uint8_t> uncompressed)
{
    std::vector<std::uint8_t> out;
    const std::size_t srcSize = uncompressed.size();
    if (srcSize == 0u)
    {
        return out;
    }

    const std::uint8_t* src = uncompressed.data();
    out.reserve(srcSize + (srcSize / 255u) + 16u);

    auto appendExtendedLength = [&](std::size_t extraLen) {
        while (extraLen >= 255u)
        {
            out.push_back(255u);
            extraLen -= 255u;
        }
        out.push_back(static_cast<std::uint8_t>(extraLen));
    };

    auto emitLiterals = [&](std::size_t anchor, std::size_t litLen, bool isLastSequence, std::size_t matchLen) {
        const std::uint8_t litNibble = static_cast<std::uint8_t>(std::min<std::size_t>(litLen, 15u));
        const std::uint8_t matchNibble = isLastSequence
            ? 0u
            : static_cast<std::uint8_t>(std::min<std::size_t>(matchLen - 4u, 15u));
        out.push_back(static_cast<std::uint8_t>((litNibble << 4u) | matchNibble));
        if (litLen >= 15u)
        {
            appendExtendedLength(litLen - 15u);
        }
        if (litLen > 0u)
        {
            out.insert(out.end(), src + anchor, src + anchor + litLen);
        }
    };

    constexpr std::size_t kMinMatch = 4u;
    constexpr std::size_t kLastLiterals = 5u;
    constexpr std::size_t kMfLimit = 12u;
    constexpr std::size_t kMaxDistance = 65535u;
    constexpr std::uint32_t kHashBits = 14u;
    constexpr std::size_t kHashTableSize = 1u << kHashBits;

    if (srcSize < kMfLimit)
    {
        emitLiterals(0u, srcSize, true, 0u);
        return out;
    }

    std::vector<std::uint32_t> hashTable(kHashTableSize, 0xFFFFFFFFu);

    auto hash4 = [&](std::size_t p) noexcept -> std::uint32_t {
        std::uint32_t v = 0u;
        std::memcpy(&v, src + p, sizeof(v));
        return (v * 2654435761u) >> (32u - kHashBits);
    };

    const std::size_t matchLimit = srcSize - kLastLiterals;
    const std::size_t mfLimit = srcSize - kMfLimit;

    std::size_t anchor = 0u;
    std::size_t ip = 0u;
    hashTable[hash4(0u)] = 0u;
    ++ip;

    while (ip <= mfLimit)
    {
        // Search for a 4-byte match using step acceleration on incompressible runs.
        std::size_t ref = 0u;
        bool found = false;
        std::size_t step = 1u;
        std::size_t searchMatchNb = 1u << 6u;

        while (ip <= mfLimit)
        {
            const std::uint32_t h = hash4(ip);
            const std::uint32_t candidate = hashTable[h];
            hashTable[h] = static_cast<std::uint32_t>(ip);

            if (candidate != 0xFFFFFFFFu &&
                ip > candidate &&
                (ip - candidate) <= kMaxDistance &&
                std::memcmp(src + candidate, src + ip, kMinMatch) == 0)
            {
                ref = candidate;
                found = true;
                break;
            }

            ip += step;
            step = searchMatchNb >> 6u;
            ++searchMatchNb;
        }

        if (!found)
        {
            break;
        }

        // Extend match backwards while literals allow.
        while (ip > anchor && ref > 0u && src[ip - 1u] == src[ref - 1u])
        {
            --ip;
            --ref;
        }

        // Extend match forwards up to matchLimit.
        std::size_t matchLen = kMinMatch;
        while (ip + matchLen < matchLimit && src[ref + matchLen] == src[ip + matchLen])
        {
            ++matchLen;
        }

        const std::size_t litLen = ip - anchor;
        const std::uint16_t offset = static_cast<std::uint16_t>(ip - ref);
        emitLiterals(anchor, litLen, false, matchLen);
        out.push_back(static_cast<std::uint8_t>(offset & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((offset >> 8u) & 0xFFu));
        if (matchLen - kMinMatch >= 15u)
        {
            appendExtendedLength((matchLen - kMinMatch) - 15u);
        }

        ip += matchLen;
        anchor = ip;

        if (ip <= mfLimit && ip >= 2u)
        {
            hashTable[hash4(ip - 2u)] = static_cast<std::uint32_t>(ip - 2u);
        }
    }

    // Final literal-only sequence.
    emitLiterals(anchor, srcSize - anchor, true, 0u);
    return out;
}

std::optional<std::vector<std::uint8_t>> DecompressLz4Block(
    std::span<const std::uint8_t> compressed,
    std::size_t expectedSize)
{
    std::vector<std::uint8_t> out;
    out.reserve(expectedSize);
    if (!DecompressLz4BlockAppend(compressed, out, expectedSize))
    {
        return std::nullopt;
    }
    if (expectedSize > 0u && out.size() != expectedSize)
    {
        return std::nullopt;
    }
    return out;
}

std::optional<std::vector<std::uint8_t>> DecompressLz4Frame(
    std::span<const std::uint8_t> compressed,
    std::size_t expectedSize,
    std::size_t maxOutputBytes)
{
    if (compressed.size() < 7u || expectedSize > maxOutputBytes)
    {
        return std::nullopt;
    }

    std::size_t pos = 0u;
    std::vector<std::uint8_t> out;
    if (expectedSize > 0u)
    {
        out.reserve(expectedSize);
    }

    while (pos < compressed.size())
    {
        if (pos + 4u > compressed.size())
        {
            return std::nullopt;
        }
        const std::uint32_t magic = ReadLe32(compressed.data() + pos);
        pos += 4u;

        // Skippable frame: 0x184D2A50..0x184D2A5F
        if ((magic & 0xFFFFFFF0u) == 0x184D2A50u)
        {
            if (pos + 4u > compressed.size())
            {
                return std::nullopt;
            }
            const std::uint32_t skipLen = ReadLe32(compressed.data() + pos);
            pos += 4u;
            if (pos + skipLen > compressed.size())
            {
                return std::nullopt;
            }
            pos += skipLen;
            continue;
        }

        // Standard LZ4 Frame magic: 0x184D2204
        if (magic != 0x184D2204u)
        {
            return std::nullopt;
        }

        if (pos + 3u > compressed.size())
        {
            return std::nullopt;
        }
        const std::uint8_t flg = compressed[pos++];
        const std::uint8_t bd = compressed[pos++];
        (void)bd;

        const std::uint8_t version = (flg >> 6u) & 0x03u;
        if (version != 1u)
        {
            return std::nullopt;
        }
        const bool blockChecksum = (flg & 0x10u) != 0u;
        const bool contentSize = (flg & 0x08u) != 0u;
        const bool contentChecksum = (flg & 0x04u) != 0u;
        const bool dictId = (flg & 0x01u) != 0u;

        if (contentSize)
        {
            if (pos + 8u > compressed.size())
            {
                return std::nullopt;
            }
            pos += 8u;
        }
        if (dictId)
        {
            if (pos + 4u > compressed.size())
            {
                return std::nullopt;
            }
            pos += 4u;
        }

        // Header checksum byte
        if (pos >= compressed.size())
        {
            return std::nullopt;
        }
        ++pos;

        // Data blocks
        while (true)
        {
            if (pos + 4u > compressed.size())
            {
                return std::nullopt;
            }
            const std::uint32_t blockHeader = ReadLe32(compressed.data() + pos);
            pos += 4u;
            if (blockHeader == 0u)
            {
                // EndMark
                break;
            }

            const bool uncompressed = (blockHeader & 0x80000000u) != 0u;
            const std::size_t blockSize = static_cast<std::size_t>(blockHeader & 0x7FFFFFFFu);
            if (pos + blockSize > compressed.size())
            {
                return std::nullopt;
            }

            if (uncompressed)
            {
                if (out.size() + blockSize > maxOutputBytes)
                {
                    return std::nullopt;
                }
                const std::size_t base = out.size();
                out.resize(base + blockSize);
                if (blockSize > 0u)
                {
                    std::memcpy(out.data() + base, compressed.data() + pos, blockSize);
                }
            }
            else
            {
                if (!DecompressLz4BlockAppend(compressed.subspan(pos, blockSize), out, maxOutputBytes))
                {
                    return std::nullopt;
                }
            }

            pos += blockSize;
            if (blockChecksum)
            {
                if (pos + 4u > compressed.size())
                {
                    return std::nullopt;
                }
                pos += 4u;
            }
        }

        if (contentChecksum)
        {
            if (pos + 4u > compressed.size())
            {
                return std::nullopt;
            }
            pos += 4u;
        }

        // Skyrim BSAs pack one LZ4 frame per file entry; stop once frame ends.
        break;
    }

    if (expectedSize > 0u && out.size() != expectedSize)
    {
        return std::nullopt;
    }
    return out;
}

} // namespace streamlod
