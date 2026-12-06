#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "streamlod/TerrainTypes.h"
#include "streamlod/Types.h"

namespace streamlod
{
struct IndexedBaseModel;
struct NifModel;
struct ResolvedRule;
class TruePbrCatalog;

// Single MODS alternate texture override entry on a STAT / MSTT / ACTI base model.
struct AlternateTextureSlot
{
    std::string shapeName;
    std::uint32_t shapeIndex = 0u;
    FormId textureSetFormId = kInvalidFormId;
};

// Static-object-specific metadata extracted from STAT / MSTT / ACTI records
// (parallel to WorldIndex::models by modelIndex).
struct StaticModelExtra
{
    std::string lodMeshPath;                             // STAT MNAM slot 0 if present ("meshes\\...")
    std::vector<AlternateTextureSlot> alternateTextures; // MODS subrecord entries
    FormId directionalMaterialId = kInvalidFormId;       // STAT DNAM directional MATO FormId
    float directionalMaxAngle = 0.0f;                    // STAT DNAM max angle (degrees)
    bool hasDistantLodFlag = false;                      // Record header flag 0x00008000 (HasDistantLOD)
    bool isDirectionalSnow = false;                      // True when MATO EditorID contains "snow"
};

// GPU-aligned 64-byte per-instance record for Milestone 3 Static Objects.
// Byte layout MUST match `adapter/Shaders/StreamLOD/StaticObject3D.hlsl` & `CullStatics.cs.hlsl`.
// NOTE: `rotXyzAndRadius[0..2]` stores RAW Skyrim REFR Euler XYZ angles in radians
// (`NiMatrix3::SetEulerAnglesXYZ(x, y, z)` convention, consumed by `StreamLODRotateXYZ`).
struct alignas(16) GpuStaticInstanceData
{
    float posAndScale[4]{ 0.0f, 0.0f, 0.0f, 1.0f };       // xyz = absWorldPos, w = uniform scale
    float rotXyzAndRadius[4]{ 0.0f, 0.0f, 0.0f, 128.0f }; // xyz = Euler XYZ radians, w = unscaled boundRadius
    std::uint32_t meta[4]{ 0u, 0u, 0u, 0u };              // x = modelIndex, y = flags, z = extraIndex, w = reserved
    float colorAndFade[4]{ 1.0f, 1.0f, 1.0f, 1.0f };      // rgb = tint, w = fadeParam
};
static_assert(sizeof(GpuStaticInstanceData) == 64,
    "GpuStaticInstanceData must be 64 bytes (4 x 16-byte vectors)");
static_assert(alignof(GpuStaticInstanceData) == 16,
    "GpuStaticInstanceData must be 16-byte aligned");

// Resolves MODS alternate textures onto matching NifSubmesh entries (matching by shapeName
// case-insensitively, disambiguating duplicates by shapeIndex, or falling back to shapeIndex).
// Overrides textureSlots[0] (diffuse), textureSlots[1] (normal), textureSlots[2] (rmaos/spec/glow),
// and refreshes TruePBR metadata when RMAOS or pbrCatalog matches.
// Returns the number of submeshes modified.
std::uint32_t ApplyTextureSetOverrides(
    NifModel& model,
    const StaticModelExtra& extra,
    const std::unordered_map<FormId, IndexedTextureSet>& txstMap,
    const TruePbrCatalog* pbrCatalog = nullptr);

// Determines whether a STAT / MSTT / ACTI / DOOR base model qualifies for distant M3/M5 static object LOD.
// Keeps mountains, cliffs, rocks, castles, forts, bridges, towers, walls, ruins, farmhouses,
// large exterior gates/doors, and exterior architecture while excluding invisible markers, triggers,
// collision-only meshes, FX planes, decals, generated LOD blocks, and small interior clutter.
[[nodiscard]] bool IsQualifyingStaticModel(
    const IndexedBaseModel& model,
    const StaticModelExtra& extra,
    float minSpan = 128.0f,
    const ResolvedRule* rule = nullptr) noexcept;

// Returns true when `modelPath` is already a pre-authored LOD mesh (e.g. `*lod.nif`, `*_lod.nif`, `*_lod_0.nif`).
[[nodiscard]] bool IsPreAuthoredLodMeshPath(std::string_view modelPath) noexcept;

// Determines whether a static model is a major visible landmark or skyline structure
// (Dragonsreach, Blue Palace, High Hrothgar, castles, keeps, towers, temples, statues, bridges,
// major city walls, mountains/cliffs, or any object with maxWorldBoundRadius >= 650u).
// Landmarks are protected from Adaptive LOD culling/tier compression and aggressive QEM decimation.
[[nodiscard]] bool IsLandmarkStaticModel(
    std::string_view modelPath,
    const StaticModelExtra& extra,
    float maxWorldBoundRadius,
    bool ruleForceInclude = false) noexcept;

// Determines whether a STAT / MSTT / ACTI base model qualifies for Milestone 5B distant VFX LOD
// (waterfalls, rapids, campfire/brazier flames, chimney/volcano smoke plumes, steam vents).
[[nodiscard]] bool IsQualifyingVfxModel(
    const IndexedBaseModel& model,
    const StaticModelExtra& extra,
    const ResolvedRule* rule = nullptr) noexcept;

} // namespace streamlod
