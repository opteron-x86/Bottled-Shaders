#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "streamlod/Types.h"

namespace streamlod
{
// Skyrim LAND grid dimensions: 33x33 vertices per cell (128 units apart),
// split into 4 quadrants (0=SW, 1=SE, 2=NW, 3=NE) of 17x17 vertices each.
inline constexpr std::uint32_t kLandVertsPerSide = 33u;
inline constexpr std::uint32_t kLandVertCount = kLandVertsPerSide * kLandVertsPerSide; // 1089
inline constexpr std::uint32_t kLandQuadVertsPerSide = 17u;
inline constexpr std::uint32_t kLandQuadVertCount = kLandQuadVertsPerSide * kLandQuadVertsPerSide; // 289
inline constexpr std::uint16_t kInvalidTerrainMaterial = 0xFFFFu;
inline constexpr FormId kSkyrimDefaultLandTextureFormId = 0x00000C16u;

// Indexed Skyrim TXST (Texture Set) record.
struct IndexedTextureSet
{
    FormId formId = kInvalidFormId;
    std::string diffusePath;     // TX00 (normalized lowercase "textures\\...")
    std::string normalPath;      // TX01 (normalized lowercase "textures\\...")
    std::string rmaosOrSpecPath; // TX02 / TX05 (preferring *_rmaos.dds when present)
    std::string glowOrEnvPath;   // TX03 (normalized lowercase "textures\\...")
    std::uint16_t flags = 0u;    // DNAM flags
};

// Indexed Skyrim LTEX (Landscape Texture) record.
struct IndexedLandTexture
{
    FormId formId = kInvalidFormId;
    FormId textureSetFormId = kInvalidFormId; // TNAM -> TXST FormId
    std::uint8_t friction = 0u;               // HNAM
    std::uint8_t restitution = 0u;            // HNAM
    std::uint8_t specularExponent = 0u;       // SNAM (or HNAM fallback)
    std::vector<FormId> grassFormIds{};       // M7: LTEX::GNAM -> GRAS FormIds
    std::string editorId{};                   // M6: LTEX::EDID (used by SeasonSwapCatalog)
};

using LandTextureRecord = IndexedLandTexture;

// Single alpha-blended texture layer in one quadrant of a LAND cell (ATXT + VTXT).
struct LandQuadLayer
{
    FormId landTextureFormId = kInvalidFormId;
    std::uint8_t quadrant = 0u;    // 0=SW, 1=SE, 2=NW, 3=NE
    std::uint16_t layerIndex = 0u; // ATXT layer order (higher paints over lower)
    // 17x17 quadrant vertices, row-major (y * 17 + x), quantized 0..255 from VTXT float opacity.
    std::array<std::uint8_t, kLandQuadVertCount> weights{};
};

// Winning exterior LAND + CELL water height data for one exterior cell.
struct LandCellData
{
    CellCoord cell{};
    bool hasHeights = false;
    bool hasNormals = false;
    bool hasColors = false;
    // NaN when the cell inherits the worldspace defaultWaterHeight.
    float waterHeight = std::numeric_limits<float>::quiet_NaN();
    // 33x33 exact world Z decoded from VHGT (row-major y * 33 + x).
    std::array<float, kLandVertCount> heights{};
    // 33x33 XYZ vertex normals from VNML (signed int8, row-major).
    std::array<std::int8_t, kLandVertCount * 3u> normals{};
    // 33x33 RGB vertex colors from VCLR (uint8 0..255, row-major).
    std::array<std::uint8_t, kLandVertCount * 3u> colors{};
    // BTXT base LTEX FormId per quadrant (0=SW, 1=SE, 2=NW, 3=NE).
    std::array<FormId, 4> baseTextures{};
    // ATXT + VTXT alpha layers across quadrants.
    std::vector<LandQuadLayer> alphaLayers;
};

// Resolved GPU-ready material entry for a terrain landscape texture layer.
struct TerrainLayerMaterial
{
    FormId landTextureFormId = kInvalidFormId;
    std::string diffusePath;
    std::string normalPath;
    std::string rmaosPath;
    bool isTruePbr = false;
    float roughnessScale = 1.0f;
    float roughnessOffset = 0.0f;
    float specularExponent = 30.0f;
};

// Top-4 landscape material indices per terrain quadrant (2x2 quadrants per cell).
// Directly uploadable to DXGI_FORMAT_R16G16B16A16_UINT.
struct TerrainQuadPalette
{
    // Indices into WorldTerrainAtlas::materials; kInvalidTerrainMaterial (0xFFFF) = unused.
    std::array<std::uint16_t, 4> layerIndices{
        kInvalidTerrainMaterial,
        kInvalidTerrainMaterial,
        kInvalidTerrainMaterial,
        kInvalidTerrainMaterial
    };
};
static_assert(sizeof(TerrainQuadPalette) == 8,
    "TerrainQuadPalette must be 8 bytes (DXGI_FORMAT_R16G16B16A16_UINT)");

// Stitched, GPU-ready contiguous worldspace terrain atlas built by TerrainBuilder::BuildWorldTerrain.
// Adjacent cells share border vertices seamlessly (`width = cellsX * samplesPerCell + 1`).
struct WorldTerrainAtlas
{
    static constexpr std::uint32_t kMagic = 0x52544C53u; // 'SLTR'
    static constexpr std::uint32_t kFormatVersion = 2u;
    static constexpr std::uint32_t kSplatSamplesPerQuad = 9u;

