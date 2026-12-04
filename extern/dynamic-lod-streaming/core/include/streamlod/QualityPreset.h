#pragma once

#include <cstdint>
#include <string_view>

namespace streamlod
{
// Top-level one-click quality preset for Stream LOD.
// Auto inspects dedicated GPU VRAM via IDXGIAdapter3 and picks the optimal tier.
enum class QualityPreset : std::uint8_t
{
    Auto = 0u,
    Performance = 1u,
    Balanced = 2u,
    High = 3u,
    Ultra = 4u,
    Custom = 5u
};

// Subset of StreamLOD runtime settings controlled by a QualityPreset.
struct QualityPresetValues
{
    std::uint32_t depthPrepassMode = 2u;

    // Trees (Octahedral Impostors + Near-Ring 3D Meshes)
    std::uint32_t impostorQualityPreset = 1u;
    std::uint32_t maxImpostorSlices = 512u;
    bool enableTree3DMeshes = true;
    float tree3DMaxDistance = 28000.0f;
    float tree3DTriangleRatio = 0.35f;
    std::uint32_t maxTree3DModels = 96u;

    // Terrain (CDLOD + Near/Far RVT + Horizon Macro Atlas)
    std::uint32_t terrainClipmapGridSize = 256u;
    std::uint32_t terrainMacroAtlasMode = 0u;
    bool enableNearTerrainRvt = true;
    std::uint32_t terrainNearRvtResolution = 256u;
    std::uint32_t terrainNearRvtPageCount = 96u;
    std::uint32_t terrainRvtPageCount = 256u;

    // Static Objects (3-tier GPU-instanced LOD)
    std::uint32_t maxStaticModels = 1024u;
    float staticTriangleRatio = 0.85f;
    float staticFarLodDistance = 22000.0f;
    float staticFarLodRatio = 0.30f;
    float staticUltraFarLodDistance = 65000.0f;
    float staticUltraFarLodRatio = 0.12f;
    float staticMinPixelSize = 3.5f;

    // Global horizon distance
    float maxRenderDistance = 320000.0f;
};

// Recommends a concrete tier (Performance / Balanced / High / Ultra) from dedicated GPU VRAM bytes.
// Returns Balanced if VRAM is unknown (0).
[[nodiscard]] QualityPreset RecommendPresetForVramBytes(std::uint64_t dedicatedVramBytes) noexcept;

// Resolves QualityPreset::Auto against `dedicatedVramBytes` (returning Performance..Ultra).
// Concrete tiers pass through unchanged; Custom resolves to Balanced as a safe baseline.
[[nodiscard]] QualityPreset ResolveConcretePreset(
    QualityPreset preset,
    std::uint64_t dedicatedVramBytes = 0u) noexcept;

// Returns the tuned parameter bundle for `preset` (resolving Auto via `dedicatedVramBytes`).
[[nodiscard]] QualityPresetValues GetQualityPresetValues(
    QualityPreset preset,
    std::uint64_t dedicatedVramBytes = 0u) noexcept;

// Returns true iff two preset bundles match within floating-point tolerance.
[[nodiscard]] bool MatchesQualityPresetValues(
    const QualityPresetValues& a,
    const QualityPresetValues& b) noexcept;

// Human-readable display name for UI dropdowns and logs.
[[nodiscard]] std::string_view QualityPresetDisplayName(QualityPreset preset) noexcept;

// Concise VRAM target label for a concrete preset tier (e.g., "8 GB", "12 GB", "16 GB", "24 GB+").
[[nodiscard]] std::string_view QualityPresetVramLabel(QualityPreset preset) noexcept;

} // namespace streamlod
