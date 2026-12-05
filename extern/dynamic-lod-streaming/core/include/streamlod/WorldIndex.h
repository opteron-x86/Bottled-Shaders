#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "streamlod/DiskCache.h"
#include "streamlod/GrassTypes.h"
#include "streamlod/StaticObjectTypes.h"
#include "streamlod/TerrainTypes.h"
#include "streamlod/Types.h"

namespace streamlod
{
class BosWorldspaceEvaluator;
struct BosApplyStats;

// Identifies a single load-order entry for fast world-index cache validation.
struct LoadOrderPluginStamp
{
    std::string filename; // Lowercase plugin basename (e.g. "skyrim.esm")
    std::uint64_t fileSize = 0u;
    std::int64_t mtimeSeconds = 0;
    std::uint16_t slotIndex = 0u; // 0..253 for standard plugins, 0..4095 for ESL light plugins
    bool isLight = false;
};

// Computes a deterministic fingerprint over the active plugin list + sizes + mtimes.
[[nodiscard]] ContentHash ComputeLoadOrderFingerprint(std::span<const LoadOrderPluginStamp> plugins);

// Categorizes a base form stored in WorldIndex.
enum class BaseFormKind : std::uint8_t
{
    Tree = 0,
    Static = 1,
    MovableStatic = 2,
    Activator = 3,
    Door = 4,
    Vfx = 5,
};

// Unique base model referenced by distant worldspace placements.
struct IndexedBaseModel
{
    FormId baseFormId = kInvalidFormId;
    BaseFormKind kind = BaseFormKind::Tree;
    std::string editorId;  // Form EDID (used by RuleCatalog overrides)
    std::string modelPath; // Normalized lowercase VFS path under meshes/...
    Aabb localBounds{};
};

// Flags per worldspace placement stored inside WorldIndex.
enum class PlacementFlags : std::uint16_t
{
    None = 0u,
    InitiallyDisabled = 1u << 0,
    Deleted = 1u << 1,
    EnableParentOpposite = 1u << 2,
    Persistent = 1u << 3, // TES4 REFR header flag 0x00000400 (live-polled even without XESP)
    IsDoor = 1u << 4,     // Base form is BaseFormKind::Door
};

// Single distant object/tree placement resolved after all plugin overrides.
struct WorldPlacement
{
    FormId refFormId = kInvalidFormId;
    FormId enableParentFormId = kInvalidFormId; // XESP enable parent (0 if none)
    std::uint32_t modelIndex = 0u;              // Index into WorldIndex::models
    CellCoord cell{};                           // Signed int32_t cell coordinate (no -64..63 cap)
    Vec3 position{};
    Vec3 rotation{}; // Euler XYZ in radians (Z is yaw)
    float scale = 1.0f;
    std::uint16_t flags = 0u;
    std::uint16_t reserved = 0u;
};

// Spatial cell bucket inside a single worldspace (contiguous slice of WorldPlacement records).
struct WorldCellBucket
{
    CellCoord cell{};
    std::uint32_t firstPlacement = 0u;
    std::uint32_t placementCount = 0u;
    Aabb bounds{};
};

// Exterior LIGH placement resolved after all plugin overrides (Milestone 5A Distant Lights).
struct WorldLightPlacement
{
    FormId refFormId = kInvalidFormId;
    FormId baseFormId = kInvalidFormId;
    FormId enableParentFormId = kInvalidFormId;
    CellCoord cell{};
    Vec3 position{};
    float radius = 256.0f;
    float fade = 1.0f;
    std::uint32_t colorRgba8 = 0x00FFFFFFu; // Low 24 bits: R | (G << 8) | (B << 16)
    std::uint16_t flags = 0u;               // PlacementFlags bits
    std::uint16_t lightFlags = 0u;          // bit 0 = flicker, bit 1 = pulse, bit 2 = warmFire
};

namespace WorldLightFlags
{
constexpr std::uint16_t None = 0u;
constexpr std::uint16_t Flicker = 1u << 0;
constexpr std::uint16_t Pulse = 1u << 1;
constexpr std::uint16_t WarmFire = 1u << 2;
} // namespace WorldLightFlags

// TES4 WRLD::PNAM parent-worldspace sharing flags.
namespace ParentUseFlags
{
inline constexpr std::uint16_t UseLandData = 0x0001u;
inline constexpr std::uint16_t UseLodData = 0x0002u;
inline constexpr std::uint16_t UseMapData = 0x0004u;
inline constexpr std::uint16_t UseWaterData = 0x0008u;
inline constexpr std::uint16_t UseClimateData = 0x0010u;
inline constexpr std::uint16_t UseSkyCell = 0x0040u;
} // namespace ParentUseFlags

// Per-worldspace directory entry supporting lazy per-worldspace loading
// (entering Tamriel does not upload Solstheim or Beyond Reach to VRAM).
struct WorldspaceSection
{
    WorldspaceId worldspaceId = kInvalidFormId;
    std::string editorId;
    float defaultLandHeight = -2048.0f;
    float defaultWaterHeight = 0.0f;

    // Milestone 6: Parent worldspace relationship (WRLD WNAM / PNAM / ONAM)
    WorldspaceId parentWorldspaceId = kInvalidFormId;
    std::uint16_t parentUseFlags = 0u;
    bool hasDefaultHeights = false;
    float parentMapScale = 1.0f;
    Vec3 parentOffset{ 0.0f, 0.0f, 0.0f };

    // Milestone 1: Trees
    CellCoord minCell{};
    CellCoord maxCell{};
    std::vector<WorldCellBucket> cells;
    std::vector<WorldPlacement> placements;

