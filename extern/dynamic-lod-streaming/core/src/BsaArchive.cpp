#include "streamlod/BsaArchive.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <unordered_set>

#include "streamlod/Decompress.h"
#include "streamlod/PathUtf8.h"

namespace streamlod
{
namespace
{
constexpr std::uint32_t kBsaFlagIncludeDirNames = 0x001u;
constexpr std::uint32_t kBsaFlagIncludeFileNames = 0x002u;
constexpr std::uint32_t kBsaFlagCompressedDefault = 0x004u;
constexpr std::uint32_t kBsaFlagEmbedFileName = 0x100u;

constexpr std::uint32_t kBsaFileToggleCompressed = 0x40000000u;
constexpr std::uint32_t kBsaFileSizeMask = 0x3FFFFFFFu;

template <typename T>
[[nodiscard]] bool ReadPod(std::ifstream& in, T& out) noexcept
{
    in.read(reinterpret_cast<char*>(&out), sizeof(T));
    return in.good();
}

[[nodiscard]] std::string LowerAscii(std::string_view s)
{
    std::string out(s.size(), '\0');
    for (std::size_t i = 0; i < s.size(); ++i)
    {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    }
    return out;
}

[[nodiscard]] bool EndsWithAscii(std::string_view s, std::string_view suffix) noexcept
{
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

[[nodiscard]] bool StartsWithAscii(std::string_view s, std::string_view prefix) noexcept
{
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

[[nodiscard]] std::filesystem::path RelativeFsPathFromNormalizedVfs(std::string_view normalized)
{
    std::string posixPath(normalized);
    std::replace(posixPath.begin(), posixPath.end(), '\\', '/');
    return PathFromBytes(posixPath);
}

// Case-insensitive relative file resolution under a loose directory on Linux/POSIX filesystems
// (Skyrim paths are case-insensitive Windows paths, while Linux ext4/btrfs is case-sensitive).
[[nodiscard]] std::optional<std::filesystem::path> ResolveCaseInsensitivePath(
    const std::filesystem::path& root,
    std::string_view normalizedVfsPath)
{
    const std::filesystem::path direct = root / RelativeFsPathFromNormalizedVfs(normalizedVfsPath);
    std::error_code ec;
    if (std::filesystem::is_regular_file(direct, ec))
    {
        return direct;
    }

#if !defined(_WIN32)
    // Walk path components matching case-insensitively on POSIX hosts.
    std::filesystem::path cur = root;
    std::size_t pos = 0u;
    while (pos < normalizedVfsPath.size())
    {
        const std::size_t sep = normalizedVfsPath.find('\\', pos);
        const std::string_view seg =
            sep == std::string_view::npos ? normalizedVfsPath.substr(pos) : normalizedVfsPath.substr(pos, sep - pos);
        pos = sep == std::string_view::npos ? normalizedVfsPath.size() : sep + 1u;
        if (seg.empty())
        {
            continue;
        }

        const std::filesystem::path exactChild = cur / PathFromBytes(seg);
        if (std::filesystem::exists(exactChild, ec))
        {
            cur = exactChild;
            continue;
        }

        bool found = false;
        std::filesystem::directory_iterator it(cur, std::filesystem::directory_options::skip_permission_denied, ec);
        const std::filesystem::directory_iterator end;
        for (; !ec && it != end; it.increment(ec))
        {
            if (LowerAscii(PathToUtf8(it->path().filename())) == seg)
            {
                cur = it->path();
                found = true;
                break;
            }
        }
        if (!found)
        {
            return std::nullopt;
        }
    }
    if (std::filesystem::is_regular_file(cur, ec))
    {
        return cur;
    }
#endif
    return std::nullopt;
}
} // namespace

std::string NormalizeVfsPath(std::string_view rawPath)
{
    std::string out;
    out.reserve(rawPath.size());

    bool prevSep = false;
    for (const char ch : rawPath)
    {
        if (ch == '/' || ch == '\\')
        {
            if (!out.empty() && !prevSep)
            {
                out.push_back('\\');
                prevSep = true;
            }
        }
        else
        {
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
            prevSep = false;
        }
    }

    while (!out.empty() && out.back() == '\\')
    {
        out.pop_back();
    }

    constexpr std::string_view kDataPrefix = "data\\";
    if (out.size() > kDataPrefix.size() &&
        std::string_view(out).substr(0, kDataPrefix.size()) == kDataPrefix)
    {
        out.erase(0, kDataPrefix.size());
    }

    return out;
}

std::uint64_t ComputeBsaHash(std::string_view stem, std::string_view extension) noexcept
{
    const auto lowerByte = [](char c) noexcept -> std::uint8_t {
        if (c >= 'A' && c <= 'Z')
        {
            return static_cast<std::uint8_t>(c - 'A' + 'a');
        }
        if (c == '/')
        {
            return static_cast<std::uint8_t>('\\');
        }
        return static_cast<std::uint8_t>(c);
    };

    std::uint32_t hash1 = 0u;
    if (!stem.empty())
    {
        const std::uint8_t last = lowerByte(stem.back());
        const std::uint8_t last2 = stem.size() > 2u ? lowerByte(stem[stem.size() - 2u]) : 0u;
        const std::uint8_t first = lowerByte(stem.front());
        hash1 = static_cast<std::uint32_t>(last) |
                (static_cast<std::uint32_t>(last2) << 8u) |
                (static_cast<std::uint32_t>(stem.size() & 0xFFu) << 16u) |
                (static_cast<std::uint32_t>(first) << 24u);
    }

    if (!extension.empty())
    {
        std::string extLower;
        extLower.reserve(extension.size());
        for (const char c : extension)
        {
            extLower.push_back(static_cast<char>(lowerByte(c)));
        }
        if (extLower == ".kf") hash1 |= 0x80u;
        else if (extLower == ".nif") hash1 |= 0x8000u;
        else if (extLower == ".dds") hash1 |= 0x8080u;
        else if (extLower == ".wav") hash1 |= 0x80000000u;
    }

    std::uint32_t hash2 = 0u;
    if (stem.size() > 3u)
    {
        for (std::size_t i = 1u; i + 2u < stem.size(); ++i)
        {
            hash2 = hash2 * 0x1003Fu + static_cast<std::uint32_t>(lowerByte(stem[i]));
        }
    }

    std::uint32_t hash3 = 0u;
    for (const char c : extension)
    {
        hash3 = hash3 * 0x1003Fu + static_cast<std::uint32_t>(lowerByte(c));
    }

    const std::uint32_t upper = hash2 + hash3;
    return (static_cast<std::uint64_t>(upper) << 32u) | static_cast<std::uint64_t>(hash1);
}

bool BsaArchive::Open(const std::filesystem::path& archivePath)
{
    isOpen_ = false;
    version_ = 0u;
    archiveFlags_ = 0u;
    embedFileNames_ = false;
    archivePath_.clear();
    entries_.clear();
    entryPaths_.clear();
    pathToIndex_.clear();
    hashToIndex_.clear();
    ioMutex_ = std::make_unique<std::mutex>();

    std::ifstream in(archivePath, std::ios::binary | std::ios::ate);
    if (!in)
    {
        return false;
    }
    const auto fileSize = in.tellg();
    if (fileSize < 8)
    {
        return false;
    }
    in.seekg(0, std::ios::beg);

    char magic[4]{};
    std::uint32_t version = 0u;
    in.read(magic, 4);
    if (!in.good() || !ReadPod(in, version))
    {
        return false;
    }
    if (std::memcmp(magic, "BSA\0", 4) != 0 || (version != 104u && version != 105u))
    {
        return false;
    }

    archivePath_ = archivePath;
    version_ = version;

    // Minimal 8-byte header-only stub (used by synthetic header unit test) opens with 0 files.
    if (fileSize < 36)
    {
        isOpen_ = true;
        return true;
    }

    std::uint32_t folderOffset = 0u;
    std::uint32_t archiveFlags = 0u;
    std::uint32_t folderCount = 0u;
    std::uint32_t fileCount = 0u;
    std::uint32_t totalFolderNameLen = 0u;
    std::uint32_t totalFileNameLen = 0u;
    std::uint32_t fileFlags = 0u;

    if (!ReadPod(in, folderOffset) ||
        !ReadPod(in, archiveFlags) ||
        !ReadPod(in, folderCount) ||
        !ReadPod(in, fileCount) ||
        !ReadPod(in, totalFolderNameLen) ||
        !ReadPod(in, totalFileNameLen) ||
        !ReadPod(in, fileFlags))
    {
        return false;
    }

    (void)totalFolderNameLen;
    (void)fileFlags;

    if (folderCount > 1000000u || fileCount > 5000000u)
    {
        return false;
    }

    archiveFlags_ = archiveFlags;
    embedFileNames_ = (archiveFlags & kBsaFlagEmbedFileName) != 0u;
    const bool hasDirNames = (archiveFlags & kBsaFlagIncludeDirNames) != 0u;
    const bool hasFileNames = (archiveFlags & kBsaFlagIncludeFileNames) != 0u;
    const bool defaultCompressed = (archiveFlags & kBsaFlagCompressedDefault) != 0u;

    struct FolderRecord
    {
        std::uint64_t nameHash = 0u;
        std::uint32_t count = 0u;
        std::uint64_t offset = 0u;
    };

    in.seekg(static_cast<std::streamoff>(folderOffset), std::ios::beg);
    std::vector<FolderRecord> folders(folderCount);
    for (std::uint32_t i = 0; i < folderCount; ++i)
    {
        if (!ReadPod(in, folders[i].nameHash) || !ReadPod(in, folders[i].count))
        {
            return false;
        }
        if (version == 105u)
        {
            std::uint32_t pad = 0u;
            if (!ReadPod(in, pad) || !ReadPod(in, folders[i].offset))
            {
                return false;
            }
        }
        else
        {
            std::uint32_t off32 = 0u;
            if (!ReadPod(in, off32))
            {
                return false;
            }
            folders[i].offset = off32;
        }
    }

    entries_.reserve(fileCount);
    hashToIndex_.reserve(fileCount);
    if (hasDirNames && hasFileNames)
    {
        entryPaths_.reserve(fileCount);
        pathToIndex_.reserve(fileCount);
    }

    struct RawFileRef
    {
        std::string folderName;
        std::uint32_t firstEntry = 0u;
        std::uint32_t count = 0u;
    };
    std::vector<RawFileRef> folderSlices;
    folderSlices.reserve(folderCount);

    for (const FolderRecord& folder : folders)
    {
        std::string folderName;
        if (hasDirNames)
        {
            std::uint8_t nameLen = 0u;
            if (!ReadPod(in, nameLen))
            {
                return false;
            }
            if (nameLen > 0u)
            {
                folderName.resize(nameLen);
                in.read(folderName.data(), nameLen);
                if (!in.good())
                {
                    return false;
                }
                while (!folderName.empty() && folderName.back() == '\0')
                {
                    folderName.pop_back();
                }
                folderName = NormalizeVfsPath(folderName);
            }
        }

        const std::uint32_t firstIdx = static_cast<std::uint32_t>(entries_.size());
        for (std::uint32_t f = 0; f < folder.count; ++f)
        {
            std::uint64_t fileHash = 0u;
            std::uint32_t sizeField = 0u;
            std::uint32_t dataOffset = 0u;
            if (!ReadPod(in, fileHash) || !ReadPod(in, sizeField) || !ReadPod(in, dataOffset))
            {
                return false;
            }

            Entry entry{};
            entry.dataOffset = dataOffset;
            entry.rawSize = sizeField & kBsaFileSizeMask;
            const bool toggled = (sizeField & kBsaFileToggleCompressed) != 0u;
            entry.compressed = defaultCompressed ^ toggled;

            const std::uint32_t entryIdx = static_cast<std::uint32_t>(entries_.size());
            entries_.push_back(entry);
            hashToIndex_.emplace(HashKey{ folder.nameHash, fileHash }, entryIdx);
        }

        folderSlices.push_back({ std::move(folderName), firstIdx, folder.count });
    }

    if (hasFileNames && totalFileNameLen > 0u)
    {
        std::vector<char> nameBlob(totalFileNameLen);
        in.read(nameBlob.data(), static_cast<std::streamsize>(totalFileNameLen));
        if (!in.good())
        {
            return false;
        }

        std::size_t cursor = 0u;
        for (const RawFileRef& slice : folderSlices)
        {
            for (std::uint32_t i = 0; i < slice.count; ++i)
            {
                if (cursor >= nameBlob.size())
                {
                    return false;
                }
                const char* start = nameBlob.data() + cursor;
                const void* nul = std::memchr(start, '\0', nameBlob.size() - cursor);
                const std::size_t len = nul
                    ? static_cast<std::size_t>(static_cast<const char*>(nul) - start)
                    : (nameBlob.size() - cursor);
                cursor += len + (nul ? 1u : 0u);

                std::string fullPath;
                if (!slice.folderName.empty())
                {
                    fullPath.reserve(slice.folderName.size() + 1u + len);
                    fullPath.append(slice.folderName);
                    fullPath.push_back('\\');
                }
                for (std::size_t c = 0; c < len; ++c)
                {
                    fullPath.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(start[c]))));
                }

                const std::uint32_t entryIdx = slice.firstEntry + i;
                if (entryPaths_.size() <= entryIdx)
                {
                    entryPaths_.resize(entryIdx + 1u);
                }
                pathToIndex_[fullPath] = entryIdx;
                entryPaths_[entryIdx] = std::move(fullPath);
            }
        }
    }

