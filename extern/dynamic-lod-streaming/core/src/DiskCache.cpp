#include "streamlod/DiskCache.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <system_error>

#include "streamlod/PathUtf8.h"

namespace streamlod
{
namespace
{
constexpr std::array<std::uint32_t, 64> kSha256K = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

struct CacheFileHeader
{
    std::uint32_t magic = DiskCache::kMagic;
    std::uint32_t formatVersion = 0u;
    std::uint32_t payloadCrc32 = 0u;
    std::uint32_t reserved = 0u;
    std::uint64_t payloadSize = 0u;
};
static_assert(sizeof(CacheFileHeader) == 24);

[[nodiscard]] int HexNibble(char c) noexcept
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::atomic<std::uint64_t> g_tmpCounter{ 0u };
} // namespace

std::string ContentHash::ToHex() const
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(bytes.size() * 2u, '0');
    for (std::size_t i = 0; i < bytes.size(); ++i)
    {
        out[i * 2u + 0u] = kHex[(bytes[i] >> 4u) & 0x0Fu];
        out[i * 2u + 1u] = kHex[bytes[i] & 0x0Fu];
    }
    return out;
}

std::optional<ContentHash> ContentHash::FromHex(std::string_view hex) noexcept
{
    if (hex.size() != 32u)
    {
        return std::nullopt;
    }
    ContentHash out{};
    for (std::size_t i = 0; i < 16u; ++i)
    {
        const int hi = HexNibble(hex[i * 2u + 0u]);
        const int lo = HexNibble(hex[i * 2u + 1u]);
        if (hi < 0 || lo < 0)
        {
            return std::nullopt;
        }
        out.bytes[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return out;
}

ContentHasher::ContentHasher() noexcept
    : state_{
          0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
          0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
      }
{
}

void ContentHasher::ProcessBlock(const std::uint8_t block[64]) noexcept
{
    std::uint32_t w[64]{};
    for (std::size_t i = 0; i < 16u; ++i)
    {
        w[i] = (static_cast<std::uint32_t>(block[i * 4u + 0u]) << 24u) |
               (static_cast<std::uint32_t>(block[i * 4u + 1u]) << 16u) |
               (static_cast<std::uint32_t>(block[i * 4u + 2u]) << 8u) |
               static_cast<std::uint32_t>(block[i * 4u + 3u]);
    }
    for (std::size_t i = 16u; i < 64u; ++i)
    {
        const std::uint32_t s0 = std::rotr(w[i - 15u], 7) ^ std::rotr(w[i - 15u], 18) ^ (w[i - 15u] >> 3u);
        const std::uint32_t s1 = std::rotr(w[i - 2u], 17) ^ std::rotr(w[i - 2u], 19) ^ (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    std::uint32_t a = state_[0];
    std::uint32_t b = state_[1];
    std::uint32_t c = state_[2];
    std::uint32_t d = state_[3];
    std::uint32_t e = state_[4];
    std::uint32_t f = state_[5];
    std::uint32_t g = state_[6];
    std::uint32_t h = state_[7];

    for (std::size_t i = 0; i < 64u; ++i)
    {
        const std::uint32_t S1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
        const std::uint32_t ch = (e & f) ^ ((~e) & g);
        const std::uint32_t temp1 = h + S1 + ch + kSha256K[i] + w[i];
        const std::uint32_t S0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
}

void ContentHasher::Update(std::span<const std::uint8_t> data) noexcept
{
    totalBytes_ += data.size();
    std::size_t offset = 0u;

    if (bufferLen_ > 0u)
    {
        const std::size_t take = std::min(64u - bufferLen_, data.size());
        std::memcpy(buffer_.data() + bufferLen_, data.data(), take);
        bufferLen_ += take;
        offset += take;
        if (bufferLen_ == 64u)
        {
            ProcessBlock(buffer_.data());
            bufferLen_ = 0u;
        }
    }

    while (offset + 64u <= data.size())
    {
        ProcessBlock(data.data() + offset);
        offset += 64u;
    }

    if (offset < data.size())
    {
        const std::size_t rem = data.size() - offset;
        std::memcpy(buffer_.data(), data.data() + offset, rem);
        bufferLen_ = rem;
    }
}

void ContentHasher::Update(std::string_view text) noexcept
{
    Update({ reinterpret_cast<const std::uint8_t*>(text.data()), text.size() });
}

void ContentHasher::UpdateU32(std::uint32_t v) noexcept
{
    const std::uint8_t le[4] = {
        static_cast<std::uint8_t>(v & 0xFFu),
        static_cast<std::uint8_t>((v >> 8u) & 0xFFu),
        static_cast<std::uint8_t>((v >> 16u) & 0xFFu),
        static_cast<std::uint8_t>((v >> 24u) & 0xFFu)
    };
    Update(le);
}

void ContentHasher::UpdateU64(std::uint64_t v) noexcept
{
    std::uint8_t le[8]{};
    for (std::size_t i = 0; i < 8u; ++i)
    {
        le[i] = static_cast<std::uint8_t>((v >> (i * 8u)) & 0xFFu);
    }
    Update(le);
}

std::array<std::uint8_t, 32> ContentHasher::FinalizeSha256() const noexcept
{
    ContentHasher copy = *this;
    const std::uint64_t totalBits = copy.totalBytes_ * 8ull;

    const std::uint8_t one = 0x80u;
    copy.Update({ &one, 1u });

    std::uint8_t zeros[64]{};
    if (copy.bufferLen_ > 56u)
    {
        copy.Update({ zeros, 64u - copy.bufferLen_ });
    }
    if (copy.bufferLen_ < 56u)
    {
        copy.Update({ zeros, 56u - copy.bufferLen_ });
    }

    std::uint8_t lenBe[8]{};
    for (std::size_t i = 0; i < 8u; ++i)
    {
        lenBe[i] = static_cast<std::uint8_t>((totalBits >> ((7u - i) * 8u)) & 0xFFu);
    }
    copy.Update(lenBe);

    std::array<std::uint8_t, 32> digest{};
    for (std::size_t i = 0; i < 8u; ++i)
    {
        digest[i * 4u + 0u] = static_cast<std::uint8_t>((copy.state_[i] >> 24u) & 0xFFu);
        digest[i * 4u + 1u] = static_cast<std::uint8_t>((copy.state_[i] >> 16u) & 0xFFu);
        digest[i * 4u + 2u] = static_cast<std::uint8_t>((copy.state_[i] >> 8u) & 0xFFu);
        digest[i * 4u + 3u] = static_cast<std::uint8_t>(copy.state_[i] & 0xFFu);
    }
    return digest;
}

ContentHash ContentHasher::Finalize() const noexcept
{
    const auto full = FinalizeSha256();
    ContentHash out{};
    std::memcpy(out.bytes.data(), full.data(), out.bytes.size());
    return out;
}

std::array<std::uint8_t, 32> Sha256(std::span<const std::uint8_t> data) noexcept
{
    ContentHasher hasher;
    hasher.Update(data);
    return hasher.FinalizeSha256();
}

ContentHash HashContent(std::span<const std::uint8_t> data) noexcept
{
    ContentHasher hasher;
    hasher.Update(data);
    return hasher.Finalize();
}

ContentHash HashContent(std::string_view text) noexcept
{
    ContentHasher hasher;
    hasher.Update(text);
    return hasher.Finalize();
}

std::uint32_t Crc32(std::span<const std::uint8_t> data) noexcept
{
    static constexpr auto kTable = []() constexpr {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256u; ++i)
        {
            std::uint32_t c = i;
            for (int bit = 0; bit < 8; ++bit)
            {
                c = (c & 1u) != 0u ? (0xEDB88320u ^ (c >> 1u)) : (c >> 1u);
            }
            t[i] = c;
        }
        return t;
    }();

    std::uint32_t crc = 0xFFFFFFFFu;
    for (const std::uint8_t b : data)
    {
        crc = kTable[(crc ^ b) & 0xFFu] ^ (crc >> 8u);
    }
    return ~crc;
}

DiskCache::DiskCache(std::filesystem::path rootDir, std::uint32_t formatVersion)
    : rootDir_(std::move(rootDir))
    , formatVersion_(formatVersion)
{
}

std::filesystem::path DiskCache::EntryPath(
    std::string_view category,
    const ContentHash& key,
    std::string_view extension) const
{
    const std::string hex = key.ToHex();
    const std::string shard = hex.substr(0, 2);
    std::string filename = hex;
    if (!extension.empty())
    {
        filename.push_back('.');
        filename.append(extension);
    }
    return rootDir_ / PathFromBytes(category) / PathFromBytes(shard) / PathFromBytes(filename);
}

bool DiskCache::Contains(
    std::string_view category,
    const ContentHash& key,
    std::string_view extension) const
{
    std::error_code ec;
    return std::filesystem::is_regular_file(EntryPath(category, key, extension), ec);
}

bool DiskCache::Put(
    std::string_view category,
    const ContentHash& key,
    std::span<const std::uint8_t> payload,
    std::string_view extension) const
{
    const std::filesystem::path targetPath = EntryPath(category, key, extension);
    std::error_code ec;
    std::filesystem::create_directories(targetPath.parent_path(), ec);
    if (ec)
    {
        return false;
    }

    const std::uint64_t nonce = g_tmpCounter.fetch_add(1u, std::memory_order_relaxed);
    const std::filesystem::path tempPath =
        AppendPathSuffix(targetPath, "." + std::to_string(nonce) + ".tmp");

    CacheFileHeader header{};
    header.magic = kMagic;
    header.formatVersion = formatVersion_;
    header.payloadCrc32 = Crc32(payload);
    header.reserved = 0u;
    header.payloadSize = static_cast<std::uint64_t>(payload.size());

    {
        std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            return false;
        }
        out.write(reinterpret_cast<const char*>(&header), sizeof(header));
        if (!payload.empty())
        {
            out.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
        }
        out.flush();
        if (!out.good())
        {
            out.close();
            std::filesystem::remove(tempPath, ec);
            return false;
        }
    }

    std::filesystem::rename(tempPath, targetPath, ec);
    if (ec)
    {
        std::filesystem::remove(tempPath, ec);
        return false;
    }
    return true;
}

std::optional<std::vector<std::uint8_t>> DiskCache::Get(
    std::string_view category,
    const ContentHash& key,
    std::string_view extension) const
{
    const std::filesystem::path path = EntryPath(category, key, extension);
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return std::nullopt;
    }

    CacheFileHeader header{};
    in.read(reinterpret_cast<char*>(&header), sizeof(header));
    if (!in.good() || header.magic != kMagic || header.formatVersion != formatVersion_)
    {
        return std::nullopt;
    }

    // Guard against corrupt/absurd header lengths (> 1 GiB single cache entry).
    constexpr std::uint64_t kMaxEntryBytes = 1024ull * 1024ull * 1024ull;
    if (header.payloadSize > kMaxEntryBytes)
    {
        return std::nullopt;
    }

    std::vector<std::uint8_t> payload(static_cast<std::size_t>(header.payloadSize));
    if (!payload.empty())
    {
        in.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
        if (!in.good())
        {
            return std::nullopt;
        }
    }

    if (Crc32(payload) != header.payloadCrc32)
    {
        return std::nullopt;
    }

    // Close the file handle before lazily refreshing last_write_time (Windows requires closed
    // handles for reliable timestamp updates). Throttled to 6 hours so warm cache hits stay
    // metadata-free while active load-order entries remain protected from LRU pruning.
    in.close();
    {
        std::error_code tsEc;
        const auto mtime = std::filesystem::last_write_time(path, tsEc);
        if (!tsEc)
        {
            const auto now = std::filesystem::file_time_type::clock::now();
            if (now > mtime && (now - mtime) > std::chrono::hours(6))
            {
                std::filesystem::last_write_time(path, now, tsEc);
            }
        }
    }

    return payload;
}

bool DiskCache::Remove(
    std::string_view category,
    const ContentHash& key,
    std::string_view extension) const
{
    std::error_code ec;
    return std::filesystem::remove(EntryPath(category, key, extension), ec);
}

DiskCacheStats DiskCache::ComputeStats(std::string_view category) const
{
    DiskCacheStats stats{};
    const std::filesystem::path base = category.empty() ? rootDir_ : (rootDir_ / PathFromBytes(category));
    std::error_code ec;
    if (!std::filesystem::exists(base, ec))
    {
        return stats;
    }
    std::filesystem::recursive_directory_iterator it(
        base, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec))
    {
        std::error_code entryEc;
        if (it->is_regular_file(entryEc) && !entryEc && it->path().extension() != ".tmp")
        {
            ++stats.entryCount;
            const auto sz = it->file_size(entryEc);
            if (!entryEc)
            {
                stats.totalBytes += sz;
            }
        }
    }
    return stats;
}

namespace
{
[[nodiscard]] bool IsSafeCategoryName(std::string_view category) noexcept
{
    if (category.empty())
    {
        return true;
    }
    if (category == "." || category == "..")
    {
        return false;
    }
    for (char c : category)
    {
        if (c == '/' || c == '\\' || c == ':' || c == '\0')
        {
            return false;
        }
    }
    return true;
}
} // namespace

std::uint64_t DiskCache::ClearCategory(std::string_view category) const
{
    if (!IsSafeCategoryName(category))
    {
        return 0u;
    }

    const std::filesystem::path base = category.empty() ? rootDir_ : (rootDir_ / PathFromBytes(category));
    std::error_code ec;
    if (!std::filesystem::exists(base, ec) || !std::filesystem::is_directory(base, ec))
    {
        return 0u;
    }

    std::vector<std::filesystem::path> files;
    std::vector<std::filesystem::path> dirs;
    std::filesystem::recursive_directory_iterator it(
        base, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec))
    {
        std::error_code entryEc;
        if (it->is_regular_file(entryEc) && !entryEc)
        {
            files.push_back(it->path());
        }
        else if (it->is_directory(entryEc) && !entryEc)
        {
            dirs.push_back(it->path());
        }
    }

    std::uint64_t removedCount = 0u;
    for (const auto& f : files)
    {
        std::error_code rmEc;
        if (std::filesystem::remove(f, rmEc) && !rmEc)
        {
            ++removedCount;
        }
    }

    // Remove now-empty shard subdirectories deepest-first (leave rootDir_ itself intact).
    for (auto rit = dirs.rbegin(); rit != dirs.rend(); ++rit)
    {
        std::error_code rmEc;
        if (std::filesystem::is_empty(*rit, rmEc) && !rmEc)
        {
            std::filesystem::remove(*rit, rmEc);
        }
    }
    if (!category.empty())
    {
        std::error_code rmEc;
        if (std::filesystem::is_empty(base, rmEc) && !rmEc)
        {
            std::filesystem::remove(base, rmEc);
        }
    }

    return removedCount;
}

