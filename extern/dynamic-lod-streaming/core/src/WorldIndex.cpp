#include "streamlod/WorldIndex.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <system_error>
#include <unordered_set>

#include "streamlod/BosSwapCatalog.h"
#include "streamlod/Decompress.h"
#include "streamlod/PathUtf8.h"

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

constexpr std::uint8_t kLandFlagHasHeights = 1u << 0;
constexpr std::uint8_t kLandFlagHasNormals = 1u << 1;
constexpr std::uint8_t kLandFlagHasColors = 1u << 2;
constexpr std::uint8_t kLandFlagHasWater = 1u << 3;
constexpr std::uint8_t kLandFlagHeightsVhgt = 1u << 4;
constexpr std::uint8_t kLandFlagNormalsUniformUp = 1u << 5;
constexpr std::uint8_t kLandFlagColorsUniformWhite = 1u << 6;
constexpr std::uint8_t kLandFlagHasBaseTextures = 1u << 7;

class ByteWriter
{
public:
    void WriteBytes(const void* ptr, std::size_t len)
    {
        if (len == 0u) return;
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
        WriteBytes(s.data(), len);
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
        if (sizeof(T) > Remaining())
        {
            return false;
        }
        std::memcpy(&out, data_.data() + offset_, sizeof(T));
        offset_ += sizeof(T);
        return true;
    }

    [[nodiscard]] bool ReadBytes(void* dst, std::size_t len) noexcept
    {
        if (len > Remaining())
        {
            return false;
        }
        if (len > 0u)
        {
            std::memcpy(dst, data_.data() + offset_, len);
            offset_ += len;
        }
        return true;
    }

    [[nodiscard]] bool ReadString(std::string& out)
    {
        std::uint32_t len = 0u;
        if (!ReadPod(len) || len > Remaining())
        {
            return false;
        }
        out.assign(reinterpret_cast<const char*>(data_.data() + offset_), len);
        offset_ += len;
        return true;
    }

    [[nodiscard]] std::size_t Remaining() const noexcept { return data_.size() - offset_; }
    [[nodiscard]] bool AtEnd() const noexcept { return offset_ == data_.size(); }

private:
    std::span<const std::uint8_t> data_;
    std::size_t offset_ = 0u;
};

void FinalizePlacementList(
    std::vector<WorldPlacement>& placements,
    std::vector<WorldCellBucket>& cells,
    CellCoord& minCell,
    CellCoord& maxCell)
{
    cells.clear();
    if (placements.empty())
    {
        minCell = { 0, 0 };
        maxCell = { 0, 0 };
        return;
    }

    for (WorldPlacement& p : placements)
    {
        p.cell = WorldToCell(p.position);
    }

    std::sort(
        placements.begin(),
        placements.end(),
        [](const WorldPlacement& a, const WorldPlacement& b) {
            if (a.cell != b.cell)
            {
                return a.cell < b.cell;
            }
            return a.refFormId < b.refFormId;
        });

    minCell = placements.front().cell;
    maxCell = placements.front().cell;

    std::uint32_t idx = 0u;
    const std::uint32_t total = static_cast<std::uint32_t>(placements.size());
    while (idx < total)
    {
        const CellCoord coord = placements[idx].cell;
        minCell.x = std::min(minCell.x, coord.x);
        minCell.y = std::min(minCell.y, coord.y);
        maxCell.x = std::max(maxCell.x, coord.x);
        maxCell.y = std::max(maxCell.y, coord.y);

        WorldCellBucket bucket{};
        bucket.cell = coord;
        bucket.firstPlacement = idx;

        while (idx < total && placements[idx].cell == coord)
        {
            bucket.bounds.Expand(placements[idx].position);
            ++idx;
        }
        bucket.placementCount = idx - bucket.firstPlacement;
        cells.push_back(bucket);
    }
}

[[nodiscard]] bool TryEncodeVhgtDeltas(
    const std::array<float, kLandVertCount>& heights,
    float& outBaseOffset,
    std::array<std::int8_t, kLandVertCount>& outDeltas) noexcept
{
    if (!std::isfinite(heights[0]))
    {
        return false;
    }
    const float baseOffset = heights[0] * 0.125f;
    outBaseOffset = baseOffset;

    float rowBase = baseOffset;
    for (std::uint32_t y = 0u; y < kLandVertsPerSide; ++y)
    {
        const float targetRow = heights[y * kLandVertsPerSide];
        if (!std::isfinite(targetRow)) return false;
        const float diffRow = (targetRow * 0.125f) - rowBase;
        const long dRow = std::lround(diffRow);
        if (dRow < -128 || dRow > 127) return false;

        outDeltas[y * kLandVertsPerSide] = static_cast<std::int8_t>(dRow);
        rowBase += static_cast<float>(static_cast<std::int8_t>(dRow));
        if (std::abs(rowBase * 8.0f - targetRow) > 1e-4f) return false;

        float col = rowBase;
        for (std::uint32_t x = 1u; x < kLandVertsPerSide; ++x)
        {
            const float target = heights[y * kLandVertsPerSide + x];
            if (!std::isfinite(target)) return false;
            const float diff = (target * 0.125f) - col;
            const long dCol = std::lround(diff);
            if (dCol < -128 || dCol > 127) return false;

            outDeltas[y * kLandVertsPerSide + x] = static_cast<std::int8_t>(dCol);
            col += static_cast<float>(static_cast<std::int8_t>(dCol));
            if (std::abs(col * 8.0f - target) > 1e-4f) return false;
        }
    }
    return true;
}

