#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace streamlod
{
// 128-bit content digest (truncated SHA-256) used to key StreamLOD/DDC/ entries.
struct ContentHash
{
    std::array<std::uint8_t, 16> bytes{};

    [[nodiscard]] constexpr bool operator==(const ContentHash&) const noexcept = default;
    [[nodiscard]] constexpr auto operator<=>(const ContentHash&) const noexcept = default;

    [[nodiscard]] std::string ToHex() const;
    [[nodiscard]] static std::optional<ContentHash> FromHex(std::string_view hex) noexcept;
};

// Computes SHA-256 over arbitrary bytes and returns the full 32-byte digest or 128-bit ContentHash.
[[nodiscard]] std::array<std::uint8_t, 32> Sha256(std::span<const std::uint8_t> data) noexcept;
[[nodiscard]] ContentHash HashContent(std::span<const std::uint8_t> data) noexcept;
[[nodiscard]] ContentHash HashContent(std::string_view text) noexcept;

// Incremental builder for hashing multi-part asset keys (mesh bytes + material JSON + shader version).
class ContentHasher
{
public:
    ContentHasher() noexcept;

    void Update(std::span<const std::uint8_t> data) noexcept;
    void Update(std::string_view text) noexcept;
    void UpdateU32(std::uint32_t v) noexcept;
    void UpdateU64(std::uint64_t v) noexcept;

    [[nodiscard]] std::array<std::uint8_t, 32> FinalizeSha256() const noexcept;
    [[nodiscard]] ContentHash Finalize() const noexcept;

private:
    void ProcessBlock(const std::uint8_t block[64]) noexcept;

    std::array<std::uint32_t, 8> state_{};
    std::array<std::uint8_t, 64> buffer_{};
    std::uint64_t totalBytes_ = 0u;
    std::size_t bufferLen_ = 0u;
};

// Standard IEEE 802.3 CRC32 for cache integrity verification.
[[nodiscard]] std::uint32_t Crc32(std::span<const std::uint8_t> data) noexcept;

struct DiskCacheStats
{
    std::uint64_t entryCount = 0u;
    std::uint64_t totalBytes = 0u;
};

struct DiskCachePruneResult
{
    std::uint64_t filesRemoved = 0u;
    std::uint64_t bytesFreed = 0u;
    std::uint64_t remainingBytes = 0u;
};

// Content-addressed, versioned, crash-safe disk cache mirroring Community Shaders' DDC pattern.
// Layout: <root>/<namespace>/<hh>/<32-hex-hash>.<ext>
// Each file carries a small header with magic, formatVersion, payloadSize, and payload CRC32,
// written atomically via temp file + rename so crashes never corrupt cached assets.
class DiskCache
{
public:
    static constexpr std::uint32_t kMagic = 0x43444C53u; // 'SLDC'

    DiskCache(std::filesystem::path rootDir, std::uint32_t formatVersion);

    [[nodiscard]] const std::filesystem::path& RootDir() const noexcept { return rootDir_; }
    [[nodiscard]] std::uint32_t FormatVersion() const noexcept { return formatVersion_; }

    [[nodiscard]] std::filesystem::path EntryPath(
        std::string_view category,
        const ContentHash& key,
        std::string_view extension = "bin") const;

    [[nodiscard]] bool Contains(
        std::string_view category,
        const ContentHash& key,
        std::string_view extension = "bin") const;

    // Atomically writes `payload` under `<root>/<category>/<hh>/<key>.<extension>`.
    bool Put(
        std::string_view category,
        const ContentHash& key,
        std::span<const std::uint8_t> payload,
        std::string_view extension = "bin") const;

    // Reads and validates magic, formatVersion, size, and CRC32. Returns nullopt on miss/corruption.
    [[nodiscard]] std::optional<std::vector<std::uint8_t>> Get(
        std::string_view category,
        const ContentHash& key,
        std::string_view extension = "bin") const;

    bool Remove(
        std::string_view category,
        const ContentHash& key,
        std::string_view extension = "bin") const;

    [[nodiscard]] DiskCacheStats ComputeStats(std::string_view category = {}) const;

    // Removes all cached files under `<root>/<category>` (or the entire DDC root when empty)
    // and prunes now-empty shard subdirectories. Rejects path-traversal category names.
    // Returns the number of regular files deleted.
    std::uint64_t ClearCategory(std::string_view category = {}) const;

    // Removes all cached files/subdirectories directly under `<root>` whose top-level name
    // is NOT listed in `keepCategories` (e.g., stray or legacy DDC buckets shown as "Other").
    // Returns the number of regular files deleted.
    std::uint64_t ClearOtherCategories(std::span<const std::string_view> keepCategories) const;

    // Enforces an LRU disk size cap across all non-.tmp files under `<root>`.
    // When total bytes exceed `maxTotalBytes` (0 = unlimited), deletes least-recently-used
    // files (by last_write_time, refreshed lazily on cache hits) until remaining size is
    // <= `targetTotalBytes` (defaults to 85% of `maxTotalBytes` for hysteresis), and removes
    // any empty shard directories left behind.
    [[nodiscard]] DiskCachePruneResult PruneToMaxBytes(
        std::uint64_t maxTotalBytes,
        std::uint64_t targetTotalBytes = 0u) const;

private:
    std::filesystem::path rootDir_;
    std::uint32_t formatVersion_ = 1u;
};

// Complete disk-footprint breakdown for Stream LOD's persistent cache directory (`world_index.bin` + `DDC/*`).
struct StreamLodCacheInventory
{
    DiskCacheStats worldIndex{};
    DiskCacheStats treeImpostors{};
    DiskCacheStats trees3d{};
    DiskCacheStats terrain{};
    DiskCacheStats statics{};
    DiskCacheStats other{};
    DiskCacheStats total{};
};

// Scans `cacheRoot` (`world_index.bin` + `DDC/{trees,trees3d,terrain,statics}`) without throwing.
[[nodiscard]] StreamLodCacheInventory ComputeStreamLodCacheInventory(const std::filesystem::path& cacheRoot);

// Prunes `<cacheRoot>/DDC` down to `maxDdcBytes` using LRU eviction while keeping `world_index.bin`.
[[nodiscard]] DiskCachePruneResult PruneStreamLodDdcToMaxBytes(
    const std::filesystem::path& cacheRoot,
    std::uint64_t maxDdcBytes);

// Formats a byte size into a concise human-readable string (e.g., "0 B", "412 KB", "84.2 MB", "1.35 GB").
[[nodiscard]] std::string FormatByteSize(std::uint64_t bytes);

} // namespace streamlod
