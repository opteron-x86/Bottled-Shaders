#include "streamlod/WorldIndex.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <system_error>

namespace streamlod
{
namespace
{
struct WorldIndexFileHeader
{
    std::uint32_t magic = WorldIndex::kMagic;
    std::uint32_t formatVersion = WorldIndex::kFormatVersion;
    std::uint32_t payloadCrc32 = 0u;
    std::uint32_t reserved = 0u;
    std::uint64_t payloadSize = 0u;
    ContentHash fingerprint{};
};
static_assert(sizeof(WorldIndexFileHeader) == 40);

class ByteWriter
{
public:
    void WriteBytes(const void* ptr, std::size_t len)
    {
        const auto* b = static_cast<const std::uint8_t*>(ptr);
        buf_.insert(buf_.end(), b, b + len);
    }

    template <typename T>
    void WritePod(const T& v)
    {
        static_assert(std::is_trivially_copyable_v<T>);
        WriteBytes(&v, sizeof(T));
    }

    void WriteString(std::string_view s)
    {
        const std::uint32_t len = static_cast<std::uint32_t>(s.size());
        WritePod(len);
        if (len > 0u)
        {
            WriteBytes(s.data(), len);
        }
    }

    [[nodiscard]] const std::vector<std::uint8_t>& Data() const noexcept { return buf_; }

private:
    std::vector<std::uint8_t> buf_;
};

class ByteReader
{
public:
    explicit ByteReader(std::span<const std::uint8_t> data) noexcept
        : data_(data)
    {
    }

    template <typename T>
    [[nodiscard]] bool ReadPod(T& out) noexcept
    {
        static_assert(std::is_trivially_copyable_v<T>);
        if (offset_ + sizeof(T) > data_.size())
        {
            return false;
        }
        std::memcpy(&out, data_.data() + offset_, sizeof(T));
        offset_ += sizeof(T);
        return true;
    }

    [[nodiscard]] bool ReadString(std::string& out)
    {
        std::uint32_t len = 0u;
        if (!ReadPod(len))
        {
            return false;
        }
        if (offset_ + len > data_.size())
        {
            return false;
        }
        out.assign(reinterpret_cast<const char*>(data_.data() + offset_), len);
        offset_ += len;
        return true;
    }