    // Milestone 3/5A: Static Objects (STAT / MSTT / ACTI / DOOR)
    CellCoord staticMinCell{};
    CellCoord staticMaxCell{};
    std::vector<WorldCellBucket> staticCells;
    std::vector<WorldPlacement> staticPlacements;

    // Milestone 5B: Distant VFX (Waterfalls, Rapids, Fire, Smoke Plumes)
    CellCoord vfxMinCell{};
    CellCoord vfxMaxCell{};
    std::vector<WorldCellBucket> vfxCells;
    std::vector<WorldPlacement> vfxPlacements;

    // Milestone 5A: Distant Point Lights (exterior LIGH refs)
    std::vector<WorldLightPlacement> lightPlacements;

    // Milestone 2: Landscape cells (sorted by CellCoord after FinalizeSpatialBuckets)
    std::vector<LandCellData> landCells;

    [[nodiscard]] const WorldCellBucket* FindCell(CellCoord coord) const noexcept;
    [[nodiscard]] const WorldCellBucket* FindStaticCell(CellCoord coord) const noexcept;
    [[nodiscard]] const WorldCellBucket* FindVfxCell(CellCoord coord) const noexcept;
    [[nodiscard]] const LandCellData* FindLandCell(CellCoord coord) const noexcept;
};

// Detects non-finite positions and classic Skyrim modder sky/abyss-parked refs (e.g. Z = +/-30000)
// that sit > 4000u away from the local cell's actual terrain height range while keeping genuine
// high-altitude peaks (like Throat of the World) completely intact.
[[nodiscard]] bool IsParkedOutOfWorldPlacement(const WorldspaceSection& ws, const Vec3& pos) noexcept;

// In-memory and binary-serializable world index (`StreamLOD/world_index.bin`).
// Version 4 stores M1 trees, M2 terrain LAND/LTEX/TXST, M3 static objects + MODS/MNAM/DNAM,
// M5 DOORs/lights/VFX/EDIDs, M6 WRLD parent WNAM/PNAM/ONAM + LTEX EDIDs, and M7 GRAS/LTEX::GNAM.
class WorldIndex
{
public:
    static constexpr std::uint32_t kMagic = 0x58494C53u; // 'SLIX'
    static constexpr std::uint32_t kFormatVersion = 4u;

    ContentHash loadOrderFingerprint{};
    std::vector<IndexedBaseModel> models;
    // Parallel to `models` (indexed by modelIndex; empty entries for non-static models).
    std::vector<StaticModelExtra> staticExtras;
    std::unordered_map<FormId, IndexedTextureSet> textureSets;
    std::unordered_map<FormId, IndexedLandTexture> landTextures;
    // Milestone 7: Indexed GRAS records (sorted by FormId).
    std::vector<GrassFormRecord> grassForms;
    std::vector<WorldspaceSection> worldspaces;

    // Sorts tree, static, VFX, and light placements by cell coordinate, builds contiguous
    // WorldCellBucket ranges with per-cell AABBs and min/max cell extents, and sorts landCells.
    void FinalizeSpatialBuckets();

    [[nodiscard]] const WorldspaceSection* FindWorldspace(WorldspaceId worldspaceId) const noexcept;
    [[nodiscard]] const WorldspaceSection* FindWorldspaceByEditorId(std::string_view editorId) const noexcept;
    [[nodiscard]] const StaticModelExtra* FindStaticExtra(std::uint32_t modelIndex) const noexcept;
    [[nodiscard]] const GrassFormRecord* FindGrassForm(FormId formId) const noexcept;

    // Milestone 6: Child-worldspace parent-LOD compositing helpers (WNAM / PNAM / ONAM).
    [[nodiscard]] bool NeedsParentCompositing(FormId childWsId) const noexcept;
    [[nodiscard]] const WorldspaceSection* ResolveParentWorldspace(
        FormId childWsId,
        Vec3& outTotalOffset) const noexcept;
    [[nodiscard]] std::optional<WorldspaceSection> BuildCompositedWorldspace(FormId wsId) const;

    // Converts active tree placements in a worldspace into flat GPU instances ready for GpuCullPipeline.
    [[nodiscard]] std::vector<GpuInstanceData> BuildGpuInstances(WorldspaceId worldspaceId) const;
    [[nodiscard]] std::vector<GpuInstanceData> BuildGpuInstances(const WorldspaceSection& ws) const;

    // Converts active static object placements in a worldspace into 64-byte GpuStaticInstanceData
    // records ready for CullStatics.cs.hlsl / StaticObject3D.hlsl. Optionally applies BOS rules.
    [[nodiscard]] std::vector<GpuStaticInstanceData> BuildStaticGpuInstances(
        WorldspaceId worldspaceId,
        const BosWorldspaceEvaluator* bosEval = nullptr,
        BosApplyStats* bosStats = nullptr) const;
    [[nodiscard]] std::vector<GpuStaticInstanceData> BuildStaticGpuInstances(
        const WorldspaceSection& ws,
        const BosWorldspaceEvaluator* bosEval = nullptr,
        BosApplyStats* bosStats = nullptr) const;

    // Converts active distant VFX placements in a worldspace into 64-byte GpuStaticInstanceData
    // records ready for CullStatics.cs.hlsl / DistantVfx.hlsl.
    [[nodiscard]] std::vector<GpuStaticInstanceData> BuildVfxGpuInstances(WorldspaceId worldspaceId) const;
    [[nodiscard]] std::vector<GpuStaticInstanceData> BuildVfxGpuInstances(const WorldspaceSection& ws) const;

    // Atomic binary serialization / deserialization with CRC32 validation (LZ4-compressed landCells).
    [[nodiscard]] bool SaveToFile(const std::filesystem::path& path) const;
    [[nodiscard]] static std::optional<WorldIndex> LoadFromFile(const std::filesystem::path& path);
};

} // namespace streamlod