void WriteLandCellsSection(ByteWriter& outer, const std::vector<LandCellData>& landCells)
{
    outer.WritePod(static_cast<std::uint32_t>(landCells.size()));
    if (landCells.empty())
    {
        return;
    }

    ByteWriter landWriter;
    std::array<std::int8_t, kLandVertCount> vhgtScratch{};

    for (const LandCellData& lc : landCells)
    {
        landWriter.WritePod(lc.cell);

        std::uint8_t flags = 0u;
        float baseOffset = 0.0f;
        if (lc.hasHeights)
        {
            flags |= kLandFlagHasHeights;
            if (TryEncodeVhgtDeltas(lc.heights, baseOffset, vhgtScratch))
            {
                flags |= kLandFlagHeightsVhgt;
            }
        }
        if (lc.hasNormals)
        {
            flags |= kLandFlagHasNormals;
            bool uniformUp = true;
            for (std::uint32_t i = 0u; i < kLandVertCount; ++i)
            {
                if (lc.normals[i * 3u + 0u] != 0 ||
                    lc.normals[i * 3u + 1u] != 0 ||
                    lc.normals[i * 3u + 2u] != 127)
                {
                    uniformUp = false;
                    break;
                }
            }
            if (uniformUp)
            {
                flags |= kLandFlagNormalsUniformUp;
            }
        }
        if (lc.hasColors)
        {
            flags |= kLandFlagHasColors;
            bool uniformWhite = true;
            for (const std::uint8_t c : lc.colors)
            {
                if (c != 255u)
                {
                    uniformWhite = false;
                    break;
                }
            }
            if (uniformWhite)
            {
                flags |= kLandFlagColorsUniformWhite;
            }
        }
        if (std::isfinite(lc.waterHeight))
        {
            flags |= kLandFlagHasWater;
        }
        if (lc.baseTextures[0] != kInvalidFormId || lc.baseTextures[1] != kInvalidFormId ||
            lc.baseTextures[2] != kInvalidFormId || lc.baseTextures[3] != kInvalidFormId)
        {
            flags |= kLandFlagHasBaseTextures;
        }

        landWriter.WritePod(flags);
        if ((flags & kLandFlagHasWater) != 0u)
        {
            landWriter.WritePod(lc.waterHeight);
        }
        if ((flags & kLandFlagHasHeights) != 0u)
        {
            if ((flags & kLandFlagHeightsVhgt) != 0u)
            {
                landWriter.WritePod(baseOffset);
                landWriter.WriteBytes(vhgtScratch.data(), vhgtScratch.size());
            }
            else
            {
                landWriter.WriteBytes(lc.heights.data(), lc.heights.size() * sizeof(float));
            }
        }
        if ((flags & kLandFlagHasNormals) != 0u && (flags & kLandFlagNormalsUniformUp) == 0u)
        {
            landWriter.WriteBytes(lc.normals.data(), lc.normals.size());
        }
        if ((flags & kLandFlagHasColors) != 0u && (flags & kLandFlagColorsUniformWhite) == 0u)
        {
            landWriter.WriteBytes(lc.colors.data(), lc.colors.size());
        }
        if ((flags & kLandFlagHasBaseTextures) != 0u)
        {
            landWriter.WriteBytes(lc.baseTextures.data(), lc.baseTextures.size() * sizeof(FormId));
        }

        const std::uint16_t layerCount = static_cast<std::uint16_t>(
            std::min<std::size_t>(lc.alphaLayers.size(), 65535u));
        landWriter.WritePod(layerCount);
        for (std::uint16_t li = 0u; li < layerCount; ++li)
        {
            const LandQuadLayer& layer = lc.alphaLayers[li];
            landWriter.WritePod(layer.landTextureFormId);
            landWriter.WritePod(layer.quadrant);
            landWriter.WritePod(layer.layerIndex);

            std::uint16_t nonZeroCount = 0u;
            for (const std::uint8_t w : layer.weights)
            {
                if (w != 0u) ++nonZeroCount;
            }
            if (nonZeroCount <= 96u)
            {
                const std::uint8_t mode = 1u;
                const std::uint8_t countByte = static_cast<std::uint8_t>(nonZeroCount);
                landWriter.WritePod(mode);
                landWriter.WritePod(countByte);
                for (std::uint16_t v = 0u; v < kLandQuadVertCount; ++v)
                {
                    if (layer.weights[v] != 0u)
                    {
                        landWriter.WritePod(v);
                        landWriter.WritePod(layer.weights[v]);
                    }
                }
            }
            else
            {
                const std::uint8_t mode = 0u;
                landWriter.WritePod(mode);
                landWriter.WriteBytes(layer.weights.data(), layer.weights.size());
            }
        }
    }

    const auto& raw = landWriter.Data();
    const auto compressed = CompressLz4Block(raw);
    const bool useLz4 = !compressed.empty() && compressed.size() < raw.size();
    const std::span<const std::uint8_t> blob = useLz4
        ? std::span<const std::uint8_t>(compressed)
        : std::span<const std::uint8_t>(raw);

    outer.WritePod(static_cast<std::uint8_t>(useLz4 ? 1u : 0u));
    outer.WritePod(static_cast<std::uint64_t>(raw.size()));
    outer.WritePod(static_cast<std::uint32_t>(blob.size()));
    outer.WriteBytes(blob.data(), blob.size());
}

[[nodiscard]] bool ReadLandCellsSection(ByteReader& outer, std::vector<LandCellData>& outLandCells)
{
    std::uint32_t landCount = 0u;
    if (!outer.ReadPod(landCount))
    {
        return false;
    }
    if (landCount == 0u)
    {
        outLandCells.clear();
        return true;
    }
    if (landCount > 500000u)
    {
        return false;
    }

    std::uint8_t isLz4 = 0u;
    std::uint64_t rawSize = 0u;
    std::uint32_t blobSize = 0u;
    if (!outer.ReadPod(isLz4) || !outer.ReadPod(rawSize) || !outer.ReadPod(blobSize))
    {
        return false;
    }

    constexpr std::uint64_t kMaxRawLandBytes = 1024ull * 1024ull * 1024ull;
    if (rawSize > kMaxRawLandBytes || blobSize > outer.Remaining())
    {
        return false;
    }

    std::vector<std::uint8_t> blob(blobSize);
    if (!outer.ReadBytes(blob.data(), blobSize))
    {
        return false;
    }

    std::vector<std::uint8_t> inflated;
    std::span<const std::uint8_t> landBytes = blob;
    if (isLz4 != 0u)
    {
        auto dec = DecompressLz4Block(blob, static_cast<std::size_t>(rawSize));
        if (!dec)
        {
            return false;
        }
        inflated = std::move(*dec);
        landBytes = inflated;
    }
    else if (blob.size() != rawSize)
    {
        return false;
    }

    ByteReader reader(landBytes);
    outLandCells.clear();
    outLandCells.resize(landCount);

    std::array<std::int8_t, kLandVertCount> vhgtScratch{};

    for (LandCellData& lc : outLandCells)
    {
        std::uint8_t flags = 0u;
        if (!reader.ReadPod(lc.cell) || !reader.ReadPod(flags))
        {
            return false;
        }

        lc.hasHeights = (flags & kLandFlagHasHeights) != 0u;
        lc.hasNormals = (flags & kLandFlagHasNormals) != 0u;
        lc.hasColors = (flags & kLandFlagHasColors) != 0u;
        lc.waterHeight = std::numeric_limits<float>::quiet_NaN();
        lc.colors.fill(255u);

        if ((flags & kLandFlagHasWater) != 0u)
        {
            if (!reader.ReadPod(lc.waterHeight)) return false;
        }
        if (lc.hasHeights)
        {
            if ((flags & kLandFlagHeightsVhgt) != 0u)
            {
                float baseOffset = 0.0f;
                if (!reader.ReadPod(baseOffset) ||
                    !reader.ReadBytes(vhgtScratch.data(), vhgtScratch.size()))
                {
                    return false;
                }
                float rowBase = baseOffset;
                for (std::uint32_t y = 0u; y < kLandVertsPerSide; ++y)
                {
                    rowBase += static_cast<float>(vhgtScratch[y * kLandVertsPerSide]);
                    float col = rowBase;
                    lc.heights[y * kLandVertsPerSide] = col * 8.0f;
                    for (std::uint32_t x = 1u; x < kLandVertsPerSide; ++x)
                    {
                        col += static_cast<float>(vhgtScratch[y * kLandVertsPerSide + x]);
                        lc.heights[y * kLandVertsPerSide + x] = col * 8.0f;
                    }
                }
            }
            else
            {
                if (!reader.ReadBytes(lc.heights.data(), lc.heights.size() * sizeof(float)))
                {
                    return false;
                }
            }
        }
        if (lc.hasNormals)
        {
            if ((flags & kLandFlagNormalsUniformUp) != 0u)
            {
                for (std::uint32_t i = 0u; i < kLandVertCount; ++i)
                {
                    lc.normals[i * 3u + 0u] = 0;
                    lc.normals[i * 3u + 1u] = 0;
                    lc.normals[i * 3u + 2u] = 127;
                }
            }
            else
            {
                if (!reader.ReadBytes(lc.normals.data(), lc.normals.size()))
                {
                    return false;
                }
            }
        }
        if (lc.hasColors)
        {
            if ((flags & kLandFlagColorsUniformWhite) == 0u)
            {
                if (!reader.ReadBytes(lc.colors.data(), lc.colors.size()))
                {
                    return false;
                }
            }
        }
        if ((flags & kLandFlagHasBaseTextures) != 0u)
        {
            if (!reader.ReadBytes(lc.baseTextures.data(), lc.baseTextures.size() * sizeof(FormId)))
            {
                return false;
            }
        }

        std::uint16_t layerCount = 0u;
        if (!reader.ReadPod(layerCount))
        {
            return false;
        }
        lc.alphaLayers.resize(layerCount);
        for (LandQuadLayer& layer : lc.alphaLayers)
        {
            std::uint8_t mode = 0u;
            if (!reader.ReadPod(layer.landTextureFormId) ||
                !reader.ReadPod(layer.quadrant) ||
                !reader.ReadPod(layer.layerIndex) ||
                !reader.ReadPod(mode))
            {
                return false;
            }
            layer.weights.fill(0u);
            if (mode == 1u)
            {
                std::uint8_t nzCount = 0u;
                if (!reader.ReadPod(nzCount)) return false;
                for (std::uint8_t k = 0u; k < nzCount; ++k)
                {
                    std::uint16_t pos = 0u;
                    std::uint8_t w = 0u;
                    if (!reader.ReadPod(pos) || !reader.ReadPod(w)) return false;
                    if (pos < kLandQuadVertCount)
                    {
                        layer.weights[pos] = w;
                    }
                }
            }
            else if (mode == 0u)
            {
                if (!reader.ReadBytes(layer.weights.data(), layer.weights.size()))
                {
                    return false;
                }
            }
            else
            {
                return false;
            }
        }
    }

    return reader.AtEnd();
}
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