    WorldspaceId worldspaceId = kInvalidFormId;
    CellCoord minCell{};
    CellCoord maxCell{};
    std::uint32_t samplesPerCell = 32u; // Default 32 (128 world units per sample)
    std::uint32_t width = 0u;           // cellsX * samplesPerCell + 1
    std::uint32_t height = 0u;          // cellsY * samplesPerCell + 1

    float minHeight = -2048.0f;
    float maxHeight = 2048.0f;
    float defaultLandHeight = -2048.0f;
    float defaultWaterHeight = 0.0f;

    // `width * height`, normalized to [minHeight, maxHeight] -> DXGI_FORMAT_R16_UNORM.
    std::vector<std::uint16_t> heightU16;

    // `width * height * 2`, packed (nx, ny) mapped [-1, 1] -> [0, 255] -> DXGI_FORMAT_R8G8_UNORM.
    // Reconstruct nz = sqrt(saturate(1 - nx^2 - ny^2)) in shader.
    std::vector<std::uint8_t> normalRg8;

    // `width * height * 4`, RGB = VCLR vertex color, A = 255 where real LAND exists, 0 for ocean/default fill
    // -> DXGI_FORMAT_R8G8B8A8_UNORM.
    std::vector<std::uint8_t> vertexColorRgba8;

    // `quadsX = cellsX * 2`, `quadsY = cellsY * 2`, `quadsX * quadsY` entries -> DXGI_FORMAT_R16G16B16A16_UINT.
    std::uint32_t quadsX = 0u;
    std::uint32_t quadsY = 0u;
    std::vector<TerrainQuadPalette> quadPalettes;

    // `splatWidth = quadsX * kSplatSamplesPerQuad`, `splatHeight = quadsY * kSplatSamplesPerQuad`,
    // `splatWidth * splatHeight * 4` bytes. Each quadrant owns an unshared 9x9 splat texel block.
    // Top-4 normalized layer weights summing to 255 -> DXGI_FORMAT_R8G8B8A8_UNORM.
    std::uint32_t splatWidth = 0u;
    std::uint32_t splatHeight = 0u;
    std::vector<std::uint8_t> splatWeightsRgba8;

    // Resolved unique materials referenced by quadPalettes (LTEX -> TXST + optional TruePbrCatalog).
    std::vector<TerrainLayerMaterial> materials;

    [[nodiscard]] bool IsValid() const noexcept
    {
        return width >= 2u && height >= 2u &&
               heightU16.size() == static_cast<std::size_t>(width) * height &&
               normalRg8.size() == static_cast<std::size_t>(width) * height * 2u &&
               vertexColorRgba8.size() == static_cast<std::size_t>(width) * height * 4u &&
               quadPalettes.size() == static_cast<std::size_t>(quadsX) * quadsY &&
               splatWeightsRgba8.size() == static_cast<std::size_t>(splatWidth) * splatHeight * 4u;
    }

    [[nodiscard]] std::uint32_t CellsX() const noexcept
    {
        return (maxCell.x >= minCell.x) ? static_cast<std::uint32_t>(maxCell.x - minCell.x + 1) : 0u;
    }

    [[nodiscard]] std::uint32_t CellsY() const noexcept
    {
        return (maxCell.y >= minCell.y) ? static_cast<std::uint32_t>(maxCell.y - minCell.y + 1) : 0u;
    }

    [[nodiscard]] float WorldOriginX() const noexcept
    {
        return static_cast<float>(minCell.x) * kCellSize;
    }

    [[nodiscard]] float WorldOriginY() const noexcept
    {
        return static_cast<float>(minCell.y) * kCellSize;
    }

    [[nodiscard]] float WorldExtentX() const noexcept
    {
        return static_cast<float>(CellsX()) * kCellSize;
    }

    [[nodiscard]] float WorldExtentY() const noexcept
    {
        return static_cast<float>(CellsY()) * kCellSize;
    }

    // Bilinearly samples decoded world height at (worldX, worldY).
    [[nodiscard]] float SampleHeightWorld(float worldX, float worldY) const noexcept;

    // Returns true if the exterior cell (cellX, cellY) contains valid LAND data
    // (checked at the cell's interior center vertex via vertexColorRgba8 alpha >= 128).
    [[nodiscard]] bool HasLandAtCell(std::int32_t cellX, std::int32_t cellY) const noexcept;

    // Returns [0..1] fraction of exterior cells overlapping [minX..maxX, minY..maxY]
    // that contain valid LAND data (used for coverage-aware vanilla LOD suppression).
    [[nodiscard]] float ComputeLandCoverageFraction(
        float minX,
        float minY,
        float maxX,
        float maxY) const noexcept;
};

} // namespace streamlod
