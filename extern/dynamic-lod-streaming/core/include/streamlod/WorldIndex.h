#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "streamlod/DiskCache.h"
#include "streamlod/Types.h"

namespace streamlod
{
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
};

// Unique base model referenced by distant worldspace placements.
struct IndexedBaseModel
{
    FormId baseFormId = kInvalidFormId;
    BaseFormKind kind = BaseFormKind::Tree;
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

// Per-worldspace directory entry supporting lazy per-worldspace loading
// (entering Tamriel does not upload Solstheim or Beyond Reach to VRAM).
struct WorldspaceSection
{
    WorldspaceId worldspaceId = kInvalidFormId;
    std::string editorId;
    CellCoord minCell{};
    CellCoord maxCell{};
    std::vector<WorldCellBucket> cells;
    std::vector<WorldPlacement> placements;

    [[nodiscard]] const WorldCellBucket* FindCell(CellCoord coord) const noexcept;
};

// In-memory and binary-serializable world index (`StreamLOD/world_index.bin`).
// M1a extends this with OS memory-mapped views for <150 ms warm boot.
class WorldIndex
{
public:
    static constexpr std::uint32_t kMagic = 0x58494C53u; // 'SLIX'
    static constexpr std::uint32_t kFormatVersion = 1u;

    ContentHash loadOrderFingerprint{};
    std::vector<IndexedBaseModel> models;
    std::vector<WorldspaceSection> worldspaces;

    // Sorts placements by cell coordinate and builds contiguous WorldCellBucket ranges
    // with per-cell AABBs and min/max cell extents for every worldspace.
    void FinalizeSpatialBuckets();

    [[nodiscard]] const WorldspaceSection* FindWorldspace(WorldspaceId worldspaceId) const noexcept;
    [[nodiscard]] const WorldspaceSection* FindWorldspaceByEditorId(std::string_view editorId) const noexcept;

    // Converts active placements in a worldspace into flat GPU instances ready for GpuCullPipeline.
    [[nodiscard]] std::vector<GpuInstanceData> BuildGpuInstances(WorldspaceId worldspaceId) const;

    // Atomic binary serialization / deserialization with CRC32 validation.
    [[nodiscard]] bool SaveToFile(const std::filesystem::path& path) const;
    [[nodiscard]] static std::optional<WorldIndex> LoadFromFile(const std::filesystem::path& path);
};

} // namespace streamlod