const WorldCellBucket* WorldspaceSection::FindStaticCell(CellCoord coord) const noexcept
{
    const auto it = std::lower_bound(
        staticCells.begin(),
        staticCells.end(),
        coord,
        [](const WorldCellBucket& bucket, const CellCoord& target) {
            return bucket.cell < target;
        });
    if (it != staticCells.end() && it->cell == coord)
    {
        return &(*it);
    }
    return nullptr;
}

const WorldCellBucket* WorldspaceSection::FindVfxCell(CellCoord coord) const noexcept
{
    const auto it = std::lower_bound(
        vfxCells.begin(),
        vfxCells.end(),
        coord,
        [](const WorldCellBucket& bucket, const CellCoord& target) {
            return bucket.cell < target;
        });
    if (it != vfxCells.end() && it->cell == coord)
    {
        return &(*it);
    }
    return nullptr;
}

const LandCellData* WorldspaceSection::FindLandCell(CellCoord coord) const noexcept
{
    const auto it = std::lower_bound(
        landCells.begin(),
        landCells.end(),
        coord,
        [](const LandCellData& lc, const CellCoord& target) {
            return lc.cell < target;
        });
    if (it != landCells.end() && it->cell == coord)
    {
        return &(*it);
    }
    return nullptr;
}

bool IsParkedOutOfWorldPlacement(const WorldspaceSection& ws, const Vec3& pos) noexcept
{
    if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z))
    {
        return true;
    }
    // Fast path: 99.99% of valid Skyrim placements sit well within (-29000, +29000).
    if (std::abs(pos.z) < 29000.0f)
    {
        return false;
    }

    // Check against the local cell's real LAND height range so genuine high peaks
    // (e.g., Throat of the World) are never filtered, while classic Z = +/-30000
    // sky/abyss-parked refs (> 4000u above or below local terrain) are cleanly excluded.
    const CellCoord cell = WorldToCell(pos);
    if (const LandCellData* lc = ws.FindLandCell(cell); lc && lc->hasHeights)
    {
        float minH = lc->heights[0];
        float maxH = lc->heights[0];
        for (const float h : lc->heights)
        {
            if (h < minH) minH = h;
            if (h > maxH) maxH = h;
        }
        return (pos.z > maxH + 4000.0f) || (pos.z < minH - 4000.0f);
    }

    return (std::abs(pos.z) >= 29500.0f) && (std::abs(pos.z - ws.defaultLandHeight) > 8000.0f);
}

