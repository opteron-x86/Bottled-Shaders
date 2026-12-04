#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "streamlod/Types.h"

namespace streamlod
{
// TES4 GRAS::DATA flags bitmask (byte offset 28 of the 32-byte DATA subrecord).
namespace GrassFlags
{
inline constexpr std::uint8_t None = 0u;
inline constexpr std::uint8_t VertexLighting = 1u << 0;
inline constexpr std::uint8_t UniformScaling = 1u << 1;
inline constexpr std::uint8_t FitToSlope = 1u << 2;
} // namespace GrassFlags

// TES4 GRAS::DATA unitsFromWaterType enumeration.
enum class GrassWaterRelation : std::uint32_t
{
    AboveAtLeast = 0u,
    AboveAtMost = 1u,
    BelowAtLeast = 2u,
    BelowAtMost = 3u,
    EitherAtLeast = 4u,
    EitherAtMost = 5u,
    EitherAtMostAbove = 6u,
    EitherAtMostBelow = 7u,
};

// Indexed Skyrim GRAS base form parsed by PluginScanner and stored in WorldIndex v4.
struct GrassFormRecord
{
    FormId formId = kInvalidFormId;
    std::string editorId;
    std::string modelPath; // Normalized lowercase VFS path under meshes\...
    std::uint8_t density = 0u;
    std::uint8_t minSlope = 0u;           // Degrees [0..90]
    std::uint8_t maxSlope = 90u;          // Degrees [0..90]
    std::uint16_t unitsFromWater = 0u;
    std::uint32_t unitsFromWaterType = 0u;
    float posRange = 0.0f;
    float heightRange = 0.0f;
    float colorRange = 0.0f;
    float wavePeriod = 0.0f;
    std::uint8_t flags = GrassFlags::None;

    [[nodiscard]] constexpr bool VertexLighting() const noexcept
    {
        return (flags & GrassFlags::VertexLighting) != 0u;
    }

    [[nodiscard]] constexpr bool UniformScaling() const noexcept
    {
        return (flags & GrassFlags::UniformScaling) != 0u;
    }

    [[nodiscard]] constexpr bool FitToSlope() const noexcept
    {
        return (flags & GrassFlags::FitToSlope) != 0u;
    }

    [[nodiscard]] constexpr bool IsUnderwater() const noexcept
    {
        return unitsFromWaterType == static_cast<std::uint32_t>(GrassWaterRelation::BelowAtLeast) ||
               unitsFromWaterType == static_cast<std::uint32_t>(GrassWaterRelation::BelowAtMost);
    }
};

// Single decoded grass instance from an NGIO `.cgid` cell grass cache file.
struct CachedGrassInstance
{
    Vec3 position{};
    float scale = 1.0f;
    Vec3 basisX{ 1.0f, 0.0f, 0.0f };
    Vec3 basisY{ 0.0f, 1.0f, 0.0f };
    Vec3 normal{ 0.0f, 0.0f, 1.0f }; // Basis Z / surface up normal = ([12], [7], [11])
    float yawRad = 0.0f;             // atan2(basisX.y, basisX.x)
    float brightness = 0.0f;         // half[13] color/brightness modulation
};

// Spatial cluster inside a `.cgid` grass shape.
struct CachedGrassGroup
{
    Vec3 center{};
    Vec3 halfExtent{};
    std::uint32_t quadOrFlags = 0u;
    std::vector<CachedGrassInstance> instances;
};

// Per-species grass mesh entry inside a `.cgid` file.
struct CachedGrassShape
{
    std::string nifPath;    // Normalized lowercase VFS path under meshes\...
    std::string rawNifPath; // Original path stored in the .cgid (without trailing NUL)
    float maxDistance = 0.0f;
    FormId grassFormId = kInvalidFormId;
    std::array<std::uint8_t, 3> flags{};
    std::vector<CachedGrassGroup> groups;

    [[nodiscard]] std::size_t TotalInstanceCount() const noexcept
    {
        std::size_t count = 0u;
        for (const CachedGrassGroup& g : groups)
        {
            count += g.instances.size();
        }
        return count;
    }
};

// Full decoded contents of one exterior cell's NGIO `.cgid` grass cache.
struct CachedCellGrass
{
    std::vector<CachedGrassShape> shapes;

    [[nodiscard]] std::size_t TotalInstanceCount() const noexcept
    {
        std::size_t count = 0u;
        for (const CachedGrassShape& s : shapes)
        {
            count += s.TotalInstanceCount();
        }
        return count;
    }
};

} // namespace streamlod