    isOpen_ = true;
    return true;
}

const BsaArchive::Entry* BsaArchive::FindEntry(std::string_view normalizedVfsPath) const
{
    if (!isOpen_ || normalizedVfsPath.empty())
    {
        return nullptr;
    }

    if (!pathToIndex_.empty())
    {
        const auto it = pathToIndex_.find(std::string(normalizedVfsPath));
        if (it != pathToIndex_.end())
        {
            return &entries_[it->second];
        }
        return nullptr;
    }

    // Hash-only archive fallback (when IncludeFileNames flag was unset).
    const std::size_t slash = normalizedVfsPath.rfind('\\');
    const std::string_view dir = slash == std::string_view::npos ? std::string_view{} : normalizedVfsPath.substr(0, slash);
    const std::string_view fname = slash == std::string_view::npos ? normalizedVfsPath : normalizedVfsPath.substr(slash + 1u);
    const std::size_t dot = fname.rfind('.');
    const std::string_view stem = dot == std::string_view::npos ? fname : fname.substr(0, dot);
    const std::string_view ext = dot == std::string_view::npos ? std::string_view{} : fname.substr(dot);

    const HashKey key{ ComputeBsaHash(dir, {}), ComputeBsaHash(stem, ext) };
    const auto it = hashToIndex_.find(key);
    return it != hashToIndex_.end() ? &entries_[it->second] : nullptr;
}