void WorldIndex::FinalizeSpatialBuckets()
{
    for (WorldspaceSection& ws : worldspaces)
    {
        FinalizePlacementList(ws.placements, ws.cells, ws.minCell, ws.maxCell);
        FinalizePlacementList(ws.staticPlacements, ws.staticCells, ws.staticMinCell, ws.staticMaxCell);
        FinalizePlacementList(ws.vfxPlacements, ws.vfxCells, ws.vfxMinCell, ws.vfxMaxCell);

        for (WorldLightPlacement& lp : ws.lightPlacements)
        {
            lp.cell = WorldToCell(lp.position);
        }
        std::sort(
            ws.lightPlacements.begin(),
            ws.lightPlacements.end(),
            [](const WorldLightPlacement& a, const WorldLightPlacement& b) {
                if (a.cell != b.cell)
                {
                    return a.cell < b.cell;
                }
                return a.refFormId < b.refFormId;
            });

        std::sort(
            ws.landCells.begin(),
            ws.landCells.end(),
            [](const LandCellData& a, const LandCellData& b) {
                return a.cell < b.cell;
            });
    }

    std::sort(
        grassForms.begin(),
        grassForms.end(),
        [](const GrassFormRecord& a, const GrassFormRecord& b) {
            return a.formId < b.formId;
        });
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

const StaticModelExtra* WorldIndex::FindStaticExtra(std::uint32_t modelIndex) const noexcept
{
    if (modelIndex < staticExtras.size())
    {
        return &staticExtras[modelIndex];
    }
    return nullptr;
}

const GrassFormRecord* WorldIndex::FindGrassForm(FormId formId) const noexcept
{
    for (const GrassFormRecord& gr : grassForms)
    {
        if (gr.formId == formId)
        {
            return &gr;
        }
    }
    return nullptr;
}

const WorldspaceSection* WorldIndex::ResolveParentWorldspace(
    FormId childWsId,
    Vec3& outTotalOffset) const noexcept
{
    outTotalOffset = { 0.0f, 0.0f, 0.0f };
    const WorldspaceSection* cur = FindWorldspace(childWsId);
    if (!cur)
    {
        return nullptr;
    }

    constexpr std::size_t kMaxParentDepth = 16u;
    std::array<FormId, kMaxParentDepth> visited{};
    std::size_t visitedCount = 0u;
    visited[visitedCount++] = cur->worldspaceId;

    const WorldspaceSection* resolved = nullptr;
    Vec3 accumOffset{ 0.0f, 0.0f, 0.0f };

    while ((cur->parentUseFlags & (ParentUseFlags::UseLandData | ParentUseFlags::UseLodData)) != 0u &&
           cur->parentWorldspaceId != kInvalidFormId)
    {
        const FormId nextId = cur->parentWorldspaceId;
        for (std::size_t i = 0u; i < visitedCount; ++i)
        {
            if (visited[i] == nextId)
            {
                // Cycle guard: abort safely without infinite loop.
                outTotalOffset = { 0.0f, 0.0f, 0.0f };
                return nullptr;
            }
        }
        if (visitedCount >= kMaxParentDepth)
        {
            outTotalOffset = { 0.0f, 0.0f, 0.0f };
            return nullptr;
        }

        const WorldspaceSection* parent = FindWorldspace(nextId);
        if (!parent)
        {
            break;
        }
        accumOffset = accumOffset + cur->parentOffset;
        visited[visitedCount++] = parent->worldspaceId;
        resolved = parent;
        cur = parent;
    }

    if (resolved)
    {
        outTotalOffset = accumOffset;
    }
    return resolved;
}

bool WorldIndex::NeedsParentCompositing(FormId childWsId) const noexcept
{
    Vec3 offset{};
    return ResolveParentWorldspace(childWsId, offset) != nullptr;
}

std::optional<WorldspaceSection> WorldIndex::BuildCompositedWorldspace(FormId wsId) const
{
    const WorldspaceSection* child = FindWorldspace(wsId);
    if (!child)
    {
        return std::nullopt;
    }

    Vec3 totalOffset{};
    if (!ResolveParentWorldspace(wsId, totalOffset))
    {
        return *child;
    }

    const WorldspaceSection* directParent = FindWorldspace(child->parentWorldspaceId);
    if (!directParent)
    {
        return *child;
    }

    std::optional<WorldspaceSection> parentStorage;
    const WorldspaceSection* parent = directParent;
    if (NeedsParentCompositing(directParent->worldspaceId))
    {
        parentStorage = BuildCompositedWorldspace(directParent->worldspaceId);
        if (!parentStorage)
        {
            return *child;
        }
        parent = &(*parentStorage);
    }

    const Vec3 stepOffset = child->parentOffset;

    WorldspaceSection out{};
    out.worldspaceId = child->worldspaceId;
    out.editorId = child->editorId;
    out.defaultLandHeight = child->defaultLandHeight;
    out.defaultWaterHeight = child->defaultWaterHeight;
    out.parentWorldspaceId = child->parentWorldspaceId;
    out.parentUseFlags = child->parentUseFlags;
    out.hasDefaultHeights = child->hasDefaultHeights;
    out.parentMapScale = child->parentMapScale;
    out.parentOffset = child->parentOffset;

    if ((child->parentUseFlags & ParentUseFlags::UseLandData) != 0u || !child->hasDefaultHeights)
    {
        out.defaultLandHeight = parent->defaultLandHeight - stepOffset.z;
    }
    if ((child->parentUseFlags & ParentUseFlags::UseWaterData) != 0u || !child->hasDefaultHeights)
    {
        out.defaultWaterHeight = parent->defaultWaterHeight - stepOffset.z;
    }

    // Build child occupied cell set (derived from child landCells, cells, staticCells, vfxCells;
    // falls back to placement positions if spatial buckets have not yet been finalized).
    std::unordered_set<CellCoord, CellCoordHash> childOccupiedCells;
    std::unordered_set<CellCoord, CellCoordHash> childLandCoords;
    childOccupiedCells.reserve(
        child->landCells.size() + child->cells.size() + child->staticCells.size() + child->vfxCells.size() + 64u);
    childLandCoords.reserve(child->landCells.size() + 16u);

    for (const LandCellData& lc : child->landCells)
    {
        childOccupiedCells.insert(lc.cell);
        childLandCoords.insert(lc.cell);
    }
    if (!child->cells.empty())
    {
        for (const WorldCellBucket& b : child->cells)
        {
            childOccupiedCells.insert(b.cell);
        }
    }
    else
    {
        for (const WorldPlacement& p : child->placements)
        {
            childOccupiedCells.insert(WorldToCell(p.position));
        }
    }
    if (!child->staticCells.empty())
    {
        for (const WorldCellBucket& b : child->staticCells)
        {
            childOccupiedCells.insert(b.cell);
        }
    }
    else
    {
        for (const WorldPlacement& p : child->staticPlacements)
        {
            childOccupiedCells.insert(WorldToCell(p.position));
        }
    }
    if (!child->vfxCells.empty())
    {
        for (const WorldCellBucket& b : child->vfxCells)
        {
            childOccupiedCells.insert(b.cell);
        }
    }
    else
    {
        for (const WorldPlacement& p : child->vfxPlacements)
        {
            childOccupiedCells.insert(WorldToCell(p.position));
        }
    }

    // 1. Composite LAND cells: shifted parent LAND outside child LAND coords + child LAND stamped on top.
    const std::int32_t cellShiftX = static_cast<std::int32_t>(std::lround(stepOffset.x * kInvCellSize));
    const std::int32_t cellShiftY = static_cast<std::int32_t>(std::lround(stepOffset.y * kInvCellSize));
    const bool hasZShift = std::abs(stepOffset.z) > 1e-6f;

    out.landCells.reserve(parent->landCells.size() + child->landCells.size());
    for (const LandCellData& plc : parent->landCells)
    {
        const CellCoord shiftedCoord{ plc.cell.x - cellShiftX, plc.cell.y - cellShiftY };
        if (childLandCoords.contains(shiftedCoord))
        {
            continue;
        }
        LandCellData copy = plc;
        copy.cell = shiftedCoord;
        if (hasZShift)
        {
            if (copy.hasHeights)
            {
                for (float& h : copy.heights)
                {
                    h -= stepOffset.z;
                }
            }
            if (std::isfinite(copy.waterHeight))
            {
                copy.waterHeight -= stepOffset.z;
            }
        }
        out.landCells.push_back(std::move(copy));
    }
    for (const LandCellData& clc : child->landCells)
    {
        out.landCells.push_back(clc);
    }
    std::sort(
        out.landCells.begin(),
        out.landCells.end(),
        [](const LandCellData& a, const LandCellData& b) {
            return a.cell < b.cell;
        });

    // 2. Composite trees, statics, VFX: exclude parent placements inside child occupied cells, then stamp child.
    auto compositePlacements = [&](const std::vector<WorldPlacement>& parentSrc,
                                   const std::vector<WorldPlacement>& childSrc,
                                   std::vector<WorldPlacement>& dst) {
        dst.reserve(parentSrc.size() + childSrc.size());
        for (const WorldPlacement& pl : parentSrc)
        {
            const Vec3 shiftedPos = pl.position - stepOffset;
            const CellCoord shiftedCell = WorldToCell(shiftedPos);
            if (childOccupiedCells.contains(shiftedCell))
            {
                continue;
            }
            WorldPlacement copy = pl;
            copy.position = shiftedPos;
            copy.cell = shiftedCell;
            dst.push_back(copy);
        }
        dst.insert(dst.end(), childSrc.begin(), childSrc.end());
    };

    compositePlacements(parent->placements, child->placements, out.placements);
    compositePlacements(parent->staticPlacements, child->staticPlacements, out.staticPlacements);
    compositePlacements(parent->vfxPlacements, child->vfxPlacements, out.vfxPlacements);

    // 3. Composite exterior lights.
    out.lightPlacements.reserve(parent->lightPlacements.size() + child->lightPlacements.size());
    for (const WorldLightPlacement& lp : parent->lightPlacements)
    {
        const Vec3 shiftedPos = lp.position - stepOffset;
        const CellCoord shiftedCell = WorldToCell(shiftedPos);
        if (childOccupiedCells.contains(shiftedCell))
        {
            continue;
        }
        WorldLightPlacement copy = lp;
        copy.position = shiftedPos;
        copy.cell = shiftedCell;
        out.lightPlacements.push_back(copy);
    }
    out.lightPlacements.insert(
        out.lightPlacements.end(),
        child->lightPlacements.begin(),
        child->lightPlacements.end());

    // 4. Re-bucket trees, statics, VFX, and sort lights cleanly.
    FinalizePlacementList(out.placements, out.cells, out.minCell, out.maxCell);
    FinalizePlacementList(out.staticPlacements, out.staticCells, out.staticMinCell, out.staticMaxCell);
    FinalizePlacementList(out.vfxPlacements, out.vfxCells, out.vfxMinCell, out.vfxMaxCell);

    for (WorldLightPlacement& lp : out.lightPlacements)
    {
        lp.cell = WorldToCell(lp.position);
    }
    std::sort(
        out.lightPlacements.begin(),
        out.lightPlacements.end(),
        [](const WorldLightPlacement& a, const WorldLightPlacement& b) {
            if (a.cell != b.cell)
            {
                return a.cell < b.cell;
            }
            return a.refFormId < b.refFormId;
        });

    return out;
}

std::vector<GpuInstanceData> WorldIndex::BuildGpuInstances(WorldspaceId worldspaceId) const
{
    if (NeedsParentCompositing(worldspaceId))
    {
        if (const auto composited = BuildCompositedWorldspace(worldspaceId))
        {
            return BuildGpuInstances(*composited);
        }
        return {};
    }
    const WorldspaceSection* ws = FindWorldspace(worldspaceId);
    if (!ws)
    {
        return {};
    }
    return BuildGpuInstances(*ws);
}

std::vector<GpuInstanceData> WorldIndex::BuildGpuInstances(const WorldspaceSection& ws) const
{
    std::vector<GpuInstanceData> out;
    out.reserve(ws.placements.size());
    for (const WorldPlacement& pl : ws.placements)
    {
        if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::Deleted)) != 0u)
        {
            continue;
        }
        if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::InitiallyDisabled)) != 0u &&
            pl.enableParentFormId == kInvalidFormId &&
            (pl.flags & static_cast<std::uint16_t>(PlacementFlags::Persistent)) == 0u)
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
        if (pl.enableParentFormId != kInvalidFormId ||
            (pl.flags & static_cast<std::uint16_t>(PlacementFlags::Persistent)) != 0u)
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

