#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace streamlod
{
// Skyrim exterior world cell size in game units (4096 x 4096 units per cell).
inline constexpr float kCellSize = 4096.0f;
inline constexpr float kInvCellSize = 1.0f / kCellSize;

// Canonical Skyrim FormID (32-bit runtime ID after master/ESL resolution).
using FormId = std::uint32_t;
using WorldspaceId = FormId;

inline constexpr FormId kInvalidFormId = 0u;

struct Vec2
{
    float x = 0.0f;
    float y = 0.0f;
};

struct Vec3
{
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;

    [[nodiscard]] constexpr Vec3 operator+(const Vec3& rhs) const noexcept
    {
        return { x + rhs.x, y + rhs.y, z + rhs.z };
    }

    [[nodiscard]] constexpr Vec3 operator-(const Vec3& rhs) const noexcept
    {
        return { x - rhs.x, y - rhs.y, z - rhs.z };
    }

    [[nodiscard]] constexpr Vec3 operator*(float s) const noexcept
    {
        return { x * s, y * s, z * s };
    }

    [[nodiscard]] constexpr Vec3 operator-() const noexcept { return { -x, -y, -z }; }
};

struct Vec4
{
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float w = 0.0f;
};

[[nodiscard]] constexpr float Dot(const Vec3& a, const Vec3& b) noexcept
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

[[nodiscard]] constexpr Vec3 Cross(const Vec3& a, const Vec3& b) noexcept
{
    return {
        a.y * b.z - a.z * b.y,
        a.z * b.x - a.x * b.z,
        a.x * b.y - a.y * b.x
    };
}

[[nodiscard]] inline float LengthSq(const Vec3& v) noexcept { return Dot(v, v); }

[[nodiscard]] inline float Length(const Vec3& v) noexcept { return std::sqrt(LengthSq(v)); }

[[nodiscard]] inline Vec3 Normalize(const Vec3& v, const Vec3& fallback = { 0.0f, 0.0f, 1.0f }) noexcept
{
    const float lenSq = LengthSq(v);
    if (lenSq <= 1e-12f)
    {
        return fallback;
    }
    const float invLen = 1.0f / std::sqrt(lenSq);
    return { v.x * invLen, v.y * invLen, v.z * invLen };
}

// Signed 32-bit exterior cell coordinates.
// Intentionally int32_t (no -64..63 cap): modded worldspaces like expanded Solstheim
// span [-128..127] or larger (see docs/HANDOFF_CONTEXT.md).
struct CellCoord
{
    std::int32_t x = 0;
    std::int32_t y = 0;

    [[nodiscard]] constexpr bool operator==(const CellCoord&) const noexcept = default;
    [[nodiscard]] constexpr auto operator<=>(const CellCoord&) const noexcept = default;
};

struct CellCoordHash
{
    [[nodiscard]] constexpr std::size_t operator()(const CellCoord& c) const noexcept
    {
        const std::uint64_t ux = static_cast<std::uint32_t>(c.x);
        const std::uint64_t uy = static_cast<std::uint32_t>(c.y);
        std::uint64_t h = (ux << 32) | uy;
        h ^= h >> 33;
        h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33;
        h *= 0xc4ceb9fe1a85ec53ULL;
        h ^= h >> 33;
        return static_cast<std::size_t>(h);
    }
};

[[nodiscard]] inline CellCoord WorldToCell(float worldX, float worldY) noexcept
{
    return {
        static_cast<std::int32_t>(std::floor(worldX * kInvCellSize)),
        static_cast<std::int32_t>(std::floor(worldY * kInvCellSize))
    };
}

[[nodiscard]] inline CellCoord WorldToCell(const Vec3& worldPos) noexcept
{
    return WorldToCell(worldPos.x, worldPos.y);
}

struct Aabb
{
    Vec3 min{
        std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::infinity()
    };
    Vec3 max{
        -std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity()
    };

    void Expand(const Vec3& p) noexcept
    {
        if (p.x < min.x) min.x = p.x;
        if (p.y < min.y) min.y = p.y;
        if (p.z < min.z) min.z = p.z;
        if (p.x > max.x) max.x = p.x;
        if (p.y > max.y) max.y = p.y;
        if (p.z > max.z) max.z = p.z;
    }

    [[nodiscard]] bool IsValid() const noexcept
    {
        return min.x <= max.x && min.y <= max.y && min.z <= max.z;
    }

    [[nodiscard]] Vec3 Center() const noexcept
    {
        return {
            0.5f * (min.x + max.x),
            0.5f * (min.y + max.y),
            0.5f * (min.z + max.z)
        };
    }

    [[nodiscard]] Vec3 Extents() const noexcept
    {
        return {
            0.5f * (max.x - min.x),
            0.5f * (max.y - min.y),
            0.5f * (max.z - min.z)
        };
    }
};

struct BoundingSphere
{
    Vec3 center{};
    float radius = 0.0f;
};

// Bit flags stored in GpuInstanceData::flags and GpuStaticInstanceData::meta[1].
enum class InstanceFlags : std::uint32_t
{
    None = 0u,
    Active = 1u << 0,
    HasEnableParent = 1u << 1,
    IsTreeImpostor = 1u << 2,
    IsStaticMesh = 1u << 3,
    IsDebugMarker = 1u << 4,
    DirectionalSnow = 1u << 5,
    HasDistantLod = 1u << 6,
};

[[nodiscard]] constexpr std::uint32_t operator|(InstanceFlags a, InstanceFlags b) noexcept
{
    return static_cast<std::uint32_t>(a) | static_cast<std::uint32_t>(b);
}

[[nodiscard]] constexpr std::uint32_t operator|(std::uint32_t a, InstanceFlags b) noexcept
{
    return a | static_cast<std::uint32_t>(b);
}

constexpr std::uint32_t& operator|=(std::uint32_t& a, InstanceFlags b) noexcept
{
    a |= static_cast<std::uint32_t>(b);
    return a;
}

// GPU-aligned per-instance record uploaded to StructuredBuffer<GpuInstanceData>.
// Byte layout MUST match `adapter/Shaders/StreamLOD/Common.hlsli`.
struct alignas(16) GpuInstanceData
{
    // Absolute Skyrim world-space position (xyz) + uniform scale (w).
    // Stored as full float32 so large worldspaces (+/-500k units) stay jitter-free.
    float posX = 0.0f;
    float posY = 0.0f;
    float posZ = 0.0f;
    float scale = 1.0f;

    // Yaw rotation in radians, unscaled local bounding radius, model/impostor slice index, flags.
    float rotZ = 0.0f;
    float boundRadius = 128.0f;
    std::uint32_t modelIndex = 0u;
    std::uint32_t flags = static_cast<std::uint32_t>(InstanceFlags::Active);

    // Albedo/debug tint RGB + packed fade/enable-parent metadata.
    float colorR = 1.0f;
    float colorG = 1.0f;
    float colorB = 1.0f;
    float fadeParam = 1.0f;
};
static_assert(sizeof(GpuInstanceData) == 48, "GpuInstanceData must be 48 bytes (3 x float4)");
static_assert(alignof(GpuInstanceData) == 16, "GpuInstanceData must be 16-byte aligned");

// Live loaded exterior cell grid snapshot (e.g. 5x5 uGridsToLoad, up to 8x8 = 64 bits).
// Layout matches the GPU bitmask parameters consumed by CullInstances.cs.hlsl.
struct ActiveCellGrid
{
    static constexpr std::uint32_t kMaxGridLength = 8u;

    std::int32_t originCellX = 0;  // Bottom-left (min X) cell coordinate of the grid
    std::int32_t originCellY = 0;  // Bottom-left (min Y) cell coordinate of the grid
    std::uint32_t gridLength = 0u; // Typically 5 (uGridsToLoad); clamped to <= 8
    std::uint64_t attachedMask = 0ull;
    bool valid = false;

    void Reset(std::int32_t centerCellX, std::int32_t centerCellY, std::uint32_t length) noexcept;
    void SetCellAttached(std::int32_t cellX, std::int32_t cellY, bool attached) noexcept;
    void SetLocalCellAttached(std::uint32_t localX, std::uint32_t localY, bool attached) noexcept;

    [[nodiscard]] bool IsCellAttached(std::int32_t cellX, std::int32_t cellY) const noexcept;
    [[nodiscard]] bool IsWorldPosAttached(float worldX, float worldY) const noexcept;
    [[nodiscard]] std::uint32_t AttachedCount() const noexcept;

    [[nodiscard]] constexpr std::uint32_t MaskLo() const noexcept
    {
        return static_cast<std::uint32_t>(attachedMask & 0xFFFFFFFFull);
    }

    [[nodiscard]] constexpr std::uint32_t MaskHi() const noexcept
    {
        return static_cast<std::uint32_t>((attachedMask >> 32) & 0xFFFFFFFFull);
    }
};

// Six frustum planes in `dot(normal, point) - d >= -radius` (inside) convention,
// matching Bottled-Shaders / Community Shaders `GrassOptimizations::ComputeFrustumPlanes`.
struct FrustumPlanes
{
    // Each plane is { nx, ny, nz, d } where n is unit-length pointing inward.
    std::array<Vec4, 6> planes{};

    [[nodiscard]] bool IntersectsSphere(const Vec3& center, float radius) const noexcept;
    [[nodiscard]] bool IntersectsAabb(const Aabb& box) const noexcept;
};

// Extracts normalized frustum planes from a row-major camera view-projection matrix
// in D3D clip space (x in [-w, w], y in [-w, w], z in [0, w]).
// Set `reverseZ = true` when near maps to z = w and far maps to z = 0.
[[nodiscard]] FrustumPlanes ExtractFrustumPlanesRowMajor(
    const std::array<float, 16>& viewProjRowMajor,
    bool reverseZ = false) noexcept;

// Builds world-space frustum planes from an explicit right-handed camera basis
// (matching Skyrim's NiCamera: forward, right, up, symmetric/asymmetric frustum slopes).
[[nodiscard]] FrustumPlanes BuildCameraFrustumPlanes(
    const Vec3& eyePos,
    const Vec3& forward,
    const Vec3& right,
    const Vec3& up,
    float fLeft,
    float fRight,
    float fBottom,
    float fTop,
    float fNear,
    float fFar,
    float edgePadding = 0.0f) noexcept;

// CPU reference model of the exact depth comparison used in CullInstances.cs.hlsl.
// Standard-Z: 0 = near, 1 = far; occluded when nearZ > tileMaxDepth + bias.
// Reverse-Z:  1 = near, 0 = far; occluded when nearZ < tileMinDepth - bias.
[[nodiscard]] constexpr bool IsHiZOccluded(
    float nearClipZ,
    float tileRefDepth,
    float occlusionBias,
    bool reverseZ) noexcept
{
    if (reverseZ)
    {
        return nearClipZ < (tileRefDepth - occlusionBias);
    }
    return nearClipZ > (tileRefDepth + occlusionBias);
}

} // namespace streamlod