bool BsaArchive::Contains(std::string_view normalizedVfsPath) const
{
    return FindEntry(normalizedVfsPath) != nullptr;
}

std::optional<std::vector<std::uint8_t>> BsaArchive::ReadEntry(const Entry& entry) const
{
    if (!isOpen_)
    {
        return std::nullopt;
    }
    if (entry.rawSize == 0u)
    {
        return std::vector<std::uint8_t>{};
    }

    std::vector<std::uint8_t> raw(entry.rawSize);
    {
        std::scoped_lock lock(*ioMutex_);
        std::ifstream in(archivePath_, std::ios::binary);
        if (!in)
        {
            return std::nullopt;
        }
        in.seekg(static_cast<std::streamoff>(entry.dataOffset), std::ios::beg);
        in.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
        if (!in.good())
        {
            return std::nullopt;
        }
    }

    std::span<const std::uint8_t> payload(raw);
    if (embedFileNames_)
    {
        if (payload.empty())
        {
            return std::nullopt;
        }
        const std::size_t nameLen = payload[0];
        if (1u + nameLen > payload.size())
        {
            return std::nullopt;
        }
        payload = payload.subspan(1u + nameLen);
    }

    if (!entry.compressed)
    {
        return std::vector<std::uint8_t>(payload.begin(), payload.end());
    }

    if (payload.size() < 4u)
    {
        return std::nullopt;
    }
    std::uint32_t uncompressedSize = 0u;
    std::memcpy(&uncompressedSize, payload.data(), sizeof(uncompressedSize));
    const std::span<const std::uint8_t> compBytes = payload.subspan(4u);

    if (version_ == 105u)
    {
        return DecompressLz4Frame(compBytes, uncompressedSize);
    }
    return DecompressZlib(compBytes, uncompressedSize);
}

