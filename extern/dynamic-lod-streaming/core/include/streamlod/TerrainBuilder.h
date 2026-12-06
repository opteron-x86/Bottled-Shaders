#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "streamlod/DiskCache.h"
#include "streamlod/TerrainTypes.h"

namespace streamlod
{
struct WorldspaceSection;
class WorldIndex;
class TruePbrCatalog;

struct TerrainBuildOptions
{
    // Height/normal/color samples per cell edge (32 = full Skyrim 128-unit resolution; 16 or 8 also supported).
    std::uint32_t samplesPerCell = 32u;
    // Outlier filter radius in cells around median/densest cluster so stray test cells (e.g. +500,+500)
    // do not blow up atlas dimensions (Tamriel spans roughly -64..64 x -50..50).
    std::int32_t maxOutlierRadiusCells = 96;
    std::string defaultDiffusePath = "textures\\landscape\\dirt02.dds";
    std::string defaultNormalPath = "textures\\landscape\\dirt02_n.dds";
};

// Stitches scanned Skyrim LAND/LTEX/TXST records into GPU-ready WorldTerrainAtlas textures
// and handles atomic binary DDC serialization (`StreamLOD/DDC/terrain/<hash>.trn`).
class TerrainBuilder
{
public:
    // Decodes a raw Skyrim LAND VHGT subrecord (4-byte float baseOffset + 1089 int8 deltas)
    // into exact 33x33 world-space Z heights.
    [[nodiscard]] static bool DecodeVhgtHeights(
        std::span<const std::uint8_t> vhgtPayload,
        std::array<float, kLandVertCount>& outHeights) noexcept;

    // Builds a stitched GPU-ready WorldTerrainAtlas from scanned LAND cells in `worldspace`.
    [[nodiscard]] static WorldTerrainAtlas BuildWorldTerrain(
        const WorldspaceSection& worldspace,
        const std::unordered_map<FormId, IndexedLandTexture>& landTextures,
        const std::unordered_map<FormId, IndexedTextureSet>& textureSets,
        const TruePbrCatalog* pbrCatalog = nullptr,
        const TerrainBuildOptions& options = {});

    // Convenience overload taking a WorldIndex + WorldspaceId directly.
    [[nodiscard]] static std::optional<WorldTerrainAtlas> BuildWorldTerrain(
        const WorldIndex& index,
        WorldspaceId worldspaceId,
        const TruePbrCatalog* pbrCatalog = nullptr,
        const TerrainBuildOptions& options = {});

    // Deterministic content hash key for storing/loading an atlas in DiskCache ("terrain", "trn").
    [[nodiscard]] static ContentHash ComputeAtlasCacheKey(
        const ContentHash& loadOrderFingerprint,
        WorldspaceId worldspaceId,
        const TerrainBuildOptions& options = {});

    // Binary serialization / deserialization (magic 'SLTR', version 1, CRC32 validated, LZ4 compressed).
    [[nodiscard]] static std::vector<std::uint8_t> SerializeAtlas(const WorldTerrainAtlas& atlas);
    [[nodiscard]] static std::optional<WorldTerrainAtlas> DeserializeAtlas(
        std::span<const std::uint8_t> bytes);

    // Atomic file save/load helpers.
    [[nodiscard]] static bool SaveAtlasToFile(
        const std::filesystem::path& path,
        const WorldTerrainAtlas& atlas);
    [[nodiscard]] static std::optional<WorldTerrainAtlas> LoadAtlasFromFile(
        const std::filesystem::path& path);

    // DiskCache convenience wrappers storing under `StreamLOD/DDC/terrain/<hh>/<hash>.trn`.
    [[nodiscard]] static bool SaveAtlasToDiskCache(
        const DiskCache& cache,
        const ContentHash& key,
        const WorldTerrainAtlas& atlas);
    [[nodiscard]] static std::optional<WorldTerrainAtlas> LoadAtlasFromDiskCache(
        const DiskCache& cache,
        const ContentHash& key);
};

} // namespace streamlod