std::vector<GpuStaticInstanceData> WorldIndex::BuildStaticGpuInstances(
    WorldspaceId worldspaceId,
    const BosWorldspaceEvaluator* bosEval,
    BosApplyStats* bosStats) const
{
    if (NeedsParentCompositing(worldspaceId))
    {
        if (const auto composited = BuildCompositedWorldspace(worldspaceId))
        {
            return BuildStaticGpuInstances(*composited, bosEval, bosStats);
        }
        return {};
    }
    const WorldspaceSection* ws = FindWorldspace(worldspaceId);
    if (!ws)
    {
        return {};
    }
    return BuildStaticGpuInstances(*ws, bosEval, bosStats);
}

std::vector<GpuStaticInstanceData> WorldIndex::BuildStaticGpuInstances(
    const WorldspaceSection& ws,
    const BosWorldspaceEvaluator* bosEval,
    BosApplyStats* bosStats) const
{
    std::vector<GpuStaticInstanceData> out;
    out.reserve(ws.staticPlacements.size());
    const bool applyBos = bosEval && !bosEval->Empty();

    for (const WorldPlacement& rawPl : ws.staticPlacements)
    {
        WorldPlacement pl = rawPl;
        if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::Deleted)) != 0u)
        {
            continue;
        }
        if (applyBos && pl.modelIndex < models.size())
        {
            const FormId origBaseId = models[pl.modelIndex].baseFormId;
            if (bosEval->Apply(pl, origBaseId, bosStats) == BosPlacementOutcome::Removed)
            {
                continue;
            }
        }
        if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::Deleted)) != 0u)
        {
            continue;
        }
        const bool isPersistent = (pl.flags & static_cast<std::uint16_t>(PlacementFlags::Persistent)) != 0u;
        const bool isDoor = (pl.flags & static_cast<std::uint16_t>(PlacementFlags::IsDoor)) != 0u ||
            (pl.modelIndex < models.size() && models[pl.modelIndex].kind == BaseFormKind::Door);
        if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::InitiallyDisabled)) != 0u &&
            pl.enableParentFormId == kInvalidFormId &&
            !isPersistent)
        {
            continue;
        }

        float boundRadius = 256.0f;
        if (pl.modelIndex < models.size() && models[pl.modelIndex].localBounds.IsValid())
        {
            boundRadius = std::max(32.0f, Length(models[pl.modelIndex].localBounds.Extents()));
        }

        std::uint32_t instFlags =
            static_cast<std::uint32_t>(InstanceFlags::Active) |
            static_cast<std::uint32_t>(InstanceFlags::IsStaticMesh);
        if (pl.enableParentFormId != kInvalidFormId ||
            (isPersistent && ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::InitiallyDisabled)) != 0u || isDoor)))
        {
            instFlags |= InstanceFlags::HasEnableParent;
        }
        if (const StaticModelExtra* extra = FindStaticExtra(pl.modelIndex))
        {
            if (extra->isDirectionalSnow)
            {
                instFlags |= InstanceFlags::DirectionalSnow;
            }
            if (extra->hasDistantLodFlag)
            {
                instFlags |= InstanceFlags::HasDistantLod;
            }
        }

        GpuStaticInstanceData gpu{};
        gpu.posAndScale[0] = pl.position.x;
        gpu.posAndScale[1] = pl.position.y;
        gpu.posAndScale[2] = pl.position.z;
        gpu.posAndScale[3] = pl.scale;
        gpu.rotXyzAndRadius[0] = pl.rotation.x;
        gpu.rotXyzAndRadius[1] = pl.rotation.y;
        gpu.rotXyzAndRadius[2] = pl.rotation.z;
        gpu.rotXyzAndRadius[3] = boundRadius;
        gpu.meta[0] = pl.modelIndex;
        gpu.meta[1] = instFlags;
        gpu.meta[2] = pl.modelIndex;
        gpu.meta[3] = 0u;
        gpu.colorAndFade[0] = 1.0f;
        gpu.colorAndFade[1] = 1.0f;
        gpu.colorAndFade[2] = 1.0f;
        gpu.colorAndFade[3] = 1.0f;
        out.push_back(gpu);
    }

    return out;
}

