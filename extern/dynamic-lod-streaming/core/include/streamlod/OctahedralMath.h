#pragma once

#include <array>
#include <cstdint>

#include "streamlod/Types.h"

namespace streamlod
{
// Orthonormal camera/card frame aligned to a view direction on the upper hemisphere.
struct OctahedralViewBasis
{
    Vec3 forward{}; // Direction from object center toward camera (unit length, z >= 0)
    Vec3 right{};   // Tangent right axis in world space
    Vec3 up{};      // Tangent up axis in world space
};

// 3 nearest octahedral grid cells + normalized barycentric weights for smooth 3-view blending.
struct OctahedralBlendSample
{
    std::array<std::uint32_t, 3> cellX{};
    std::array<std::uint32_t, 3> cellY{};
    std::array<float, 3> weights{};
};

// Encodes a unit direction with z >= 0 (upper hemisphere, Z-up Skyrim world coordinates)
// into hemi-octahedral UV coordinates in [0, 1]^2.
// Reference: Cigolle et al. 2014 / Ryan Brucks Octahedral Impostors.
[[nodiscard]] Vec2 EncodeHemiOctahedral(const Vec3& dir) noexcept;

// Decodes hemi-octahedral UV coordinates in [0, 1]^2 back to a unit vector with z >= 0.
[[nodiscard]] Vec3 DecodeHemiOctahedral(const Vec2& uv) noexcept;

// Encodes a full-sphere unit direction into octahedral UV coordinates in [0, 1]^2.
[[nodiscard]] Vec2 EncodeFullOctahedral(const Vec3& dir) noexcept;

// Decodes full-sphere octahedral UV coordinates in [0, 1]^2 back to a unit direction.
[[nodiscard]] Vec3 DecodeFullOctahedral(const Vec2& uv) noexcept;

// Returns the view direction for grid cell (cellX, cellY) in a `gridDim x gridDim` hemi-octahedral atlas.
// Grid cells span [0 .. gridDim - 1] with corners mapping exactly to the horizon boundary.
[[nodiscard]] Vec3 HemiOctahedralGridDirection(
    std::uint32_t cellX,
    std::uint32_t cellY,
    std::uint32_t gridDim) noexcept;

// Computes an orthonormal world-space basis (Skyrim Z-up) for baking or rendering
// an impostor card facing `viewDir` (pointing from object toward camera).
[[nodiscard]] OctahedralViewBasis BuildImpostorBasis(const Vec3& viewDir) noexcept;

// Computes the 3 nearest hemi-octahedral grid frames and exact barycentric weights
// (summing to 1.0) for blending a live view direction in `TreeImpostor.hlsl`.
[[nodiscard]] OctahedralBlendSample SampleHemiOctahedralGrid(
    const Vec3& viewDir,
    std::uint32_t gridDim) noexcept;

// Computes a tight bounding sphere enclosing an AABB for orthographic impostor framing.
[[nodiscard]] BoundingSphere ComputeFramingSphere(const Aabb& bounds) noexcept;

} // namespace streamlod