    [[nodiscard]] bool AtEnd() const noexcept { return offset_ == data_.size(); }

private:
    std::span<const std::uint8_t> data_;
    std::size_t offset_ = 0u;
};
} // namespace

ContentHash ComputeLoadOrderFingerprint(std::span<const LoadOrderPluginStamp> plugins)
{
    ContentHasher hasher;
    hasher.UpdateU32(WorldIndex::kFormatVersion);
    hasher.UpdateU32(static_cast<std::uint32_t>(plugins.size()));
    for (const LoadOrderPluginStamp& p : plugins)
    {
        hasher.UpdateU32(static_cast<std::uint32_t>(p.filename.size()));
        hasher.Update(p.filename);
        hasher.UpdateU64(p.fileSize);
        hasher.UpdateU64(static_cast<std::uint64_t>(p.mtimeSeconds));
        hasher.UpdateU32(
            static_cast<std::uint32_t>(p.slotIndex) | (p.isLight ? (1u << 16u) : 0u));
    }
    return hasher.Finalize();
}

const WorldCellBucket* WorldspaceSection::FindCell(CellCoord coord) const noexcept
{
    const auto it = std::lower_bound(
        cells.begin(),
        cells.end(),
        coord,
        [](const WorldCellBucket& bucket, const CellCoord& target) {
            return bucket.cell < target;
        });
    if (it != cells.end() && it->cell == coord)
    {
        return &(*it);
    }
    return nullptr;
}

void WorldIndex::FinalizeSpatialBuckets()
{
    for (WorldspaceSection& ws : worldspaces)
    {
        ws.cells.clear();
        if (ws.placements.empty())
        {
            ws.minCell = { 0, 0 };
            ws.maxCell = { 0, 0 };
            continue;
        }

        // Ensure cell coordinates match placement world positions and sort by CellCoord.
        for (WorldPlacement& p : ws.placements)
        {
            p.cell = WorldToCell(p.position);
        }

        std::sort(
            ws.placements.begin(),
            ws.placements.end(),
            [](const WorldPlacement& a, const WorldPlacement& b) {
                if (a.cell != b.cell)
                {
                    return a.cell < b.cell;
                }
                return a.refFormId < b.refFormId;
            });

        ws.minCell = ws.placements.front().cell;
        ws.maxCell = ws.placements.front().cell;

        std::uint32_t idx = 0u;
        const std::uint32_t total = static_cast<std::uint32_t>(ws.placements.size());
        while (idx < total)
        {
            const CellCoord coord = ws.placements[idx].cell;
            ws.minCell.x = std::min(ws.minCell.x, coord.x);
            ws.minCell.y = std::min(ws.minCell.y, coord.y);
            ws.maxCell.x = std::max(ws.maxCell.x, coord.x);
            ws.maxCell.y = std::max(ws.maxCell.y, coord.y);

            WorldCellBucket bucket{};
            bucket.cell = coord;
            bucket.firstPlacement = idx;

            while (idx < total && ws.placements[idx].cell == coord)
            {
                const WorldPlacement& pl = ws.placements[idx];
                bucket.bounds.Expand(pl.position);
                ++idx;
            }
            bucket.placementCount = idx - bucket.firstPlacement;
            ws.cells.push_back(bucket);
        }
    }
}

const WorldspaceSection* WorldIndex::FindWorldspace(WorldspaceId worldspaceId) const noexcept
{
    for (const WorldspaceSection& ws : worldspaces)
    {
        if (ws.worldspaceId == worldspaceId)
        {
            return &ws;
        }
    }
    return nullptr;
}

const WorldspaceSection* WorldIndex::FindWorldspaceByEditorId(std::string_view editorId) const noexcept
{
    for (const WorldspaceSection& ws : worldspaces)
    {
        if (ws.editorId == editorId)
        {
            return &ws;
        }
    }
    return nullptr;
}

std::vector<GpuInstanceData> WorldIndex::BuildGpuInstances(WorldspaceId worldspaceId) const
{
    std::vector<GpuInstanceData> out;
    const WorldspaceSection* ws = FindWorldspace(worldspaceId);
    if (!ws)
    {
        return out;
    }

    out.reserve(ws->placements.size());
    for (const WorldPlacement& pl : ws->placements)
    {
        if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::Deleted)) != 0u)
        {
            continue;
        }
        if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::InitiallyDisabled)) != 0u &&
            pl.enableParentFormId == kInvalidFormId)
        {
            continue;
        }

        float boundRadius = 256.0f;
        std::uint32_t instFlags = static_cast<std::uint32_t>(InstanceFlags::Active);
        if (pl.modelIndex < models.size())
        {
            const IndexedBaseModel& model = models[pl.modelIndex];
            if (model.localBounds.IsValid())
            {
                boundRadius = std::max(32.0f, Length(model.localBounds.Extents()));
            }
            if (model.kind == BaseFormKind::Tree)
            {
                instFlags |= InstanceFlags::IsTreeImpostor;
            }
            else
            {
                instFlags |= InstanceFlags::IsStaticMesh;
            }
        }
        if (pl.enableParentFormId != kInvalidFormId)
        {
            instFlags |= InstanceFlags::HasEnableParent;
        }

        GpuInstanceData gpu{};
        gpu.posX = pl.position.x;
        gpu.posY = pl.position.y;
        gpu.posZ = pl.position.z;
        gpu.scale = pl.scale;
        gpu.rotZ = pl.rotation.z;
        gpu.boundRadius = boundRadius;
        gpu.modelIndex = pl.modelIndex;
        gpu.flags = instFlags;
        gpu.colorR = 1.0f;
        gpu.colorG = 1.0f;
        gpu.colorB = 1.0f;
        gpu.fadeParam = 1.0f;
        out.push_back(gpu);
    }

    return out;
}