std::vector<GpuStaticInstanceData> WorldIndex::BuildVfxGpuInstances(WorldspaceId worldspaceId) const
{
    if (NeedsParentCompositing(worldspaceId))
    {
        if (const auto composited = BuildCompositedWorldspace(worldspaceId))
        {
            return BuildVfxGpuInstances(*composited);
        }
        return {};
    }
    const WorldspaceSection* ws = FindWorldspace(worldspaceId);
    if (!ws)
    {
        return {};
    }
    return BuildVfxGpuInstances(*ws);
}

std::vector<GpuStaticInstanceData> WorldIndex::BuildVfxGpuInstances(const WorldspaceSection& ws) const
{
    std::vector<GpuStaticInstanceData> out;
    out.reserve(ws.vfxPlacements.size());
    for (const WorldPlacement& pl : ws.vfxPlacements)
    {
        if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::Deleted)) != 0u)
        {
            continue;
        }
        const bool isPersistent = (pl.flags & static_cast<std::uint16_t>(PlacementFlags::Persistent)) != 0u;
        if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::InitiallyDisabled)) != 0u &&
            pl.enableParentFormId == kInvalidFormId &&
            !isPersistent)
        {
            continue;
        }

        float boundRadius = 192.0f;
        if (pl.modelIndex < models.size() && models[pl.modelIndex].localBounds.IsValid())
        {
            boundRadius = std::max(48.0f, Length(models[pl.modelIndex].localBounds.Extents()));
        }

        std::uint32_t instFlags =
            static_cast<std::uint32_t>(InstanceFlags::Active) |
            static_cast<std::uint32_t>(InstanceFlags::IsStaticMesh);
        if (pl.enableParentFormId != kInvalidFormId ||
            (isPersistent && (pl.flags & static_cast<std::uint16_t>(PlacementFlags::InitiallyDisabled)) != 0u))
        {
            instFlags |= InstanceFlags::HasEnableParent;
        }

        GpuStaticInstanceData gpu{};
        gpu.posAndScale[0] = pl.position.x;
        gpu.posAndScale[1] = pl.position.y;
        gpu.posAndScale[2] = pl.position.z;
        gpu.posAndScale[3] = pl.scale;
        gpu.rotXyzAndRadius[0] = pl.rotation.x;
        gpu.rotXyzAndRadius[1] = pl.rotation.y;
        gpu.rotXyzAndRadius[2] = pl.rotation.z;
        gpu.rotXyzAndRadius[3] = boundRadius;
        gpu.meta[0] = pl.modelIndex;
        gpu.meta[1] = instFlags;
        gpu.meta[2] = pl.modelIndex;
        gpu.meta[3] = 0u;
        gpu.colorAndFade[0] = 1.0f;
        gpu.colorAndFade[1] = 1.0f;
        gpu.colorAndFade[2] = 1.0f;
        gpu.colorAndFade[3] = 1.0f;
        out.push_back(gpu);
    }

    return out;
}