std::uint64_t DiskCache::ClearOtherCategories(std::span<const std::string_view> keepCategories) const
{
    std::error_code ec;
    if (!std::filesystem::exists(rootDir_, ec) || !std::filesystem::is_directory(rootDir_, ec))
    {
        return 0u;
    }

    std::uint64_t removedCount = 0u;
    std::vector<std::filesystem::path> rootEntries;
    std::filesystem::directory_iterator it(
        rootDir_, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::directory_iterator end;
    for (; !ec && it != end; it.increment(ec))
    {
        rootEntries.push_back(it->path());
    }

    for (const auto& entry : rootEntries)
    {
        const std::string name = PathToUtf8(entry.filename());
        bool keep = false;
        for (const std::string_view k : keepCategories)
        {
            if (name == k)
            {
                keep = true;
                break;
            }
        }
        if (keep)
        {
            continue;
        }

        std::error_code entryEc;
        if (std::filesystem::is_directory(entry, entryEc) && !entryEc)
        {
            removedCount += ClearCategory(name);
        }
        else if (std::filesystem::is_regular_file(entry, entryEc) && !entryEc)
        {
            std::error_code rmEc;
            if (std::filesystem::remove(entry, rmEc) && !rmEc)
            {
                ++removedCount;
            }
        }
    }

    return removedCount;
}

DiskCachePruneResult DiskCache::PruneToMaxBytes(
    std::uint64_t maxTotalBytes,
    std::uint64_t targetTotalBytes) const
{
    DiskCachePruneResult result{};
    if (maxTotalBytes == 0u)
    {
        return result;
    }

    std::error_code ec;
    if (!std::filesystem::exists(rootDir_, ec) || !std::filesystem::is_directory(rootDir_, ec))
    {
        return result;
    }

    struct EntryInfo
    {
        std::filesystem::path path;
        std::uint64_t size = 0u;
        std::filesystem::file_time_type mtime{};
    };

    std::vector<EntryInfo> entries;
    std::vector<std::filesystem::path> dirs;
    std::uint64_t totalBytes = 0u;

    std::filesystem::recursive_directory_iterator it(
        rootDir_, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec))
    {
        std::error_code entryEc;
        if (it->is_directory(entryEc) && !entryEc)
        {
            dirs.push_back(it->path());
            continue;
        }
        if (!it->is_regular_file(entryEc) || entryEc)
        {
            continue;
        }
        const auto& p = it->path();
        if (p.extension() == ".tmp")
        {
            continue; // Never delete in-flight atomic Put temp files.
        }
        const std::uint64_t sz = it->file_size(entryEc);
        if (entryEc)
        {
            continue;
        }
        const auto mt = it->last_write_time(entryEc);
        if (entryEc)
        {
            continue;
        }
        totalBytes += sz;
        entries.push_back(EntryInfo{ p, sz, mt });
    }

    result.remainingBytes = totalBytes;
    if (totalBytes <= maxTotalBytes)
    {
        return result;
    }

    const std::uint64_t target = (targetTotalBytes > 0u && targetTotalBytes <= maxTotalBytes)
        ? targetTotalBytes
        : ((maxTotalBytes * 85u) / 100u);

    std::sort(entries.begin(), entries.end(), [](const EntryInfo& a, const EntryInfo& b) {
        if (a.mtime != b.mtime)
        {
            return a.mtime < b.mtime;
        }
        return a.path < b.path;
    });

    for (const EntryInfo& e : entries)
    {
        if (result.remainingBytes <= target)
        {
            break;
        }
        std::error_code rmEc;
        if (std::filesystem::remove(e.path, rmEc) && !rmEc)
        {
            ++result.filesRemoved;
            result.bytesFreed += e.size;
            result.remainingBytes = (result.remainingBytes >= e.size) ? (result.remainingBytes - e.size) : 0u;
        }
    }

    if (result.filesRemoved > 0u)
    {
        for (auto rit = dirs.rbegin(); rit != dirs.rend(); ++rit)
        {
            std::error_code rmEc;
            if (std::filesystem::is_empty(*rit, rmEc) && !rmEc)
            {
                std::filesystem::remove(*rit, rmEc);
            }
        }
    }

    return result;
}