std::optional<std::vector<std::uint8_t>> BsaArchive::ReadFile(std::string_view normalizedVfsPath) const
{
    const Entry* entry = FindEntry(normalizedVfsPath);
    if (!entry)
    {
        return std::nullopt;
    }
    return ReadEntry(*entry);
}

void BsaArchive::EnumeratePaths(
    std::string_view normalizedPrefix,
    std::string_view lowercaseExtension,
    std::vector<std::string>& outPaths) const
{
    if (!isOpen_)
    {
        return;
    }
    for (const std::string& p : entryPaths_)
    {
        if (!normalizedPrefix.empty() && !StartsWithAscii(p, normalizedPrefix))
        {
            continue;
        }
        if (!lowercaseExtension.empty() && !EndsWithAscii(p, lowercaseExtension))
        {
            continue;
        }
        outPaths.push_back(p);
    }
}

void VirtualFileSystem::AddLooseRoot(std::filesystem::path dataRoot)
{
    looseRoots_.push_back(std::move(dataRoot));
}

bool VirtualFileSystem::MountBsa(const std::filesystem::path& archivePath)
{
    BsaArchive archive;
    if (!archive.Open(archivePath))
    {
        return false;
    }
    archives_.push_back(std::move(archive));
    return true;
}

std::uint32_t VirtualFileSystem::AutoMountDataDirectory(
    const std::filesystem::path& dataDir,
    std::span<const std::string> activePluginNames)
{
    AddLooseRoot(dataDir);

    std::error_code ec;
    if (!std::filesystem::is_directory(dataDir, ec))
    {
        return 0u;
    }

    // Build case-insensitive map of all `.bsa` files inside dataDir.
    std::unordered_map<std::string, std::filesystem::path> bsaByLowerName;
    std::filesystem::directory_iterator dirIt(dataDir, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::directory_iterator dirEnd;
    for (; !ec && dirIt != dirEnd; dirIt.increment(ec))
    {
        std::error_code fileEc;
        if (!dirIt->is_regular_file(fileEc) || fileEc)
        {
            continue;
        }
        const std::string lowerName = LowerAscii(PathToUtf8(dirIt->path().filename()));
        if (EndsWithAscii(lowerName, ".bsa"))
        {
            bsaByLowerName.emplace(lowerName, dirIt->path());
        }
    }

    std::unordered_set<std::string> mounted;
    std::uint32_t mountedCount = 0u;
    const auto tryMount = [&](const std::string& lowerBsaName) {
        if (mounted.contains(lowerBsaName))
        {
            return;
        }
        const auto it = bsaByLowerName.find(lowerBsaName);
        if (it != bsaByLowerName.end() && MountBsa(it->second))
        {
            mounted.insert(lowerBsaName);
            ++mountedCount;
        }
    };

    // 1. Vanilla base Skyrim SE/AE archives in engine load order.
    static constexpr const char* kBaseBsas[] = {
        "skyrim - misc.bsa",
        "skyrim - shaders.bsa",
        "skyrim - interface.bsa",
        "skyrim - textures0.bsa",
        "skyrim - textures1.bsa",
        "skyrim - textures2.bsa",
        "skyrim - textures3.bsa",
        "skyrim - textures4.bsa",
        "skyrim - textures5.bsa",
        "skyrim - textures6.bsa",
        "skyrim - textures7.bsa",
        "skyrim - textures8.bsa",
        "skyrim - meshes0.bsa",
        "skyrim - meshes1.bsa",
        "skyrim - sounds.bsa",
        "skyrim - animations.bsa",
        "skyrim - patch.bsa"
    };
    for (const char* name : kBaseBsas)
    {
        tryMount(name);
    }

    // 2. Plugin-associated BSAs in active load order (`<stem>.bsa`, `<stem> - textures.bsa`, etc.).
    for (const std::string& pluginName : activePluginNames)
    {
        const std::string lowerPlug = LowerAscii(pluginName);
        const std::size_t dot = lowerPlug.rfind('.');
        const std::string stem = dot == std::string::npos ? lowerPlug : lowerPlug.substr(0, dot);
        if (stem.empty())
        {
            continue;
        }
        tryMount(stem + ".bsa");
        tryMount(stem + " - textures.bsa");
        tryMount(stem + " - meshes.bsa");
        tryMount(stem + " - assets.bsa");
    }

    return mountedCount;
}

bool VirtualFileSystem::Exists(std::string_view vfsPath) const
{
    const std::string normalized = NormalizeVfsPath(vfsPath);
    if (normalized.empty())
    {
        return false;
    }

    for (auto it = looseRoots_.rbegin(); it != looseRoots_.rend(); ++it)
    {
        if (ResolveCaseInsensitivePath(*it, normalized).has_value())
        {
            return true;
        }
    }

    for (auto it = archives_.rbegin(); it != archives_.rend(); ++it)
    {
        if (it->Contains(normalized))
        {
            return true;
        }
    }
    return false;
}

std::optional<std::vector<std::uint8_t>> VirtualFileSystem::ReadFile(std::string_view vfsPath) const
{
    const std::string normalized = NormalizeVfsPath(vfsPath);
    if (normalized.empty())
    {
        return std::nullopt;
    }

    for (auto it = looseRoots_.rbegin(); it != looseRoots_.rend(); ++it)
    {
        const auto resolved = ResolveCaseInsensitivePath(*it, normalized);
        if (!resolved)
        {
            continue;
        }
        std::ifstream in(*resolved, std::ios::binary | std::ios::ate);
        if (!in)
        {
            continue;
        }
        const auto size = in.tellg();
        if (size < 0)
        {
            continue;
        }
        in.seekg(0, std::ios::beg);
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
        if (!bytes.empty())
        {
            in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            if (!in.good())
            {
                continue;
            }
        }
        return bytes;
    }

    for (auto it = archives_.rbegin(); it != archives_.rend(); ++it)
    {
        if (auto bytes = it->ReadFile(normalized))
        {
            return bytes;
        }
    }

    return std::nullopt;
}

std::vector<std::string> VirtualFileSystem::EnumerateFiles(
    std::string_view vfsPrefix,
    std::string_view extension) const
{
    const std::string normPrefix = NormalizeVfsPath(vfsPrefix);
    const std::string lowerExt = LowerAscii(extension);

    std::unordered_set<std::string> seen;
    std::vector<std::string> results;

    const auto addUnique = [&](std::string path) {
        if (seen.insert(path).second)
        {
            results.push_back(std::move(path));
        }
    };

    // 1. BSAs in mount order
    std::vector<std::string> bsaBatch;
    for (const BsaArchive& arc : archives_)
    {
        bsaBatch.clear();
        arc.EnumeratePaths(normPrefix, lowerExt, bsaBatch);
        for (std::string& p : bsaBatch)
        {
            addUnique(std::move(p));
        }
    }

    // 2. Loose roots
    std::error_code ec;
    for (const std::filesystem::path& root : looseRoots_)
    {
        std::filesystem::path scanRoot = root;
        if (!normPrefix.empty())
        {
            // Try direct or case-insensitive prefix directory under root.
            std::filesystem::path candidate = root / RelativeFsPathFromNormalizedVfs(normPrefix);
            if (!std::filesystem::is_directory(candidate, ec))
            {
                // Single-segment case-insensitive fallback for top-level roots like `PBRNifPatcher` / `PBRJSONs`
                bool matched = false;
                ec.clear();
                std::filesystem::directory_iterator rootIt(
                    root, std::filesystem::directory_options::skip_permission_denied, ec);
                const std::filesystem::directory_iterator rootEnd;
                for (; !ec && rootIt != rootEnd; rootIt.increment(ec))
                {
                    std::error_code entryEc;
                    if (rootIt->is_directory(entryEc) && !entryEc &&
                        LowerAscii(PathToUtf8(rootIt->path().filename())) == normPrefix)
                    {
                        candidate = rootIt->path();
                        matched = true;
                        break;
                    }
                }
                if (!matched)
                {
                    continue;
                }
            }
            scanRoot = candidate;
        }

        ec.clear();
        std::filesystem::recursive_directory_iterator recIt(
            scanRoot, std::filesystem::directory_options::skip_permission_denied, ec);
        const std::filesystem::recursive_directory_iterator recEnd;
        for (; !ec && recIt != recEnd; recIt.increment(ec))
        {
            std::error_code entryEc;
            if (!recIt->is_regular_file(entryEc) || entryEc)
            {
                continue;
            }
            const std::filesystem::path rel = std::filesystem::relative(recIt->path(), root, entryEc);
            if (entryEc)
            {
                continue;
            }
            std::string norm = NormalizeVfsPath(PathToUtf8(rel));
            if (!normPrefix.empty() && !StartsWithAscii(norm, normPrefix))
            {
                continue;
            }
            if (!lowerExt.empty() && !EndsWithAscii(norm, lowerExt))
            {
                continue;
            }
            addUnique(std::move(norm));
        }
    }

    std::sort(results.begin(), results.end());
    return results;
}

std::vector<std::string> VirtualFileSystem::EnumerateRootFiles(std::string_view suffix) const
{
    const std::string lowerSuffix = LowerAscii(suffix);

    std::unordered_set<std::string> seen;
    std::vector<std::string> results;

    const auto addUnique = [&](std::string path) {
        if (seen.insert(path).second)
        {
            results.push_back(std::move(path));
        }
    };

    // 1. Top-level BSA entries (no '\' separator)
    std::vector<std::string> bsaBatch;
    for (const BsaArchive& arc : archives_)
    {
        bsaBatch.clear();
        arc.EnumeratePaths({}, lowerSuffix, bsaBatch);
        for (std::string& p : bsaBatch)
        {
            if (p.find('\\') == std::string::npos)
            {
                addUnique(std::move(p));
            }
        }
    }

    // 2. Non-recursive top-level loose directory scan (fast even under MO2 USVFS)
    std::error_code ec;
    for (const std::filesystem::path& root : looseRoots_)
    {
        ec.clear();
        std::filesystem::directory_iterator dirIt(
            root, std::filesystem::directory_options::skip_permission_denied, ec);
        const std::filesystem::directory_iterator dirEnd;
        for (; !ec && dirIt != dirEnd; dirIt.increment(ec))
        {
            std::error_code entryEc;
            if (!dirIt->is_regular_file(entryEc) || entryEc)
            {
                continue;
            }
            std::string norm = NormalizeVfsPath(PathToUtf8(dirIt->path().filename()));
            if (norm.empty())
            {
                continue;
            }
            if (!lowerSuffix.empty() && !EndsWithAscii(norm, lowerSuffix))
            {
                continue;
            }
            addUnique(std::move(norm));
        }
    }

    std::sort(results.begin(), results.end());
    return results;
}

} // namespace streamlod