bool WorldIndex::SaveToFile(const std::filesystem::path& path) const
{
    ByteWriter writer;

    writer.WritePod(static_cast<std::uint32_t>(models.size()));
    for (const IndexedBaseModel& m : models)
    {
        writer.WritePod(m.baseFormId);
        writer.WritePod(static_cast<std::uint8_t>(m.kind));
        writer.WriteString(m.modelPath);
        writer.WritePod(m.localBounds.min);
        writer.WritePod(m.localBounds.max);
    }

    writer.WritePod(static_cast<std::uint32_t>(worldspaces.size()));
    for (const WorldspaceSection& ws : worldspaces)
    {
        writer.WritePod(ws.worldspaceId);
        writer.WriteString(ws.editorId);
        writer.WritePod(ws.minCell);
        writer.WritePod(ws.maxCell);

        writer.WritePod(static_cast<std::uint32_t>(ws.cells.size()));
        for (const WorldCellBucket& c : ws.cells)
        {
            writer.WritePod(c.cell);
            writer.WritePod(c.firstPlacement);
            writer.WritePod(c.placementCount);
            writer.WritePod(c.bounds.min);
            writer.WritePod(c.bounds.max);
        }

        writer.WritePod(static_cast<std::uint32_t>(ws.placements.size()));
        for (const WorldPlacement& p : ws.placements)
        {
            writer.WritePod(p.refFormId);
            writer.WritePod(p.enableParentFormId);
            writer.WritePod(p.modelIndex);
            writer.WritePod(p.cell);
            writer.WritePod(p.position);
            writer.WritePod(p.rotation);
            writer.WritePod(p.scale);
            writer.WritePod(p.flags);
            writer.WritePod(p.reserved);
        }
    }

    std::error_code ec;
    if (path.has_parent_path())
    {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec)
        {
            return false;
        }
    }

    const std::filesystem::path tmpPath = path.string() + ".tmp";
    const auto& payload = writer.Data();

    WorldIndexFileHeader header{};
    header.magic = kMagic;
    header.formatVersion = kFormatVersion;
    header.payloadCrc32 = Crc32(payload);
    header.reserved = 0u;
    header.payloadSize = static_cast<std::uint64_t>(payload.size());
    header.fingerprint = loadOrderFingerprint;

    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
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
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
    }

    std::filesystem::rename(tmpPath, path, ec);
    if (ec)
    {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    return true;
}

std::optional<WorldIndex> WorldIndex::LoadFromFile(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return std::nullopt;
    }

    WorldIndexFileHeader header{};
    in.read(reinterpret_cast<char*>(&header), sizeof(header));
    if (!in.good() || header.magic != kMagic || header.formatVersion != kFormatVersion)
    {
        return std::nullopt;
    }

    constexpr std::uint64_t kMaxIndexBytes = 1024ull * 1024ull * 1024ull;
    if (header.payloadSize > kMaxIndexBytes)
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

    ByteReader reader(payload);
    WorldIndex idx{};
    idx.loadOrderFingerprint = header.fingerprint;

    std::uint32_t modelCount = 0u;
    if (!reader.ReadPod(modelCount))
    {
        return std::nullopt;
    }
    idx.models.resize(modelCount);
    for (IndexedBaseModel& m : idx.models)
    {
        std::uint8_t kindByte = 0u;
        if (!reader.ReadPod(m.baseFormId) ||
            !reader.ReadPod(kindByte) ||
            !reader.ReadString(m.modelPath) ||
            !reader.ReadPod(m.localBounds.min) ||
            !reader.ReadPod(m.localBounds.max))
        {
            return std::nullopt;
        }
        m.kind = static_cast<BaseFormKind>(kindByte);
    }

    std::uint32_t wsCount = 0u;
    if (!reader.ReadPod(wsCount))
    {
        return std::nullopt;
    }
    idx.worldspaces.resize(wsCount);
    for (WorldspaceSection& ws : idx.worldspaces)
    {
        std::uint32_t cellCount = 0u;
        if (!reader.ReadPod(ws.worldspaceId) ||
            !reader.ReadString(ws.editorId) ||
            !reader.ReadPod(ws.minCell) ||
            !reader.ReadPod(ws.maxCell) ||
            !reader.ReadPod(cellCount))
        {
            return std::nullopt;
        }

        ws.cells.resize(cellCount);
        for (WorldCellBucket& c : ws.cells)
        {
            if (!reader.ReadPod(c.cell) ||
                !reader.ReadPod(c.firstPlacement) ||
                !reader.ReadPod(c.placementCount) ||
                !reader.ReadPod(c.bounds.min) ||
                !reader.ReadPod(c.bounds.max))
            {
                return std::nullopt;
            }
        }

        std::uint32_t placementCount = 0u;
        if (!reader.ReadPod(placementCount))
        {
            return std::nullopt;
        }
        ws.placements.resize(placementCount);
        for (WorldPlacement& p : ws.placements)
        {
            if (!reader.ReadPod(p.refFormId) ||
                !reader.ReadPod(p.enableParentFormId) ||
                !reader.ReadPod(p.modelIndex) ||
                !reader.ReadPod(p.cell) ||
                !reader.ReadPod(p.position) ||
                !reader.ReadPod(p.rotation) ||
                !reader.ReadPod(p.scale) ||
                !reader.ReadPod(p.flags) ||
                !reader.ReadPod(p.reserved))
            {
                return std::nullopt;
            }
        }
    }

    if (!reader.AtEnd())
    {
        return std::nullopt;
    }
    return idx;
}

} // namespace streamlod
