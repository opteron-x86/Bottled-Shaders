#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace streamlod
{
// Normalizes a Skyrim Data-relative VFS path:
// - Converts '/' to '\'
// - Lowercases ASCII characters
// - Strips leading '\' or "data\" prefix
// - Collapses duplicate separators
[[nodiscard]] std::string NormalizeVfsPath(std::string_view rawPath);

// Computes Skyrim/Oblivion BSA hash (64-bit) for directory or filename lookup.
[[nodiscard]] std::uint64_t ComputeBsaHash(std::string_view stem, std::string_view extension) noexcept;

// Thread-safe BSA (v104 LE zlib / v105 SSE LZ4 frame) archive reader.
class BsaArchive
{
public:
    BsaArchive() = default;
    BsaArchive(BsaArchive&&) noexcept = default;
    BsaArchive& operator=(BsaArchive&&) noexcept = default;
    BsaArchive(const BsaArchive&) = delete;
    BsaArchive& operator=(const BsaArchive&) = delete;

    [[nodiscard]] bool Open(const std::filesystem::path& archivePath);
    [[nodiscard]] bool IsOpen() const noexcept { return isOpen_; }
    [[nodiscard]] const std::filesystem::path& Path() const noexcept { return archivePath_; }
    [[nodiscard]] std::uint32_t Version() const noexcept { return version_; }
    [[nodiscard]] std::uint32_t FileCount() const noexcept { return static_cast<std::uint32_t>(entries_.size()); }

    [[nodiscard]] bool Contains(std::string_view normalizedVfsPath) const;
    [[nodiscard]] std::optional<std::vector<std::uint8_t>> ReadFile(std::string_view normalizedVfsPath) const;

    // Appends all normalized VFS paths in this archive matching `normalizedPrefix` and optional `extension`.
    void EnumeratePaths(
        std::string_view normalizedPrefix,
        std::string_view lowercaseExtension,
        std::vector<std::string>& outPaths) const;

private:
    struct Entry
    {
        std::uint64_t dataOffset = 0u;
        std::uint32_t rawSize = 0u;
        bool compressed = false;
    };

    struct HashKey
    {
        std::uint64_t folderHash = 0u;
        std::uint64_t fileHash = 0u;
        [[nodiscard]] constexpr bool operator==(const HashKey&) const noexcept = default;
    };

    struct HashKeyHasher
    {
        [[nodiscard]] std::size_t operator()(const HashKey& k) const noexcept
        {
            std::uint64_t h = k.folderHash ^ (k.fileHash * 0x9E3779B97F4A7C15ull);
            h ^= h >> 33u;
            h *= 0xff51afd7ed558ccdull;
            h ^= h >> 33u;
            return static_cast<std::size_t>(h);
        }
    };

    [[nodiscard]] std::optional<std::vector<std::uint8_t>> ReadEntry(const Entry& entry) const;
    [[nodiscard]] const Entry* FindEntry(std::string_view normalizedVfsPath) const;

    std::filesystem::path archivePath_;
    std::uint32_t version_ = 0u;
    std::uint32_t archiveFlags_ = 0u;
    bool isOpen_ = false;
    bool embedFileNames_ = false;

    std::vector<Entry> entries_;
    std::vector<std::string> entryPaths_;
    std::unordered_map<std::string, std::uint32_t> pathToIndex_;
    std::unordered_map<HashKey, std::uint32_t, HashKeyHasher> hashToIndex_;
    mutable std::unique_ptr<std::mutex> ioMutex_;
};

// Layered Skyrim Virtual File System (loose Data/ + MO2 mod roots + ordered BSA archives).
// Loose files win over BSAs; later mounts win over earlier mounts.
class VirtualFileSystem
{
public:
    void AddLooseRoot(std::filesystem::path dataRoot);
    bool MountBsa(const std::filesystem::path& archivePath);

    // Mounts `dataDir` as a loose root plus all base & plugin-associated `.bsa` archives
    // discovered in `dataDir` in standard Skyrim load order.
    std::uint32_t AutoMountDataDirectory(
        const std::filesystem::path& dataDir,
        std::span<const std::string> activePluginNames = {});

    [[nodiscard]] bool Exists(std::string_view vfsPath) const;
    [[nodiscard]] std::optional<std::vector<std::uint8_t>> ReadFile(std::string_view vfsPath) const;

    // Enumerates unique normalized VFS paths across all mounted loose roots and BSAs.
    [[nodiscard]] std::vector<std::string> EnumerateFiles(
        std::string_view vfsPrefix,
        std::string_view extension = {}) const;

    // Fast non-recursive enumeration of top-level files directly under `Data/` (loose roots +
    // root BSA entries) matching an optional case-insensitive suffix (e.g. "_swap.ini").
    // Avoids walking hundreds of thousands of nested asset files under MO2 USVFS.
    [[nodiscard]] std::vector<std::string> EnumerateRootFiles(
        std::string_view suffix = {}) const;

    [[nodiscard]] std::size_t MountedBsaCount() const noexcept { return archives_.size(); }

private:
    std::vector<std::filesystem::path> looseRoots_;
    std::vector<BsaArchive> archives_;
};

} // namespace streamlod
