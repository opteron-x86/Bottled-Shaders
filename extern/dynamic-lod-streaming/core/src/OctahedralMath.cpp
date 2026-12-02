#include "streamlod/OctahedralMath.h"

#include <algorithm>
#include <cmath>

namespace streamlod
{
namespace
{
[[nodiscard]] inline float SignNotZero(float v) noexcept
{
    return v >= 0.0f ? 1.0f : -1.0f;
}
} // namespace

Vec2 EncodeHemiOctahedral(const Vec3& dir) noexcept
{
    Vec3 d = Normalize(dir, { 0.0f, 0.0f, 1.0f });
    if (d.z < 0.0f)
    {
        d.z = 0.0f;
        d = Normalize(d, { 1.0f, 0.0f, 0.0f });
    }

    const float l1 = std::abs(d.x) + std::abs(d.y) + d.z;
    const float invL1 = l1 > 1e-12f ? (1.0f / l1) : 1.0f;
    const float px = d.x * invL1;
    const float py = d.y * invL1;

    // Rotate 45 deg so diamond |px| + |py| <= 1 fills [-1, 1]^2 completely.
    const float ox = px + py;
    const float oy = px - py;

    return {
        std::clamp(ox * 0.5f + 0.5f, 0.0f, 1.0f),
        std::clamp(oy * 0.5f + 0.5f, 0.0f, 1.0f)
    };
}

Vec3 DecodeHemiOctahedral(const Vec2& uv) noexcept
{
    const float ox = std::clamp(uv.x, 0.0f, 1.0f) * 2.0f - 1.0f;
    const float oy = std::clamp(uv.y, 0.0f, 1.0f) * 2.0f - 1.0f;

    const float px = 0.5f * (ox + oy);
    const float py = 0.5f * (ox - oy);
    const float pz = std::max(0.0f, 1.0f - std::abs(px) - std::abs(py));
    return Normalize({ px, py, pz }, { 0.0f, 0.0f, 1.0f });
}

Vec2 EncodeFullOctahedral(const Vec3& dir) noexcept
{
    const Vec3 d = Normalize(dir, { 0.0f, 0.0f, 1.0f });
    const float l1 = std::abs(d.x) + std::abs(d.y) + std::abs(d.z);
    const float invL1 = l1 > 1e-12f ? (1.0f / l1) : 1.0f;
    float px = d.x * invL1;
    float py = d.y * invL1;

    if (d.z < 0.0f)
    {
        const float wx = (1.0f - std::abs(py)) * SignNotZero(px);
        const float wy = (1.0f - std::abs(px)) * SignNotZero(py);
        px = wx;
        py = wy;
    }

    return {
        std::clamp(px * 0.5f + 0.5f, 0.0f, 1.0f),
        std::clamp(py * 0.5f + 0.5f, 0.0f, 1.0f)
    };
}

Vec3 DecodeFullOctahedral(const Vec2& uv) noexcept
{
    float px = std::clamp(uv.x, 0.0f, 1.0f) * 2.0f - 1.0f;
    float py = std::clamp(uv.y, 0.0f, 1.0f) * 2.0f - 1.0f;
    const float pz = 1.0f - std::abs(px) - std::abs(py);

    if (pz < 0.0f)
    {
        const float t = -pz;
        px += px >= 0.0f ? -t : t;
        py += py >= 0.0f ? -t : t;
    }

    return Normalize({ px, py, pz }, { 0.0f, 0.0f, 1.0f });
}

Vec3 HemiOctahedralGridDirection(
    std::uint32_t cellX,
    std::uint32_t cellY,
    std::uint32_t gridDim) noexcept
{
    if (gridDim <= 1u)
    {
        return { 0.0f, 0.0f, 1.0f };
    }
    const float denom = static_cast<float>(gridDim - 1u);
    const Vec2 uv{
        static_cast<float>(std::min(cellX, gridDim - 1u)) / denom,
        static_cast<float>(std::min(cellY, gridDim - 1u)) / denom
    };
    return DecodeHemiOctahedral(uv);
}

OctahedralViewBasis BuildImpostorBasis(const Vec3& viewDir) noexcept
{
    const Vec3 forward = Normalize(viewDir, { 0.0f, 0.0f, 1.0f });
    // Avoid gimbal lock directly at zenith (+Z) by switching reference up axis.
    const Vec3 refUp = std::abs(forward.z) < 0.999f ? Vec3{ 0.0f, 0.0f, 1.0f } : Vec3{ 0.0f, 1.0f, 0.0f };
    const Vec3 right = Normalize(Cross(refUp, forward), { 1.0f, 0.0f, 0.0f });
    const Vec3 up = Normalize(Cross(forward, right), { 0.0f, 1.0f, 0.0f });
    return { forward, right, up };
}

OctahedralBlendSample SampleHemiOctahedralGrid(
    const Vec3& viewDir,
    std::uint32_t gridDim) noexcept
{
    OctahedralBlendSample sample{};
    if (gridDim <= 1u)
    {
        sample.weights = { 1.0f, 0.0f, 0.0f };
        return sample;
    }

    const Vec2 uv = EncodeHemiOctahedral(viewDir);
    const float maxCoord = static_cast<float>(gridDim - 1u);
    const float gx = std::clamp(uv.x * maxCoord, 0.0f, maxCoord);
    const float gy = std::clamp(uv.y * maxCoord, 0.0f, maxCoord);

    const std::uint32_t ix = std::min(static_cast<std::uint32_t>(std::floor(gx)), gridDim - 2u);
    const std::uint32_t iy = std::min(static_cast<std::uint32_t>(std::floor(gy)), gridDim - 2u);
    const float fx = std::clamp(gx - static_cast<float>(ix), 0.0f, 1.0f);
    const float fy = std::clamp(gy - static_cast<float>(iy), 0.0f, 1.0f);

    if (fx >= fy)
    {
        // Lower-right triangle: (0,0), (1,0), (1,1)
        sample.cellX = { ix, ix + 1u, ix + 1u };
        sample.cellY = { iy, iy, iy + 1u };
        sample.weights = { 1.0f - fx, fx - fy, fy };
    }
    else
    {
        // Upper-left triangle: (0,0), (0,1), (1,1)
        sample.cellX = { ix, ix, ix + 1u };
        sample.cellY = { iy, iy + 1u, iy + 1u };
        sample.weights = { 1.0f - fy, fy - fx, fx };
    }

    return sample;
}

BoundingSphere ComputeFramingSphere(const Aabb& bounds) noexcept
{
    if (!bounds.IsValid())
    {
        return {};
    }
    const Vec3 center = bounds.Center();
    const Vec3 ext = bounds.Extents();
    return { center, Length(ext) };
}

} // namespace streamlod
