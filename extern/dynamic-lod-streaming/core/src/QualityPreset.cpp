#include "streamlod/QualityPreset.h"

#include <cmath>

namespace streamlod
{
namespace
{
constexpr std::uint64_t kMiB = 1024ull * 1024ull;
constexpr std::uint64_t kGiB = 1024ull * kMiB;

[[nodiscard]] bool FloatNear(float a, float b, float eps) noexcept
{
    return std::fabs(a - b) <= eps;
}
} // namespace

QualityPreset RecommendPresetForVramBytes(std::uint64_t dedicatedVramBytes) noexcept
{
    if (dedicatedVramBytes == 0u)
    {
        return QualityPreset::Balanced;
    }
    // Thresholds account for Windows/DXGI reporting slightly under nominal card capacity
    // (e.g., an 8 GB card typically reports ~7.95 GiB; a 16 GB card ~15.8 GiB; a 24 GB card ~23.6 GiB).
    if (dedicatedVramBytes < (9u * kGiB + 512u * kMiB))
    {
        return QualityPreset::Performance;
    }
    if (dedicatedVramBytes < (14u * kGiB + 512u * kMiB))
    {
        return QualityPreset::Balanced;
    }
    if (dedicatedVramBytes < (19u * kGiB + 512u * kMiB))
    {
        return QualityPreset::High;
    }
    return QualityPreset::Ultra;
}

QualityPreset ResolveConcretePreset(
    QualityPreset preset,
    std::uint64_t dedicatedVramBytes) noexcept
{
    switch (preset)
    {
    case QualityPreset::Auto:
        return RecommendPresetForVramBytes(dedicatedVramBytes);
    case QualityPreset::Performance:
    case QualityPreset::Balanced:
    case QualityPreset::High:
    case QualityPreset::Ultra:
        return preset;
    case QualityPreset::Custom:
    default:
        return QualityPreset::Balanced;
    }
}

QualityPresetValues GetQualityPresetValues(
    QualityPreset preset,
    std::uint64_t dedicatedVramBytes) noexcept
{
    const QualityPreset resolved = ResolveConcretePreset(preset, dedicatedVramBytes);
    QualityPresetValues v{};

    switch (resolved)
    {
    case QualityPreset::Performance:
        v.depthPrepassMode = 1u;
        v.impostorQualityPreset = 0u;
        v.maxImpostorSlices = 256u;
        v.enableTree3DMeshes = true;
        v.tree3DMaxDistance = 16384.0f;
        v.tree3DTriangleRatio = 0.25f;
        v.maxTree3DModels = 48u;
        v.terrainClipmapGridSize = 256u;
        v.terrainMacroAtlasMode = 1u;
        v.enableNearTerrainRvt = true;
        v.terrainNearRvtResolution = 256u;
        v.terrainNearRvtPageCount = 64u;
        v.terrainRvtPageCount = 128u;
        v.maxStaticModels = 512u;
        v.staticTriangleRatio = 0.65f;
        v.staticFarLodDistance = 16384.0f;
        v.staticFarLodRatio = 0.25f;
        v.staticUltraFarLodDistance = 49152.0f;
        v.staticUltraFarLodRatio = 0.10f;
        v.staticMinPixelSize = 4.5f;
        v.maxRenderDistance = 262144.0f;
        break;

    case QualityPreset::Balanced:
        v.depthPrepassMode = 2u;
        v.impostorQualityPreset = 1u;
        v.maxImpostorSlices = 512u;
        v.enableTree3DMeshes = true;
        v.tree3DMaxDistance = 28000.0f;
        v.tree3DTriangleRatio = 0.35f;
        v.maxTree3DModels = 96u;
        v.terrainClipmapGridSize = 256u;
        v.terrainMacroAtlasMode = 0u;
        v.enableNearTerrainRvt = true;
        v.terrainNearRvtResolution = 256u;
        v.terrainNearRvtPageCount = 96u;
        v.terrainRvtPageCount = 256u;
        v.maxStaticModels = 1024u;
        v.staticTriangleRatio = 0.85f;
        v.staticFarLodDistance = 22000.0f;
        v.staticFarLodRatio = 0.30f;
        v.staticUltraFarLodDistance = 65000.0f;
        v.staticUltraFarLodRatio = 0.12f;
        v.staticMinPixelSize = 3.5f;
        v.maxRenderDistance = 320000.0f;
        break;

    case QualityPreset::High:
        v.depthPrepassMode = 2u;
        v.impostorQualityPreset = 1u;
        v.maxImpostorSlices = 512u;
        v.enableTree3DMeshes = true;
        v.tree3DMaxDistance = 36000.0f;
        v.tree3DTriangleRatio = 0.50f;
        v.maxTree3DModels = 160u;
        v.terrainClipmapGridSize = 512u;
        v.terrainMacroAtlasMode = 0u;
        v.enableNearTerrainRvt = true;
        v.terrainNearRvtResolution = 512u;
        v.terrainNearRvtPageCount = 128u;
        v.terrainRvtPageCount = 256u;
        v.maxStaticModels = 1536u;
        v.staticTriangleRatio = 1.0f;
        v.staticFarLodDistance = 28000.0f;
        v.staticFarLodRatio = 0.35f;
        v.staticUltraFarLodDistance = 75000.0f;
        v.staticUltraFarLodRatio = 0.14f;
        v.staticMinPixelSize = 3.0f;
        v.maxRenderDistance = 360000.0f;
        break;

    case QualityPreset::Ultra:
        v.depthPrepassMode = 2u;
        v.impostorQualityPreset = 2u;
        v.maxImpostorSlices = 0u;
        v.enableTree3DMeshes = true;
        v.tree3DMaxDistance = 48000.0f;
        v.tree3DTriangleRatio = 0.65f;
        v.maxTree3DModels = 0u;
        v.terrainClipmapGridSize = 512u;
        v.terrainMacroAtlasMode = 2u;
        v.enableNearTerrainRvt = true;
        v.terrainNearRvtResolution = 512u;
        v.terrainNearRvtPageCount = 192u;
        v.terrainRvtPageCount = 384u;
        v.maxStaticModels = 0u;
        v.staticTriangleRatio = 1.0f;
        v.staticFarLodDistance = 36000.0f;
        v.staticFarLodRatio = 0.45f;
        v.staticUltraFarLodDistance = 90000.0f;
        v.staticUltraFarLodRatio = 0.18f;
        v.staticMinPixelSize = 2.0f;
        v.maxRenderDistance = 420000.0f;
        break;

    default:
        break;
    }

    return v;
}

bool MatchesQualityPresetValues(
    const QualityPresetValues& a,
    const QualityPresetValues& b) noexcept
{
    return a.depthPrepassMode == b.depthPrepassMode &&
           a.impostorQualityPreset == b.impostorQualityPreset &&
           a.maxImpostorSlices == b.maxImpostorSlices &&
           a.enableTree3DMeshes == b.enableTree3DMeshes &&
           FloatNear(a.tree3DMaxDistance, b.tree3DMaxDistance, 1.0f) &&
           FloatNear(a.tree3DTriangleRatio, b.tree3DTriangleRatio, 0.005f) &&
           a.maxTree3DModels == b.maxTree3DModels &&
           a.terrainClipmapGridSize == b.terrainClipmapGridSize &&
           a.terrainMacroAtlasMode == b.terrainMacroAtlasMode &&
           a.enableNearTerrainRvt == b.enableNearTerrainRvt &&
           a.terrainNearRvtResolution == b.terrainNearRvtResolution &&
           a.terrainNearRvtPageCount == b.terrainNearRvtPageCount &&
           a.terrainRvtPageCount == b.terrainRvtPageCount &&
           a.maxStaticModels == b.maxStaticModels &&
           FloatNear(a.staticTriangleRatio, b.staticTriangleRatio, 0.005f) &&
           FloatNear(a.staticFarLodDistance, b.staticFarLodDistance, 1.0f) &&
           FloatNear(a.staticFarLodRatio, b.staticFarLodRatio, 0.005f) &&
           FloatNear(a.staticUltraFarLodDistance, b.staticUltraFarLodDistance, 1.0f) &&
           FloatNear(a.staticUltraFarLodRatio, b.staticUltraFarLodRatio, 0.005f) &&
           FloatNear(a.staticMinPixelSize, b.staticMinPixelSize, 0.05f) &&
           FloatNear(a.maxRenderDistance, b.maxRenderDistance, 1.0f);
}

std::string_view QualityPresetDisplayName(QualityPreset preset) noexcept
{
    switch (preset)
    {
    case QualityPreset::Auto: return "Auto (VRAM)";
    case QualityPreset::Performance: return "Performance";
    case QualityPreset::Balanced: return "Balanced";
    case QualityPreset::High: return "High";
    case QualityPreset::Ultra: return "Ultra";
    case QualityPreset::Custom: return "Custom";
    default: return "Custom";
    }
}

std::string_view QualityPresetVramLabel(QualityPreset preset) noexcept
{
    switch (preset)
    {
    case QualityPreset::Performance: return "8 GB";
    case QualityPreset::Balanced: return "12 GB";
    case QualityPreset::High: return "16 GB";
    case QualityPreset::Ultra: return "24 GB+";
    default: return "Auto";
    }
}

} // namespace streamlod