StreamLodCacheInventory ComputeStreamLodCacheInventory(const std::filesystem::path& cacheRoot)
{
    StreamLodCacheInventory inv{};
    if (cacheRoot.empty())
    {
        return inv;
    }

    std::error_code ec;
    const std::filesystem::path indexPath = cacheRoot / "world_index.bin";
    if (std::filesystem::is_regular_file(indexPath, ec) && !ec)
    {
        inv.worldIndex.entryCount = 1u;
        const auto sz = std::filesystem::file_size(indexPath, ec);
        if (!ec)
        {
            inv.worldIndex.totalBytes = sz;
        }
    }

    const std::filesystem::path ddcRoot = cacheRoot / "DDC";
    const DiskCache ddc(ddcRoot, 0u);
    inv.treeImpostors = ddc.ComputeStats("trees");
    inv.trees3d = ddc.ComputeStats("trees3d");
    inv.terrain = ddc.ComputeStats("terrain");
    inv.statics = ddc.ComputeStats("statics");

    const DiskCacheStats ddcTotal = ddc.ComputeStats();
    const std::uint64_t knownEntries =
        inv.treeImpostors.entryCount + inv.trees3d.entryCount + inv.terrain.entryCount + inv.statics.entryCount;
    const std::uint64_t knownBytes =
        inv.treeImpostors.totalBytes + inv.trees3d.totalBytes + inv.terrain.totalBytes + inv.statics.totalBytes;
    if (ddcTotal.entryCount > knownEntries)
    {
        inv.other.entryCount = ddcTotal.entryCount - knownEntries;
    }
    if (ddcTotal.totalBytes > knownBytes)
    {
        inv.other.totalBytes = ddcTotal.totalBytes - knownBytes;
    }

    inv.total.entryCount = inv.worldIndex.entryCount + ddcTotal.entryCount;
    inv.total.totalBytes = inv.worldIndex.totalBytes + ddcTotal.totalBytes;
    return inv;
}

DiskCachePruneResult PruneStreamLodDdcToMaxBytes(
    const std::filesystem::path& cacheRoot,
    std::uint64_t maxDdcBytes)
{
    if (cacheRoot.empty() || maxDdcBytes == 0u)
    {
        return {};
    }
    const DiskCache ddc(cacheRoot / "DDC", 1u);
    return ddc.PruneToMaxBytes(maxDdcBytes);
}

std::string FormatByteSize(std::uint64_t bytes)
{
    char buf[32]{};
    constexpr double kKiB = 1024.0;
    constexpr double kMiB = 1024.0 * 1024.0;
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    if (bytes < 1024u)
    {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
    else if (bytes < 1024ull * 1024ull)
    {
        std::snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(bytes) / kKiB);
    }
    else if (bytes < 1024ull * 1024ull * 1024ull)
    {
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / kMiB);
    }
    else
    {
        std::snprintf(buf, sizeof(buf), "%.2f GB", static_cast<double>(bytes) / kGiB);
    }
    return std::string(buf);
}

} // namespace streamlod
