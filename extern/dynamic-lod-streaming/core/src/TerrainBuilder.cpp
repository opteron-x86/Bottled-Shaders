#include "streamlod/TerrainBuilder.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <system_error>
#include <unordered_map>

#include "streamlod/BsaArchive.h"
#include "streamlod/Decompress.h"
#include "streamlod/PathUtf8.h"
#include "streamlod/PbrCatalog.h"
#include "streamlod/WorldIndex.h"

namespace streamlod
{
namespace
{
constexpr std::uint32_t kAtlasFlagLz4 = 1u << 0;

struct TerrainAtlasFileHeader
{
    std::uint32_t magic = WorldTerrainAtlas::kMagic;
    std::uint32_t formatVersion = WorldTerrainAtlas::kFormatVersion;
    std::uint32_t payloadCrc32 = 0u;
    std::uint32_t flags = 0u;
    std::uint64_t uncompressedSize = 0u;
};
static_assert(sizeof(TerrainAtlasFileHeader) == 24);

class AtlasByteWriter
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

class AtlasByteReader
{
public:
    explicit AtlasByteReader(std::span<const std::uint8_t> data) noexcept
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

    [[nodiscard]] bool ReadBytes(void* dst, std::size_t len) noexcept
    {
        if (len > data_.size() - offset_)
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
        if (!ReadPod(len) || len > data_.size() - offset_)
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

[[nodiscard]] bool EndsWithIgnoreCaseAscii(std::string_view s, std::string_view suffix) noexcept
{
    if (s.size() < suffix.size()) return false;
    const std::size_t off = s.size() - suffix.size();
    for (std::size_t i = 0; i < suffix.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(s[off + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i])))
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool IsPbrTexturePath(std::string_view path)
{
    return NormalizeVfsPath(path).starts_with("textures\\pbr\\");
}

[[nodiscard]] std::uint8_t PackNormComponent(float v) noexcept
{
    const float clamped = std::clamp(v * 0.5f + 0.5f, 0.0f, 1.0f);
    return static_cast<std::uint8_t>(std::lround(clamped * 255.0f));
}

// Quantizes 4 non-negative weights into 4 uint8 values summing to EXACTLY 255
// using largest-remainder rounding.
[[nodiscard]] std::array<std::uint8_t, 4> QuantizeWeights255(const std::array<float, 4>& raw) noexcept
{
    float sum = 0.0f;
    std::array<float, 4> w{};
    for (std::size_t i = 0; i < 4u; ++i)
    {
        w[i] = std::max(0.0f, std::isfinite(raw[i]) ? raw[i] : 0.0f);
        sum += w[i];
    }
    if (sum <= 1e-6f)
    {
        return { 255u, 0u, 0u, 0u };
    }

    const float invSum = 255.0f / sum;
    std::array<std::uint8_t, 4> q{};
    std::array<float, 4> frac{};
    int total = 0;
    for (std::size_t i = 0; i < 4u; ++i)
    {
        const float scaled = w[i] * invSum;
        const int fl = std::clamp(static_cast<int>(std::floor(scaled)), 0, 255);
        q[i] = static_cast<std::uint8_t>(fl);
        frac[i] = scaled - static_cast<float>(fl);
        total += fl;
    }

    int rem = 255 - total;
    while (rem > 0)
    {
        std::size_t best = 0u;
        float bestFrac = -1.0f;
        for (std::size_t i = 0; i < 4u; ++i)
        {
            if (q[i] < 255u && frac[i] > bestFrac)
            {
                bestFrac = frac[i];
                best = i;
            }
        }
        ++q[best];
        frac[best] = -1.0f;
        --rem;
    }
    return q;
}

[[nodiscard]] float SampleCellArrayBilinear(
    const std::array<float, kLandVertCount>& grid,
    float fx,
    float fy) noexcept
{
    const float cx = std::clamp(fx, 0.0f, 32.0f);
    const float cy = std::clamp(fy, 0.0f, 32.0f);
    const std::uint32_t x0 = std::min<std::uint32_t>(static_cast<std::uint32_t>(cx), 31u);
    const std::uint32_t y0 = std::min<std::uint32_t>(static_cast<std::uint32_t>(cy), 31u);
    const std::uint32_t x1 = x0 + 1u;
    const std::uint32_t y1 = y0 + 1u;
    const float tx = cx - static_cast<float>(x0);
    const float ty = cy - static_cast<float>(y0);

    const float h00 = grid[y0 * kLandVertsPerSide + x0];
    const float h10 = grid[y0 * kLandVertsPerSide + x1];
    const float h01 = grid[y1 * kLandVertsPerSide + x0];
    const float h11 = grid[y1 * kLandVertsPerSide + x1];

    const float h0 = h00 + (h10 - h00) * tx;
    const float h1 = h01 + (h11 - h01) * tx;
    return h0 + (h1 - h0) * ty;
}

[[nodiscard]] Vec3 SampleCellNormalBilinear(
    const std::array<std::int8_t, kLandVertCount * 3u>& normals,
    float fx,
    float fy) noexcept
{
    const float cx = std::clamp(fx, 0.0f, 32.0f);
    const float cy = std::clamp(fy, 0.0f, 32.0f);
    const std::uint32_t x0 = std::min<std::uint32_t>(static_cast<std::uint32_t>(cx), 31u);
    const std::uint32_t y0 = std::min<std::uint32_t>(static_cast<std::uint32_t>(cy), 31u);
    const std::uint32_t x1 = x0 + 1u;
    const std::uint32_t y1 = y0 + 1u;
    const float tx = cx - static_cast<float>(x0);
    const float ty = cy - static_cast<float>(y0);

    auto readN = [&](std::uint32_t x, std::uint32_t y) noexcept -> Vec3 {
        const std::size_t off = (static_cast<std::size_t>(y) * kLandVertsPerSide + x) * 3u;
        return {
            static_cast<float>(normals[off + 0u]),
            static_cast<float>(normals[off + 1u]),
            static_cast<float>(normals[off + 2u])
        };
    };

    const Vec3 n00 = readN(x0, y0);
    const Vec3 n10 = readN(x1, y0);
    const Vec3 n01 = readN(x0, y1);
    const Vec3 n11 = readN(x1, y1);
    const Vec3 n0 = n00 + (n10 - n00) * tx;
    const Vec3 n1 = n01 + (n11 - n01) * tx;
    Vec3 n = Normalize(n0 + (n1 - n0) * ty, { 0.0f, 0.0f, 1.0f });
    if (n.z < 0.0f)
    {
        n.z = -n.z;
    }
    return n;
}

[[nodiscard]] std::array<std::uint8_t, 3> SampleCellColorBilinear(
    const std::array<std::uint8_t, kLandVertCount * 3u>& colors,
    float fx,
    float fy) noexcept
{
    const float cx = std::clamp(fx, 0.0f, 32.0f);
    const float cy = std::clamp(fy, 0.0f, 32.0f);
    const std::uint32_t x0 = std::min<std::uint32_t>(static_cast<std::uint32_t>(cx), 31u);
    const std::uint32_t y0 = std::min<std::uint32_t>(static_cast<std::uint32_t>(cy), 31u);
    const std::uint32_t x1 = x0 + 1u;
    const std::uint32_t y1 = y0 + 1u;
    const float tx = cx - static_cast<float>(x0);
    const float ty = cy - static_cast<float>(y0);

    std::array<std::uint8_t, 3> out{};
    for (std::size_t c = 0; c < 3u; ++c)
    {
        const float c00 = static_cast<float>(colors[(y0 * kLandVertsPerSide + x0) * 3u + c]);
        const float c10 = static_cast<float>(colors[(y0 * kLandVertsPerSide + x1) * 3u + c]);
        const float c01 = static_cast<float>(colors[(y1 * kLandVertsPerSide + x0) * 3u + c]);
        const float c11 = static_cast<float>(colors[(y1 * kLandVertsPerSide + x1) * 3u + c]);
        const float c0 = c00 + (c10 - c00) * tx;
        const float c1 = c01 + (c11 - c01) * tx;
        const float v = c0 + (c1 - c0) * ty;
        out[c] = static_cast<std::uint8_t>(std::clamp<int>(static_cast<int>(std::lround(v)), 0, 255));
    }
    return out;
}
} // namespace

float WorldTerrainAtlas::SampleHeightWorld(float worldX, float worldY) const noexcept
{
    if (!IsValid() || samplesPerCell == 0u)
    {
        return defaultLandHeight;
    }

    const float scale = static_cast<float>(samplesPerCell) * kInvCellSize;
    const float gx = std::clamp((worldX - WorldOriginX()) * scale, 0.0f, static_cast<float>(width - 1u));
    const float gy = std::clamp((worldY - WorldOriginY()) * scale, 0.0f, static_cast<float>(height - 1u));

    const std::uint32_t x0 = std::min<std::uint32_t>(static_cast<std::uint32_t>(gx), width - 2u);
    const std::uint32_t y0 = std::min<std::uint32_t>(static_cast<std::uint32_t>(gy), height - 2u);
    const std::uint32_t x1 = x0 + 1u;
    const std::uint32_t y1 = y0 + 1u;
    const float tx = gx - static_cast<float>(x0);
    const float ty = gy - static_cast<float>(y0);

    const float range = maxHeight - minHeight;
    const auto decode = [&](std::uint32_t x, std::uint32_t y) noexcept -> float {
        const std::uint16_t q = heightU16[static_cast<std::size_t>(y) * width + x];
        return minHeight + (static_cast<float>(q) * (1.0f / 65535.0f)) * range;
    };

    const float h00 = decode(x0, y0);
    const float h10 = decode(x1, y0);
    const float h01 = decode(x0, y1);
    const float h11 = decode(x1, y1);

    const float h0 = h00 + (h10 - h00) * tx;
    const float h1 = h01 + (h11 - h01) * tx;
    return h0 + (h1 - h0) * ty;
}

bool WorldTerrainAtlas::HasLandAtCell(std::int32_t cellX, std::int32_t cellY) const noexcept
{
    if (!IsValid() || samplesPerCell == 0u)
    {
        return false;
    }
    if (cellX < minCell.x || cellX > maxCell.x || cellY < minCell.y || cellY > maxCell.y)
    {
        return false;
    }

    const std::uint32_t baseX = static_cast<std::uint32_t>(cellX - minCell.x) * samplesPerCell;
    const std::uint32_t baseY = static_cast<std::uint32_t>(cellY - minCell.y) * samplesPerCell;
    if (samplesPerCell >= 2u)
    {
        const std::uint32_t gx = baseX + (samplesPerCell / 2u);
        const std::uint32_t gy = baseY + (samplesPerCell / 2u);
        if (gx >= width || gy >= height)
        {
            return false;
        }
        const std::size_t idx = static_cast<std::size_t>(gy) * width + gx;
        return vertexColorRgba8[idx * 4u + 3u] >= 128u;
    }

    if (baseX + 1u >= width || baseY + 1u >= height)
    {
        return false;
    }
    const auto cornerValid = [&](std::uint32_t gx, std::uint32_t gy) noexcept -> bool {
        const std::size_t idx = static_cast<std::size_t>(gy) * width + gx;
        return vertexColorRgba8[idx * 4u + 3u] >= 128u;
    };
    return cornerValid(baseX, baseY) &&
           cornerValid(baseX + 1u, baseY) &&
           cornerValid(baseX, baseY + 1u) &&
           cornerValid(baseX + 1u, baseY + 1u);
}

float WorldTerrainAtlas::ComputeLandCoverageFraction(
    float minX,
    float minY,
    float maxX,
    float maxY) const noexcept
{
    if (!IsValid() || samplesPerCell == 0u ||
        !std::isfinite(minX) || !std::isfinite(minY) ||
        !std::isfinite(maxX) || !std::isfinite(maxY))
    {
        return 0.0f;
    }

    const float x0 = std::min(minX, maxX);
    const float x1 = std::max(minX, maxX);
    const float y0 = std::min(minY, maxY);
    const float y1 = std::max(minY, maxY);

    constexpr double kInvCell = 1.0 / static_cast<double>(kCellSize);
    const double dx0 = std::floor(static_cast<double>(x0) * kInvCell);
    const double dx1 = (x1 - x0 <= 1e-4f)
        ? dx0
        : std::max(dx0, std::ceil(static_cast<double>(x1) * kInvCell) - 1.0);
    const double dy0 = std::floor(static_cast<double>(y0) * kInvCell);
    const double dy1 = (y1 - y0 <= 1e-4f)
        ? dy0
        : std::max(dy0, std::ceil(static_cast<double>(y1) * kInvCell) - 1.0);

    const double totalCellsD = (dx1 - dx0 + 1.0) * (dy1 - dy0 + 1.0);
    if (!std::isfinite(totalCellsD) || totalCellsD <= 0.0)
    {
        return 0.0f;
    }

    const double ovX0D = std::max(dx0, static_cast<double>(minCell.x));
    const double ovX1D = std::min(dx1, static_cast<double>(maxCell.x));
    const double ovY0D = std::max(dy0, static_cast<double>(minCell.y));
    const double ovY1D = std::min(dy1, static_cast<double>(maxCell.y));
    if (ovX0D > ovX1D || ovY0D > ovY1D)
    {
        return 0.0f;
    }

    const std::int32_t ovX0 = static_cast<std::int32_t>(ovX0D);
    const std::int32_t ovX1 = static_cast<std::int32_t>(ovX1D);
    const std::int32_t ovY0 = static_cast<std::int32_t>(ovY0D);
    const std::int32_t ovY1 = static_cast<std::int32_t>(ovY1D);

    std::uint64_t covered = 0u;
    for (std::int32_t cy = ovY0; cy <= ovY1; ++cy)
    {
        for (std::int32_t cx = ovX0; cx <= ovX1; ++cx)
        {
            if (HasLandAtCell(cx, cy))
            {
                ++covered;
            }
        }
    }

    return static_cast<float>(std::clamp(static_cast<double>(covered) / totalCellsD, 0.0, 1.0));
}

bool TerrainBuilder::DecodeVhgtHeights(
    std::span<const std::uint8_t> vhgtPayload,
    std::array<float, kLandVertCount>& outHeights) noexcept
{
    if (vhgtPayload.size() < sizeof(float) + kLandVertCount)
    {
        return false;
    }

    float baseOffset = 0.0f;
    std::memcpy(&baseOffset, vhgtPayload.data(), sizeof(baseOffset));
    if (!std::isfinite(baseOffset))
    {
        return false;
    }

    float rowBase = baseOffset;
    std::size_t srcIdx = sizeof(float);
    for (std::uint32_t y = 0u; y < kLandVertsPerSide; ++y)
    {
        rowBase += static_cast<float>(static_cast<std::int8_t>(vhgtPayload[srcIdx++]));
        float col = rowBase;
        outHeights[y * kLandVertsPerSide] = col * 8.0f;
        for (std::uint32_t x = 1u; x < kLandVertsPerSide; ++x)
        {
            col += static_cast<float>(static_cast<std::int8_t>(vhgtPayload[srcIdx++]));
            outHeights[y * kLandVertsPerSide + x] = col * 8.0f;
        }
    }
    return true;
}

WorldTerrainAtlas TerrainBuilder::BuildWorldTerrain(
    const WorldspaceSection& worldspace,
    const std::unordered_map<FormId, IndexedLandTexture>& landTextures,
    const std::unordered_map<FormId, IndexedTextureSet>& textureSets,
    const TruePbrCatalog* pbrCatalog,
    const TerrainBuildOptions& options)
{
    WorldTerrainAtlas atlas{};
    atlas.worldspaceId = worldspace.worldspaceId;
    atlas.defaultLandHeight = std::isfinite(worldspace.defaultLandHeight) ? worldspace.defaultLandHeight : -2048.0f;
    atlas.defaultWaterHeight = std::isfinite(worldspace.defaultWaterHeight) ? worldspace.defaultWaterHeight : 0.0f;
    atlas.samplesPerCell = std::clamp<std::uint32_t>(options.samplesPerCell == 0u ? 32u : options.samplesPerCell, 1u, 32u);

    if (worldspace.landCells.empty())
    {
        return atlas;
    }

    // 1. Filter outlier cells around the median cell coordinate so stray mod test cells
    //    (e.g. (+500, +500)) never blow up atlas dimensions.
    std::vector<const LandCellData*> activeCells;
    activeCells.reserve(worldspace.landCells.size());
    std::vector<std::int32_t> xs;
    std::vector<std::int32_t> ys;
    xs.reserve(worldspace.landCells.size());
    ys.reserve(worldspace.landCells.size());

    for (const LandCellData& lc : worldspace.landCells)
    {
        xs.push_back(lc.cell.x);
        ys.push_back(lc.cell.y);
    }

    std::nth_element(xs.begin(), xs.begin() + xs.size() / 2u, xs.end());
    std::nth_element(ys.begin(), ys.begin() + ys.size() / 2u, ys.end());
    const std::int32_t medianX = xs[xs.size() / 2u];
    const std::int32_t medianY = ys[ys.size() / 2u];

    const std::int32_t radius = options.maxOutlierRadiusCells > 0 ? options.maxOutlierRadiusCells : 256;
    for (const LandCellData& lc : worldspace.landCells)
    {
        if (std::abs(lc.cell.x - medianX) <= radius &&
            std::abs(lc.cell.y - medianY) <= radius)
        {
            activeCells.push_back(&lc);
        }
    }

    if (activeCells.empty())
    {
        return atlas;
    }

    // Sort deterministically by (y, x) so North/East cells consistently own shared seams.
    std::sort(activeCells.begin(), activeCells.end(), [](const LandCellData* a, const LandCellData* b) {
        if (a->cell.y != b->cell.y) return a->cell.y < b->cell.y;
        return a->cell.x < b->cell.x;
    });

    CellCoord minCell = activeCells.front()->cell;
    CellCoord maxCell = activeCells.front()->cell;
    for (const LandCellData* lc : activeCells)
    {
        minCell.x = std::min(minCell.x, lc->cell.x);
        minCell.y = std::min(minCell.y, lc->cell.y);
        maxCell.x = std::max(maxCell.x, lc->cell.x);
        maxCell.y = std::max(maxCell.y, lc->cell.y);
    }

    atlas.minCell = minCell;
    atlas.maxCell = maxCell;

    const std::uint32_t cellsX = atlas.CellsX();
    const std::uint32_t cellsY = atlas.CellsY();
    const std::uint32_t S = atlas.samplesPerCell;
    atlas.width = cellsX * S + 1u;
    atlas.height = cellsY * S + 1u;
    atlas.quadsX = cellsX * 2u;
    atlas.quadsY = cellsY * 2u;
    atlas.splatWidth = atlas.quadsX * WorldTerrainAtlas::kSplatSamplesPerQuad;
    atlas.splatHeight = atlas.quadsY * WorldTerrainAtlas::kSplatSamplesPerQuad;

    const std::size_t vertCount = static_cast<std::size_t>(atlas.width) * atlas.height;
    std::vector<float> worldHeights(vertCount, atlas.defaultLandHeight);
    std::vector<Vec3> worldNormals(vertCount, { 0.0f, 0.0f, 1.0f });
    std::vector<std::uint8_t> hasVnml(vertCount, 0u);

    atlas.vertexColorRgba8.assign(vertCount * 4u, 0u);
    for (std::size_t i = 0; i < vertCount; ++i)
    {
        atlas.vertexColorRgba8[i * 4u + 0u] = 255u;
        atlas.vertexColorRgba8[i * 4u + 1u] = 255u;
        atlas.vertexColorRgba8[i * 4u + 2u] = 255u;
        atlas.vertexColorRgba8[i * 4u + 3u] = 0u; // A = 0: ocean/default-height fill
    }

    // 2. Stitch heights, VNML normals, and VCLR vertex colors across all active LAND cells.
    const float invS = 32.0f / static_cast<float>(S);
    for (const LandCellData* lc : activeCells)
    {
        const std::uint32_t baseX = static_cast<std::uint32_t>(lc->cell.x - minCell.x) * S;
        const std::uint32_t baseY = static_cast<std::uint32_t>(lc->cell.y - minCell.y) * S;

        for (std::uint32_t ly = 0u; ly <= S; ++ly)
        {
            const float fy = static_cast<float>(ly) * invS;
            const std::uint32_t gy = baseY + ly;
            const std::size_t rowOff = static_cast<std::size_t>(gy) * atlas.width;

            for (std::uint32_t lx = 0u; lx <= S; ++lx)
            {
                const float fx = static_cast<float>(lx) * invS;
                const std::size_t idx = rowOff + baseX + lx;

                if (lc->hasHeights)
                {
                    const float h = (S == 32u)
                        ? lc->heights[ly * kLandVertsPerSide + lx]
                        : SampleCellArrayBilinear(lc->heights, fx, fy);
                    if (std::isfinite(h))
                    {
                        worldHeights[idx] = h;
                    }
                }

                if (lc->hasNormals)
                {
                    Vec3 n{};
                    if (S == 32u)
                    {
                        const std::size_t off = (static_cast<std::size_t>(ly) * kLandVertsPerSide + lx) * 3u;
                        n = Normalize({
                            static_cast<float>(lc->normals[off + 0u]),
                            static_cast<float>(lc->normals[off + 1u]),
                            static_cast<float>(lc->normals[off + 2u])
                        }, { 0.0f, 0.0f, 1.0f });
                        if (n.z < 0.0f) n.z = -n.z;
                    }
                    else
                    {
                        n = SampleCellNormalBilinear(lc->normals, fx, fy);
                    }
                    worldNormals[idx] = n;
                    hasVnml[idx] = 1u;
                }

                if (lc->hasColors)
                {
                    if (S == 32u)
                    {
                        const std::size_t off = (static_cast<std::size_t>(ly) * kLandVertsPerSide + lx) * 3u;
                        atlas.vertexColorRgba8[idx * 4u + 0u] = lc->colors[off + 0u];
                        atlas.vertexColorRgba8[idx * 4u + 1u] = lc->colors[off + 1u];
                        atlas.vertexColorRgba8[idx * 4u + 2u] = lc->colors[off + 2u];
                    }
                    else
                    {
                        const auto col = SampleCellColorBilinear(lc->colors, fx, fy);
                        atlas.vertexColorRgba8[idx * 4u + 0u] = col[0];
                        atlas.vertexColorRgba8[idx * 4u + 1u] = col[1];
                        atlas.vertexColorRgba8[idx * 4u + 2u] = col[2];
                    }
                }
                else
                {
                    atlas.vertexColorRgba8[idx * 4u + 0u] = 255u;
                    atlas.vertexColorRgba8[idx * 4u + 1u] = 255u;
                    atlas.vertexColorRgba8[idx * 4u + 2u] = 255u;
                }

                atlas.vertexColorRgba8[idx * 4u + 3u] = 255u; // Real LAND exists here
            }
        }
    }

    // 3. Compute [minHeight, maxHeight] and quantize heightU16 (DXGI_FORMAT_R16_UNORM).
    float minH = std::numeric_limits<float>::infinity();
    float maxH = -std::numeric_limits<float>::infinity();
    for (const float h : worldHeights)
    {
        if (std::isfinite(h))
        {
            minH = std::min(minH, h);
            maxH = std::max(maxH, h);
        }
    }
    if (!std::isfinite(minH) || !std::isfinite(maxH))
    {
        minH = atlas.defaultLandHeight;
        maxH = atlas.defaultLandHeight + 1.0f;
    }
    if (maxH - minH < 1.0f)
    {
        maxH = minH + 1.0f;
    }
    atlas.minHeight = minH;
    atlas.maxHeight = maxH;

    atlas.heightU16.resize(vertCount);
    const float invRange = 1.0f / (maxH - minH);
    for (std::size_t i = 0; i < vertCount; ++i)
    {
        const float t = std::clamp((worldHeights[i] - minH) * invRange, 0.0f, 1.0f);
        atlas.heightU16[i] = static_cast<std::uint16_t>(std::lround(t * 65535.0f));
    }

    // 4. Fill missing normals via smooth finite differences and pack RG8 normals.
    atlas.normalRg8.resize(vertCount * 2u);
    const float spacing = kCellSize / static_cast<float>(S);
    for (std::uint32_t y = 0u; y < atlas.height; ++y)
    {
        const std::uint32_t y0 = (y > 0u) ? (y - 1u) : 0u;
        const std::uint32_t y1 = (y + 1u < atlas.height) ? (y + 1u) : (atlas.height - 1u);
        const float dySpan = static_cast<float>(y1 - y0) * spacing;

        for (std::uint32_t x = 0u; x < atlas.width; ++x)
        {
            const std::size_t idx = static_cast<std::size_t>(y) * atlas.width + x;
            Vec3 n = worldNormals[idx];
            if (hasVnml[idx] == 0u)
            {
                const std::uint32_t x0 = (x > 0u) ? (x - 1u) : 0u;
                const std::uint32_t x1 = (x + 1u < atlas.width) ? (x + 1u) : (atlas.width - 1u);
                const float dxSpan = static_cast<float>(x1 - x0) * spacing;
                const float hL = worldHeights[static_cast<std::size_t>(y) * atlas.width + x0];
                const float hR = worldHeights[static_cast<std::size_t>(y) * atlas.width + x1];
                const float hD = worldHeights[static_cast<std::size_t>(y0) * atlas.width + x];
                const float hU = worldHeights[static_cast<std::size_t>(y1) * atlas.width + x];
                const float dhdx = (dxSpan > 0.0f) ? ((hR - hL) / dxSpan) : 0.0f;
                const float dhdy = (dySpan > 0.0f) ? ((hU - hD) / dySpan) : 0.0f;
                n = Normalize({ -dhdx, -dhdy, 1.0f }, { 0.0f, 0.0f, 1.0f });
            }
            atlas.normalRg8[idx * 2u + 0u] = PackNormComponent(n.x);
            atlas.normalRg8[idx * 2u + 1u] = PackNormComponent(n.y);
        }
    }

    // 5. Resolve materials (LTEX -> TXST + optional TruePbrCatalog), build per-quadrant top-4 palettes,
    //    and pack top-4 normalized splat weights summing to 255.
    std::unordered_map<FormId, std::uint16_t> ltexToMaterialIdx;

    auto resolveOrAddMaterial = [&](FormId rawLtexId) -> std::uint16_t {
        FormId effectiveId = rawLtexId;
        if (effectiveId == kInvalidFormId && landTextures.contains(kSkyrimDefaultLandTextureFormId))
        {
            effectiveId = kSkyrimDefaultLandTextureFormId;
        }
        if (const auto it = ltexToMaterialIdx.find(effectiveId); it != ltexToMaterialIdx.end())
        {
            return it->second;
        }
        if (atlas.materials.size() >= kInvalidTerrainMaterial)
        {
            return 0u;
        }

        TerrainLayerMaterial mat{};
        mat.landTextureFormId = effectiveId;
        mat.diffusePath = options.defaultDiffusePath;
        mat.normalPath = options.defaultNormalPath;
        mat.specularExponent = 30.0f;

        if (const auto ltIt = landTextures.find(effectiveId); ltIt != landTextures.end())
        {
            const IndexedLandTexture& lt = ltIt->second;
            if (lt.specularExponent > 0u)
            {
                mat.specularExponent = static_cast<float>(lt.specularExponent);
            }
            if (const auto txIt = textureSets.find(lt.textureSetFormId); txIt != textureSets.end())
            {
                const IndexedTextureSet& tx = txIt->second;
                if (!tx.diffusePath.empty())
                {
                    mat.diffusePath = tx.diffusePath;
                }
                if (!tx.normalPath.empty())
                {
                    mat.normalPath = tx.normalPath;
                }
                if (!tx.rmaosOrSpecPath.empty() &&
                    EndsWithIgnoreCaseAscii(tx.rmaosOrSpecPath, "_rmaos.dds"))
                {
                    mat.rmaosPath = tx.rmaosOrSpecPath;
                    mat.isTruePbr = true;
                }
            }
        }

        if (pbrCatalog && !mat.diffusePath.empty())
        {
            if (const TruePbrRule* rule = pbrCatalog->Match(mat.diffusePath))
            {
                mat.isTruePbr = true;
                mat.roughnessScale = rule->roughnessScale;
                mat.roughnessOffset = rule->roughnessOffset;
                if (!rule->diffusePath.empty() && !IsPbrTexturePath(mat.diffusePath))
                {
                    mat.diffusePath = rule->diffusePath;
                }
                if (!rule->normalPath.empty())
                {
                    mat.normalPath = rule->normalPath;
                }
                if (!rule->rmaosPath.empty())
                {
                    mat.rmaosPath = rule->rmaosPath;
                }
            }
        }

        const std::uint16_t matIdx = static_cast<std::uint16_t>(atlas.materials.size());
        atlas.materials.push_back(std::move(mat));
        ltexToMaterialIdx.emplace(effectiveId, matIdx);
        return matIdx;
    };

    const std::uint16_t defaultMatIdx = resolveOrAddMaterial(kInvalidFormId);

    atlas.quadPalettes.assign(static_cast<std::size_t>(atlas.quadsX) * atlas.quadsY, TerrainQuadPalette{});
    for (TerrainQuadPalette& pal : atlas.quadPalettes)
    {
        pal.layerIndices[0] = defaultMatIdx;
    }

    const std::size_t splatCount = static_cast<std::size_t>(atlas.splatWidth) * atlas.splatHeight;
    atlas.splatWeightsRgba8.assign(splatCount * 4u, 0u);
    for (std::size_t i = 0; i < splatCount; ++i)
    {
        atlas.splatWeightsRgba8[i * 4u + 0u] = 255u;
    }

    for (const LandCellData* lc : activeCells)
    {
        const std::uint32_t cellRelX = static_cast<std::uint32_t>(lc->cell.x - minCell.x);
        const std::uint32_t cellRelY = static_cast<std::uint32_t>(lc->cell.y - minCell.y);

        for (std::uint8_t q = 0u; q < 4u; ++q)
        {
            const std::uint32_t qxOff = (q & 1u);
            const std::uint32_t qyOff = (q >> 1u);
            const std::uint32_t gxQuad = cellRelX * 2u + qxOff;
            const std::uint32_t gyQuad = cellRelY * 2u + qyOff;

            // Gather alpha layers for this quadrant sorted ascending by layerIndex (Creation Engine painter's order).
            std::vector<const LandQuadLayer*> qLayers;
            for (const LandQuadLayer& layer : lc->alphaLayers)
            {
                if (layer.quadrant == q)
                {
                    qLayers.push_back(&layer);
                }
            }
            std::stable_sort(qLayers.begin(), qLayers.end(), [](const LandQuadLayer* a, const LandQuadLayer* b) {
                return a->layerIndex < b->layerIndex;
            });

            const std::uint16_t baseMat = resolveOrAddMaterial(lc->baseTextures[q]);

            std::vector<std::uint16_t> layerMats;
            layerMats.reserve(qLayers.size());
            for (const LandQuadLayer* layer : qLayers)
            {
                layerMats.push_back(resolveOrAddMaterial(layer->landTextureFormId));
            }

            // Collect unique candidate materials in this quadrant and evaluate exact painter's blend
            // at all 9x9 splat vertices (step 2 over the 17x17 quadrant grid).
            std::vector<std::uint16_t> uniqueMats;
            uniqueMats.push_back(baseMat);
            for (const std::uint16_t m : layerMats)
            {
                if (std::find(uniqueMats.begin(), uniqueMats.end(), m) == uniqueMats.end())
                {
                    uniqueMats.push_back(m);
                }
            }

            const std::size_t numUnique = uniqueMats.size();
            auto localSlotOf = [&](std::uint16_t m) noexcept -> std::size_t {
                for (std::size_t i = 0; i < numUnique; ++i)
                {
                    if (uniqueMats[i] == m) return i;
                }
                return 0u;
            };

            std::vector<std::size_t> layerLocalSlots(qLayers.size(), 0u);
            for (std::size_t i = 0; i < qLayers.size(); ++i)
            {
                layerLocalSlots[i] = localSlotOf(layerMats[i]);
            }

            // Evaluate 9x9 sample grid: vertexWeights[vy9 * 9 + vx9][matLocal]
            std::vector<float> vertexWeights(81u * numUnique, 0.0f);
            std::vector<float> totalMatWeight(numUnique, 0.0f);

            for (std::uint32_t sy = 0u; sy < 9u; ++sy)
            {
                const std::uint32_t qvy = sy * 2u;
                for (std::uint32_t sx = 0u; sx < 9u; ++sx)
                {
                    const std::uint32_t qvx = sx * 2u;
                    const std::uint32_t vIdx = qvy * kLandQuadVertsPerSide + qvx;
                    float* dst = vertexWeights.data() + (sy * 9u + sx) * numUnique;

                    float remaining = 1.0f;
                    for (int li = static_cast<int>(qLayers.size()) - 1; li >= 0 && remaining > 1e-5f; --li)
                    {
                        const float alpha = static_cast<float>(qLayers[li]->weights[vIdx]) * (1.0f / 255.0f);
                        if (alpha <= 0.0f) continue;
                        const float contrib = remaining * alpha;
                        dst[layerLocalSlots[li]] += contrib;
                        totalMatWeight[layerLocalSlots[li]] += contrib;
                        remaining *= (1.0f - alpha);
                    }
                    if (remaining > 1e-5f)
                    {
                        dst[0] += remaining;
                        totalMatWeight[0] += remaining;
                    }
                }
            }

            // Pick top-4 materials by total quadrant coverage.
            std::vector<std::size_t> ranked(numUnique);
            for (std::size_t i = 0; i < numUnique; ++i) ranked[i] = i;
            std::sort(ranked.begin(), ranked.end(), [&](std::size_t a, std::size_t b) {
                if (std::abs(totalMatWeight[a] - totalMatWeight[b]) > 1e-5f)
                {
                    return totalMatWeight[a] > totalMatWeight[b];
                }
                return uniqueMats[a] < uniqueMats[b];
            });

            std::vector<std::uint16_t> chosenMats;
            chosenMats.reserve(4u);
            for (const std::size_t r : ranked)
            {
                if (totalMatWeight[r] <= 1e-6f && !chosenMats.empty())
                {
                    break;
                }
                chosenMats.push_back(uniqueMats[r]);
                if (chosenMats.size() == 4u)
                {
                    break;
                }
            }
            if (chosenMats.empty())
            {
                chosenMats.push_back(baseMat);
            }

            // Align palette slots with West/South neighbors so shared materials keep identical channels
            // across quadrant seams wherever possible.
            TerrainQuadPalette palette{};
            std::array<bool, 4> slotTaken{ false, false, false, false };
            std::vector<std::uint16_t> unplaced;

            auto tryMatchNeighbor = [&](std::uint32_t nx, std::uint32_t ny, std::uint16_t mat) -> int {
                const TerrainQuadPalette& np = atlas.quadPalettes[static_cast<std::size_t>(ny) * atlas.quadsX + nx];
                for (int s = 0; s < 4; ++s)
                {
                    if (np.layerIndices[s] == mat && !slotTaken[s])
                    {
                        return s;
                    }
                }
                return -1;
            };

            for (const std::uint16_t mat : chosenMats)
            {
                int preferred = -1;
                if (gxQuad > 0u)
                {
                    preferred = tryMatchNeighbor(gxQuad - 1u, gyQuad, mat);
                }
                if (preferred < 0 && gyQuad > 0u)
                {
                    preferred = tryMatchNeighbor(gxQuad, gyQuad - 1u, mat);
                }
                if (preferred >= 0)
                {
                    palette.layerIndices[preferred] = mat;
                    slotTaken[preferred] = true;
                }
                else
                {
                    unplaced.push_back(mat);
                }
            }
            for (const std::uint16_t mat : unplaced)
            {
                for (int s = 0; s < 4; ++s)
                {
                    if (!slotTaken[s])
                    {
                        palette.layerIndices[s] = mat;
                        slotTaken[s] = true;
                        break;
                    }
                }
            }

            atlas.quadPalettes[static_cast<std::size_t>(gyQuad) * atlas.quadsX + gxQuad] = palette;

            // Map palette slots back to uniqueMats indices for fast projection.
            std::array<std::size_t, 4> palToLocal{ numUnique, numUnique, numUnique, numUnique };
            for (std::size_t s = 0; s < 4u; ++s)
            {
                if (palette.layerIndices[s] != kInvalidTerrainMaterial)
                {
                    palToLocal[s] = localSlotOf(palette.layerIndices[s]);
                }
            }

            // Write dedicated unshared 9x9 splat weights for this quadrant directly into
            // [gxQuad * 9 .. gxQuad * 9 + 8] x [gyQuad * 9 .. gyQuad * 9 + 8] with zero neighbor overwrites.
            const std::uint32_t splatBaseX = gxQuad * WorldTerrainAtlas::kSplatSamplesPerQuad;
            const std::uint32_t splatBaseY = gyQuad * WorldTerrainAtlas::kSplatSamplesPerQuad;

            for (std::uint32_t sy = 0u; sy < WorldTerrainAtlas::kSplatSamplesPerQuad; ++sy)
            {
                for (std::uint32_t sx = 0u; sx < WorldTerrainAtlas::kSplatSamplesPerQuad; ++sx)
                {
                    const std::size_t gIdx =
                        static_cast<std::size_t>(splatBaseY + sy) * atlas.splatWidth + (splatBaseX + sx);

                    const float* srcW = vertexWeights.data() + (sy * 9u + sx) * numUnique;
                    std::array<float, 4> top4{ 0.0f, 0.0f, 0.0f, 0.0f };
                    for (std::size_t s = 0; s < 4u; ++s)
                    {
                        if (palToLocal[s] < numUnique)
                        {
                            top4[s] = srcW[palToLocal[s]];
                        }
                    }

                    const auto q4 = QuantizeWeights255(top4);
                    atlas.splatWeightsRgba8[gIdx * 4u + 0u] = q4[0];
                    atlas.splatWeightsRgba8[gIdx * 4u + 1u] = q4[1];
                    atlas.splatWeightsRgba8[gIdx * 4u + 2u] = q4[2];
                    atlas.splatWeightsRgba8[gIdx * 4u + 3u] = q4[3];
                }
            }
        }
    }

    return atlas;
}

std::optional<WorldTerrainAtlas> TerrainBuilder::BuildWorldTerrain(
    const WorldIndex& index,
    WorldspaceId worldspaceId,
    const TruePbrCatalog* pbrCatalog,
    const TerrainBuildOptions& options)
{
    if (index.NeedsParentCompositing(worldspaceId))
    {
        const auto composited = index.BuildCompositedWorldspace(worldspaceId);
        if (!composited || composited->landCells.empty())
        {
            return std::nullopt;
        }
        WorldTerrainAtlas atlas =
            BuildWorldTerrain(*composited, index.landTextures, index.textureSets, pbrCatalog, options);
        if (!atlas.IsValid())
        {
            return std::nullopt;
        }
        return atlas;
    }

    const WorldspaceSection* ws = index.FindWorldspace(worldspaceId);
    if (!ws || ws->landCells.empty())
    {
        return std::nullopt;
    }
    WorldTerrainAtlas atlas = BuildWorldTerrain(*ws, index.landTextures, index.textureSets, pbrCatalog, options);
    if (!atlas.IsValid())
    {
        return std::nullopt;
    }
    return atlas;
}

ContentHash TerrainBuilder::ComputeAtlasCacheKey(
    const ContentHash& loadOrderFingerprint,
    WorldspaceId worldspaceId,
    const TerrainBuildOptions& options)
{
    ContentHasher hasher;
    hasher.UpdateU32(WorldTerrainAtlas::kMagic);
    hasher.UpdateU32(WorldTerrainAtlas::kFormatVersion);
    hasher.Update(loadOrderFingerprint.bytes);
    hasher.UpdateU32(worldspaceId);
    hasher.UpdateU32(options.samplesPerCell);
    hasher.UpdateU32(static_cast<std::uint32_t>(options.maxOutlierRadiusCells));
    hasher.Update(options.defaultDiffusePath);
    hasher.Update(options.defaultNormalPath);
    return hasher.Finalize();
}

std::vector<std::uint8_t> TerrainBuilder::SerializeAtlas(const WorldTerrainAtlas& atlas)
{
    AtlasByteWriter writer;
    writer.WritePod(atlas.worldspaceId);
    writer.WritePod(atlas.minCell);
    writer.WritePod(atlas.maxCell);
    writer.WritePod(atlas.samplesPerCell);
    writer.WritePod(atlas.width);
    writer.WritePod(atlas.height);
    writer.WritePod(atlas.minHeight);
    writer.WritePod(atlas.maxHeight);
    writer.WritePod(atlas.defaultLandHeight);
    writer.WritePod(atlas.defaultWaterHeight);
    writer.WritePod(atlas.quadsX);
    writer.WritePod(atlas.quadsY);
    writer.WritePod(atlas.splatWidth);
    writer.WritePod(atlas.splatHeight);

    // Planar delta-encoded 16-bit heights (high-byte plane + low-byte plane) -> 100% lossless, much tighter LZ4.
    const std::uint32_t heightCount = static_cast<std::uint32_t>(atlas.heightU16.size());
    writer.WritePod(heightCount);
    if (heightCount > 0u)
    {
        std::vector<std::uint8_t> hiPlane(heightCount);
        std::vector<std::uint8_t> loPlane(heightCount);
        std::uint16_t prev = 0u;
        for (std::uint32_t i = 0u; i < heightCount; ++i)
        {
            const std::uint16_t cur = atlas.heightU16[i];
            const std::uint16_t delta = static_cast<std::uint16_t>(cur - prev);
            hiPlane[i] = static_cast<std::uint8_t>(delta >> 8u);
            loPlane[i] = static_cast<std::uint8_t>(delta & 0xFFu);
            prev = cur;
        }
        writer.WriteBytes(hiPlane.data(), hiPlane.size());
        writer.WriteBytes(loPlane.data(), loPlane.size());
    }

    auto writePlanarDeltaBytes = [&](const std::vector<std::uint8_t>& interleaved, std::size_t stride) {
        writer.WritePod(static_cast<std::uint32_t>(interleaved.size()));
        if (interleaved.empty() || stride == 0u || (interleaved.size() % stride) != 0u)
        {
            writer.WriteBytes(interleaved.data(), interleaved.size());
            return;
        }
        const std::size_t count = interleaved.size() / stride;
        std::vector<std::uint8_t> planar(interleaved.size());
        for (std::size_t c = 0u; c < stride; ++c)
        {
            std::uint8_t prev = 0u;
            std::uint8_t* dst = planar.data() + c * count;
            for (std::size_t i = 0u; i < count; ++i)
            {
                const std::uint8_t cur = interleaved[i * stride + c];
                dst[i] = static_cast<std::uint8_t>(cur - prev);
                prev = cur;
            }
        }
        writer.WriteBytes(planar.data(), planar.size());
    };

    writePlanarDeltaBytes(atlas.normalRg8, 2u);
    writePlanarDeltaBytes(atlas.vertexColorRgba8, 4u);

    writer.WritePod(static_cast<std::uint32_t>(atlas.quadPalettes.size()));
    writer.WriteBytes(atlas.quadPalettes.data(), atlas.quadPalettes.size() * sizeof(TerrainQuadPalette));

    writePlanarDeltaBytes(atlas.splatWeightsRgba8, 4u);

    writer.WritePod(static_cast<std::uint32_t>(atlas.materials.size()));
    for (const TerrainLayerMaterial& mat : atlas.materials)
    {
        writer.WritePod(mat.landTextureFormId);
        writer.WriteString(mat.diffusePath);
        writer.WriteString(mat.normalPath);
        writer.WriteString(mat.rmaosPath);
        writer.WritePod(static_cast<std::uint8_t>(mat.isTruePbr ? 1u : 0u));
        writer.WritePod(mat.roughnessScale);
        writer.WritePod(mat.roughnessOffset);
        writer.WritePod(mat.specularExponent);
    }

    const auto& raw = writer.Data();
    const std::vector<std::uint8_t> compressed = CompressLz4Block(raw);
    const bool useLz4 = !compressed.empty() && compressed.size() < raw.size();
    const std::span<const std::uint8_t> payload = useLz4
        ? std::span<const std::uint8_t>(compressed)
        : std::span<const std::uint8_t>(raw);

    TerrainAtlasFileHeader hdr{};
    hdr.magic = WorldTerrainAtlas::kMagic;
    hdr.formatVersion = WorldTerrainAtlas::kFormatVersion;
    hdr.payloadCrc32 = Crc32(payload);
    hdr.flags = useLz4 ? kAtlasFlagLz4 : 0u;
    hdr.uncompressedSize = static_cast<std::uint64_t>(raw.size());

    std::vector<std::uint8_t> out(sizeof(hdr) + payload.size());
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    if (!payload.empty())
    {
        std::memcpy(out.data() + sizeof(hdr), payload.data(), payload.size());
    }
    return out;
}

std::optional<WorldTerrainAtlas> TerrainBuilder::DeserializeAtlas(std::span<const std::uint8_t> bytes)
{
    if (bytes.size() < sizeof(TerrainAtlasFileHeader))
    {
        return std::nullopt;
    }

    TerrainAtlasFileHeader hdr{};
    std::memcpy(&hdr, bytes.data(), sizeof(hdr));
    if (hdr.magic != WorldTerrainAtlas::kMagic ||
        hdr.formatVersion != WorldTerrainAtlas::kFormatVersion)
    {
        return std::nullopt;
    }

    constexpr std::uint64_t kMaxUncompressedBytes = 512ull * 1024ull * 1024ull;
    if (hdr.uncompressedSize == 0u || hdr.uncompressedSize > kMaxUncompressedBytes)
    {
        return std::nullopt;
    }

    const std::span<const std::uint8_t> payload = bytes.subspan(sizeof(hdr));
    if (Crc32(payload) != hdr.payloadCrc32)
    {
        return std::nullopt;
    }

    std::vector<std::uint8_t> inflated;
    std::span<const std::uint8_t> rawSpan = payload;
    if ((hdr.flags & kAtlasFlagLz4) != 0u)
    {
        auto dec = DecompressLz4Block(payload, static_cast<std::size_t>(hdr.uncompressedSize));
        if (!dec)
        {
            return std::nullopt;
        }
        inflated = std::move(*dec);
        rawSpan = inflated;
    }
    else if (payload.size() != hdr.uncompressedSize)
    {
        return std::nullopt;
    }

    AtlasByteReader reader(rawSpan);
    WorldTerrainAtlas atlas{};

    if (!reader.ReadPod(atlas.worldspaceId) ||
        !reader.ReadPod(atlas.minCell) ||
        !reader.ReadPod(atlas.maxCell) ||
        !reader.ReadPod(atlas.samplesPerCell) ||
        !reader.ReadPod(atlas.width) ||
        !reader.ReadPod(atlas.height) ||
        !reader.ReadPod(atlas.minHeight) ||
        !reader.ReadPod(atlas.maxHeight) ||
        !reader.ReadPod(atlas.defaultLandHeight) ||
        !reader.ReadPod(atlas.defaultWaterHeight) ||
        !reader.ReadPod(atlas.quadsX) ||
        !reader.ReadPod(atlas.quadsY) ||
        !reader.ReadPod(atlas.splatWidth) ||
        !reader.ReadPod(atlas.splatHeight))
    {
        return std::nullopt;
    }

    std::uint32_t heightCount = 0u;
    if (!reader.ReadPod(heightCount) ||
        static_cast<std::size_t>(heightCount) > reader.Remaining() / sizeof(std::uint16_t))
    {
        return std::nullopt;
    }
    atlas.heightU16.resize(heightCount);
    if (heightCount > 0u)
    {
        std::vector<std::uint8_t> hiPlane(heightCount);
        std::vector<std::uint8_t> loPlane(heightCount);
        if (!reader.ReadBytes(hiPlane.data(), hiPlane.size()) ||
            !reader.ReadBytes(loPlane.data(), loPlane.size()))
        {
            return std::nullopt;
        }
        std::uint16_t prev = 0u;
        for (std::uint32_t i = 0u; i < heightCount; ++i)
        {
            const std::uint16_t delta =
                static_cast<std::uint16_t>((static_cast<std::uint16_t>(hiPlane[i]) << 8u) | loPlane[i]);
            prev = static_cast<std::uint16_t>(prev + delta);
            atlas.heightU16[i] = prev;
        }
    }

    auto readPlanarDeltaBytes = [&](std::vector<std::uint8_t>& outInterleaved, std::size_t stride) -> bool {
        std::uint32_t byteCount = 0u;
        if (!reader.ReadPod(byteCount) || byteCount > reader.Remaining())
        {
            return false;
        }
        outInterleaved.resize(byteCount);
        if (byteCount == 0u)
        {
            return true;
        }
        if (stride == 0u || (byteCount % stride) != 0u)
        {
            return reader.ReadBytes(outInterleaved.data(), byteCount);
        }
        std::vector<std::uint8_t> planar(byteCount);
        if (!reader.ReadBytes(planar.data(), byteCount))
        {
            return false;
        }
        const std::size_t count = byteCount / stride;
        for (std::size_t c = 0u; c < stride; ++c)
        {
            std::uint8_t prev = 0u;
            const std::uint8_t* src = planar.data() + c * count;
            for (std::size_t i = 0u; i < count; ++i)
            {
                prev = static_cast<std::uint8_t>(prev + src[i]);
                outInterleaved[i * stride + c] = prev;
            }
        }
        return true;
    };

    if (!readPlanarDeltaBytes(atlas.normalRg8, 2u) ||
        !readPlanarDeltaBytes(atlas.vertexColorRgba8, 4u))
    {
        return std::nullopt;
    }

    std::uint32_t paletteCount = 0u;
    if (!reader.ReadPod(paletteCount) ||
        static_cast<std::size_t>(paletteCount) > reader.Remaining() / sizeof(TerrainQuadPalette))
    {
        return std::nullopt;
    }
    atlas.quadPalettes.resize(paletteCount);
    if (!reader.ReadBytes(atlas.quadPalettes.data(), static_cast<std::size_t>(paletteCount) * sizeof(TerrainQuadPalette)))
    {
        return std::nullopt;
    }

    if (!readPlanarDeltaBytes(atlas.splatWeightsRgba8, 4u))
    {
        return std::nullopt;
    }

    std::uint32_t matCount = 0u;
    if (!reader.ReadPod(matCount) || matCount > 65536u) return std::nullopt;
    atlas.materials.resize(matCount);
    for (TerrainLayerMaterial& mat : atlas.materials)
    {
        std::uint8_t pbrByte = 0u;
        if (!reader.ReadPod(mat.landTextureFormId) ||
            !reader.ReadString(mat.diffusePath) ||
            !reader.ReadString(mat.normalPath) ||
            !reader.ReadString(mat.rmaosPath) ||
            !reader.ReadPod(pbrByte) ||
            !reader.ReadPod(mat.roughnessScale) ||
            !reader.ReadPod(mat.roughnessOffset) ||
            !reader.ReadPod(mat.specularExponent))
        {
            return std::nullopt;
        }
        mat.isTruePbr = (pbrByte != 0u);
    }

    if (!reader.AtEnd())
    {
        return std::nullopt;
    }
    return atlas;
}

bool TerrainBuilder::SaveAtlasToFile(const std::filesystem::path& path, const WorldTerrainAtlas& atlas)
{
    const std::vector<std::uint8_t> bytes = SerializeAtlas(atlas);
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
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            return false;
        }
        if (!bytes.empty())
        {
            out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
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

std::optional<WorldTerrainAtlas> TerrainBuilder::LoadAtlasFromFile(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in)
    {
        return std::nullopt;
    }
    const auto sz = in.tellg();
    if (sz < static_cast<std::streamoff>(sizeof(TerrainAtlasFileHeader)))
    {
        return std::nullopt;
    }
    in.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(sz));
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!in.good())
    {
        return std::nullopt;
    }
    return DeserializeAtlas(bytes);
}

bool TerrainBuilder::SaveAtlasToDiskCache(
    const DiskCache& cache,
    const ContentHash& key,
    const WorldTerrainAtlas& atlas)
{
    const std::vector<std::uint8_t> bytes = SerializeAtlas(atlas);
    return cache.Put("terrain", key, bytes, "trn");
}

std::optional<WorldTerrainAtlas> TerrainBuilder::LoadAtlasFromDiskCache(
    const DiskCache& cache,
    const ContentHash& key)
{
    const auto bytes = cache.Get("terrain", key, "trn");
    if (!bytes)
    {
        return std::nullopt;
    }
    return DeserializeAtlas(*bytes);
}

} // namespace streamlod