bool WorldIndex::SaveToFile(const std::filesystem::path& path) const
{
    ByteWriter writer;

    // 1. Base models
    writer.WritePod(static_cast<std::uint32_t>(models.size()));
    for (const IndexedBaseModel& m : models)
    {
        writer.WritePod(m.baseFormId);
        writer.WritePod(static_cast<std::uint8_t>(m.kind));
        writer.WriteString(m.editorId);
        writer.WriteString(m.modelPath);
        writer.WritePod(m.localBounds.min);
        writer.WritePod(m.localBounds.max);
    }

    // 2. StaticModelExtra array (parallel to models when populated)
    writer.WritePod(static_cast<std::uint32_t>(staticExtras.size()));
    for (const StaticModelExtra& ex : staticExtras)
    {
        writer.WriteString(ex.lodMeshPath);
        writer.WritePod(ex.directionalMaterialId);
        writer.WritePod(ex.directionalMaxAngle);
        const std::uint8_t extraFlags =
            (ex.hasDistantLodFlag ? 1u : 0u) |
            (ex.isDirectionalSnow ? 2u : 0u);
        writer.WritePod(extraFlags);
        writer.WritePod(static_cast<std::uint32_t>(ex.alternateTextures.size()));
        for (const AlternateTextureSlot& alt : ex.alternateTextures)
        {
            writer.WriteString(alt.shapeName);
            writer.WritePod(alt.shapeIndex);
            writer.WritePod(alt.textureSetFormId);
        }
    }

    // 3. IndexedTextureSet map (sorted by FormId for deterministic output)
    {
        std::vector<const IndexedTextureSet*> sortedTxst;
        sortedTxst.reserve(textureSets.size());
        for (const auto& [fid, tx] : textureSets)
        {
            (void)fid;
            sortedTxst.push_back(&tx);
        }
        std::sort(sortedTxst.begin(), sortedTxst.end(), [](const auto* a, const auto* b) {
            return a->formId < b->formId;
        });
        writer.WritePod(static_cast<std::uint32_t>(sortedTxst.size()));
        for (const IndexedTextureSet* tx : sortedTxst)
        {
            writer.WritePod(tx->formId);
            writer.WriteString(tx->diffusePath);
            writer.WriteString(tx->normalPath);
            writer.WriteString(tx->rmaosOrSpecPath);
            writer.WriteString(tx->glowOrEnvPath);
            writer.WritePod(tx->flags);
        }
    }

    // 4. IndexedLandTexture map (sorted by FormId)
    {
        std::vector<const IndexedLandTexture*> sortedLtex;
        sortedLtex.reserve(landTextures.size());
        for (const auto& [fid, lt] : landTextures)
        {
            (void)fid;
            sortedLtex.push_back(&lt);
        }
        std::sort(sortedLtex.begin(), sortedLtex.end(), [](const auto* a, const auto* b) {
            return a->formId < b->formId;
        });
        writer.WritePod(static_cast<std::uint32_t>(sortedLtex.size()));
        for (const IndexedLandTexture* lt : sortedLtex)
        {
            writer.WritePod(lt->formId);
            writer.WritePod(lt->textureSetFormId);
            writer.WritePod(lt->friction);
            writer.WritePod(lt->restitution);
            writer.WritePod(lt->specularExponent);
            writer.WriteString(lt->editorId);
            writer.WritePod(static_cast<std::uint32_t>(lt->grassFormIds.size()));
            for (const FormId gfid : lt->grassFormIds)
            {
                writer.WritePod(gfid);
            }
        }
    }

    // 5. GrassFormRecord array (Milestone 7, sorted by FormId for deterministic output)
    {
        std::vector<const GrassFormRecord*> sortedGrass;
        sortedGrass.reserve(grassForms.size());
        for (const GrassFormRecord& gr : grassForms)
        {
            sortedGrass.push_back(&gr);
        }
        std::sort(sortedGrass.begin(), sortedGrass.end(), [](const auto* a, const auto* b) {
            return a->formId < b->formId;
        });
        writer.WritePod(static_cast<std::uint32_t>(sortedGrass.size()));
        for (const GrassFormRecord* gr : sortedGrass)
        {
            writer.WritePod(gr->formId);
            writer.WriteString(gr->editorId);
            writer.WriteString(gr->modelPath);
            writer.WritePod(gr->density);
            writer.WritePod(gr->minSlope);
            writer.WritePod(gr->maxSlope);
            writer.WritePod(gr->unitsFromWater);
            writer.WritePod(gr->unitsFromWaterType);
            writer.WritePod(gr->posRange);
            writer.WritePod(gr->heightRange);
            writer.WritePod(gr->colorRange);
            writer.WritePod(gr->wavePeriod);
            writer.WritePod(gr->flags);
        }
    }

    // 6. Worldspace sections
    writer.WritePod(static_cast<std::uint32_t>(worldspaces.size()));
    for (const WorldspaceSection& ws : worldspaces)
    {
        writer.WritePod(ws.worldspaceId);
        writer.WriteString(ws.editorId);
        writer.WritePod(ws.defaultLandHeight);
        writer.WritePod(ws.defaultWaterHeight);
        writer.WritePod(ws.parentWorldspaceId);
        writer.WritePod(ws.parentUseFlags);
        writer.WritePod(static_cast<std::uint8_t>(ws.hasDefaultHeights ? 1u : 0u));
        writer.WritePod(ws.parentMapScale);
        writer.WritePod(ws.parentOffset);

        // Trees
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

        // Static Objects
        writer.WritePod(ws.staticMinCell);
        writer.WritePod(ws.staticMaxCell);
        writer.WritePod(static_cast<std::uint32_t>(ws.staticCells.size()));
        for (const WorldCellBucket& c : ws.staticCells)
        {
            writer.WritePod(c.cell);
            writer.WritePod(c.firstPlacement);
            writer.WritePod(c.placementCount);
            writer.WritePod(c.bounds.min);
            writer.WritePod(c.bounds.max);
        }
        writer.WritePod(static_cast<std::uint32_t>(ws.staticPlacements.size()));
        for (const WorldPlacement& p : ws.staticPlacements)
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

        // Distant VFX (Milestone 5B)
        writer.WritePod(ws.vfxMinCell);
        writer.WritePod(ws.vfxMaxCell);
        writer.WritePod(static_cast<std::uint32_t>(ws.vfxCells.size()));
        for (const WorldCellBucket& c : ws.vfxCells)
        {
            writer.WritePod(c.cell);
            writer.WritePod(c.firstPlacement);
            writer.WritePod(c.placementCount);
            writer.WritePod(c.bounds.min);
            writer.WritePod(c.bounds.max);
        }
        writer.WritePod(static_cast<std::uint32_t>(ws.vfxPlacements.size()));
        for (const WorldPlacement& p : ws.vfxPlacements)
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

        // Distant Point Lights (Milestone 5A)
        writer.WritePod(static_cast<std::uint32_t>(ws.lightPlacements.size()));
        for (const WorldLightPlacement& lp : ws.lightPlacements)
        {
            writer.WritePod(lp.refFormId);
            writer.WritePod(lp.baseFormId);
            writer.WritePod(lp.enableParentFormId);
            writer.WritePod(lp.cell);
            writer.WritePod(lp.position);
            writer.WritePod(lp.radius);
            writer.WritePod(lp.fade);
            writer.WritePod(lp.colorRgba8);
            writer.WritePod(lp.flags);
            writer.WritePod(lp.lightFlags);
        }

        // Landscape cells (compact + LZ4 compressed)
        WriteLandCellsSection(writer, ws.landCells);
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

    const std::filesystem::path tmpPath = AppendPathSuffix(path, ".tmp");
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

    // 1. Base models
    std::uint32_t modelCount = 0u;
    if (!reader.ReadPod(modelCount) || modelCount > 2000000u)
    {
        return std::nullopt;
    }
    idx.models.resize(modelCount);
    for (IndexedBaseModel& m : idx.models)
    {
        std::uint8_t kindByte = 0u;
        if (!reader.ReadPod(m.baseFormId) ||
            !reader.ReadPod(kindByte) ||
            !reader.ReadString(m.editorId) ||
            !reader.ReadString(m.modelPath) ||
            !reader.ReadPod(m.localBounds.min) ||
            !reader.ReadPod(m.localBounds.max))
        {
            return std::nullopt;
        }
        m.kind = static_cast<BaseFormKind>(kindByte);
    }

    // 2. StaticModelExtra
    std::uint32_t extraCount = 0u;
    if (!reader.ReadPod(extraCount) || extraCount > 2000000u)
    {
        return std::nullopt;
    }
    idx.staticExtras.resize(extraCount);
    for (StaticModelExtra& ex : idx.staticExtras)
    {
        std::uint8_t extraFlags = 0u;
        std::uint32_t altCount = 0u;
        if (!reader.ReadString(ex.lodMeshPath) ||
            !reader.ReadPod(ex.directionalMaterialId) ||
            !reader.ReadPod(ex.directionalMaxAngle) ||
            !reader.ReadPod(extraFlags) ||
            !reader.ReadPod(altCount) ||
            altCount > 10000u)
        {
            return std::nullopt;
        }
        ex.hasDistantLodFlag = (extraFlags & 1u) != 0u;
        ex.isDirectionalSnow = (extraFlags & 2u) != 0u;
        ex.alternateTextures.resize(altCount);
        for (AlternateTextureSlot& alt : ex.alternateTextures)
        {
            if (!reader.ReadString(alt.shapeName) ||
                !reader.ReadPod(alt.shapeIndex) ||
                !reader.ReadPod(alt.textureSetFormId))
            {
                return std::nullopt;
            }
        }
    }

    // 3. IndexedTextureSet map
    std::uint32_t txstCount = 0u;
    if (!reader.ReadPod(txstCount) || txstCount > 2000000u)
    {
        return std::nullopt;
    }
    idx.textureSets.reserve(txstCount);
    for (std::uint32_t i = 0u; i < txstCount; ++i)
    {
        IndexedTextureSet tx{};
        if (!reader.ReadPod(tx.formId) ||
            !reader.ReadString(tx.diffusePath) ||
            !reader.ReadString(tx.normalPath) ||
            !reader.ReadString(tx.rmaosOrSpecPath) ||
            !reader.ReadString(tx.glowOrEnvPath) ||
            !reader.ReadPod(tx.flags))
        {
            return std::nullopt;
        }
        idx.textureSets.emplace(tx.formId, std::move(tx));
    }

    // 4. IndexedLandTexture map
    std::uint32_t ltexCount = 0u;
    if (!reader.ReadPod(ltexCount) || ltexCount > 2000000u)
    {
        return std::nullopt;
    }
    idx.landTextures.reserve(ltexCount);
    for (std::uint32_t i = 0u; i < ltexCount; ++i)
    {
        IndexedLandTexture lt{};
        std::uint32_t grassIdCount = 0u;
        if (!reader.ReadPod(lt.formId) ||
            !reader.ReadPod(lt.textureSetFormId) ||
            !reader.ReadPod(lt.friction) ||
            !reader.ReadPod(lt.restitution) ||
            !reader.ReadPod(lt.specularExponent) ||
            !reader.ReadString(lt.editorId) ||
            !reader.ReadPod(grassIdCount) ||
            grassIdCount > 10000u)
        {
            return std::nullopt;
        }
        lt.grassFormIds.resize(grassIdCount);
        for (FormId& gfid : lt.grassFormIds)
        {
            if (!reader.ReadPod(gfid))
            {
                return std::nullopt;
            }
        }
        idx.landTextures.emplace(lt.formId, std::move(lt));
    }

    // 5. GrassFormRecord array (Milestone 7)
    std::uint32_t grassCount = 0u;
    if (!reader.ReadPod(grassCount) || grassCount > 500000u)
    {
        return std::nullopt;
    }
    idx.grassForms.resize(grassCount);
    for (GrassFormRecord& gr : idx.grassForms)
    {
        if (!reader.ReadPod(gr.formId) ||
            !reader.ReadString(gr.editorId) ||
            !reader.ReadString(gr.modelPath) ||
            !reader.ReadPod(gr.density) ||
            !reader.ReadPod(gr.minSlope) ||
            !reader.ReadPod(gr.maxSlope) ||
            !reader.ReadPod(gr.unitsFromWater) ||
            !reader.ReadPod(gr.unitsFromWaterType) ||
            !reader.ReadPod(gr.posRange) ||
            !reader.ReadPod(gr.heightRange) ||
            !reader.ReadPod(gr.colorRange) ||
            !reader.ReadPod(gr.wavePeriod) ||
            !reader.ReadPod(gr.flags))
        {
            return std::nullopt;
        }
    }

    // 6. Worldspace sections
    std::uint32_t wsCount = 0u;
    if (!reader.ReadPod(wsCount) || wsCount > 100000u)
    {
        return std::nullopt;
    }
    idx.worldspaces.resize(wsCount);

    auto readCells = [&](std::vector<WorldCellBucket>& dst) -> bool {
        std::uint32_t cellCount = 0u;
        if (!reader.ReadPod(cellCount) || cellCount > 5000000u) return false;
        dst.resize(cellCount);
        for (WorldCellBucket& c : dst)
        {
            if (!reader.ReadPod(c.cell) ||
                !reader.ReadPod(c.firstPlacement) ||
                !reader.ReadPod(c.placementCount) ||
                !reader.ReadPod(c.bounds.min) ||
                !reader.ReadPod(c.bounds.max))
            {
                return false;
            }
        }
        return true;
    };

    auto readPlacements = [&](std::vector<WorldPlacement>& dst) -> bool {
        std::uint32_t plCount = 0u;
        if (!reader.ReadPod(plCount) || plCount > 50000000u) return false;
        dst.resize(plCount);
        for (WorldPlacement& p : dst)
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
                return false;
            }
        }
        return true;
    };

    auto readLights = [&](std::vector<WorldLightPlacement>& dst) -> bool {
        std::uint32_t lightCount = 0u;
        if (!reader.ReadPod(lightCount) || lightCount > 5000000u) return false;
        dst.resize(lightCount);
        for (WorldLightPlacement& lp : dst)
        {
            if (!reader.ReadPod(lp.refFormId) ||
                !reader.ReadPod(lp.baseFormId) ||
                !reader.ReadPod(lp.enableParentFormId) ||
                !reader.ReadPod(lp.cell) ||
                !reader.ReadPod(lp.position) ||
                !reader.ReadPod(lp.radius) ||
                !reader.ReadPod(lp.fade) ||
                !reader.ReadPod(lp.colorRgba8) ||
                !reader.ReadPod(lp.flags) ||
                !reader.ReadPod(lp.lightFlags))
            {
                return false;
            }
        }
        return true;
    };

    for (WorldspaceSection& ws : idx.worldspaces)
    {
        std::uint8_t hasDefHeightsByte = 0u;
        if (!reader.ReadPod(ws.worldspaceId) ||
            !reader.ReadString(ws.editorId) ||
            !reader.ReadPod(ws.defaultLandHeight) ||
            !reader.ReadPod(ws.defaultWaterHeight) ||
            !reader.ReadPod(ws.parentWorldspaceId) ||
            !reader.ReadPod(ws.parentUseFlags) ||
            !reader.ReadPod(hasDefHeightsByte) ||
            !reader.ReadPod(ws.parentMapScale) ||
            !reader.ReadPod(ws.parentOffset) ||
            !reader.ReadPod(ws.minCell) ||
            !reader.ReadPod(ws.maxCell) ||
            !readCells(ws.cells) ||
            !readPlacements(ws.placements) ||
            !reader.ReadPod(ws.staticMinCell) ||
            !reader.ReadPod(ws.staticMaxCell) ||
            !readCells(ws.staticCells) ||
            !readPlacements(ws.staticPlacements) ||
            !reader.ReadPod(ws.vfxMinCell) ||
            !reader.ReadPod(ws.vfxMaxCell) ||
            !readCells(ws.vfxCells) ||
            !readPlacements(ws.vfxPlacements) ||
            !readLights(ws.lightPlacements) ||
            !ReadLandCellsSection(reader, ws.landCells))
        {
            return std::nullopt;
        }
        ws.hasDefaultHeights = (hasDefHeightsByte != 0u);
    }

    if (!reader.AtEnd())
    {
        return std::nullopt;
    }
    return idx;
}

} // namespace streamlod
