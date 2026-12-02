#include "streamlod/Types.h"

#include <algorithm>
#include <bit>
#include <cmath>

namespace streamlod
{
void ActiveCellGrid::Reset(
    std::int32_t centerCellX,
    std::int32_t centerCellY,
    std::uint32_t length) noexcept
{
    const std::uint32_t clampedLen = std::min(length, kMaxGridLength);
    const std::int32_t half = static_cast<std::int32_t>(clampedLen >> 1u);
    originCellX = centerCellX - half;
    originCellY = centerCellY - half;
    gridLength = clampedLen;
    attachedMask = 0ull;
    valid = clampedLen > 0u;
}

void ActiveCellGrid::SetLocalCellAttached(
    std::uint32_t localX,
    std::uint32_t localY,
    bool attached) noexcept
{
    if (!valid || localX >= gridLength || localY >= gridLength)
    {
        return;
    }
    const std::uint32_t bitIndex = localY * gridLength + localX;
    if (bitIndex >= 64u)
    {
        return;
    }
    const std::uint64_t bit = 1ull << bitIndex;
    if (attached)
    {
        attachedMask |= bit;
    }
    else
    {
        attachedMask &= ~bit;
    }
}

void ActiveCellGrid::SetCellAttached(std::int32_t cellX, std::int32_t cellY, bool attached) noexcept
{
    if (!valid)
    {
        return;
    }
    const std::int32_t lx = cellX - originCellX;
    const std::int32_t ly = cellY - originCellY;
    if (lx < 0 || ly < 0)
    {
        return;
    }
    SetLocalCellAttached(static_cast<std::uint32_t>(lx), static_cast<std::uint32_t>(ly), attached);
}

bool ActiveCellGrid::IsCellAttached(std::int32_t cellX, std::int32_t cellY) const noexcept
{
    if (!valid || gridLength == 0u)
    {
        return false;
    }
    const std::int32_t lx = cellX - originCellX;
    const std::int32_t ly = cellY - originCellY;
    if (lx < 0 || ly < 0 ||
        static_cast<std::uint32_t>(lx) >= gridLength ||
        static_cast<std::uint32_t>(ly) >= gridLength)
    {
        return false;
    }
    const std::uint32_t bitIndex =
        static_cast<std::uint32_t>(ly) * gridLength + static_cast<std::uint32_t>(lx);
    if (bitIndex >= 64u)
    {
        return false;
    }
    return ((attachedMask >> bitIndex) & 1ull) != 0ull;
}

bool ActiveCellGrid::IsWorldPosAttached(float worldX, float worldY) const noexcept
{
    const CellCoord c = WorldToCell(worldX, worldY);
    return IsCellAttached(c.x, c.y);
}

std::uint32_t ActiveCellGrid::AttachedCount() const noexcept
{
    return static_cast<std::uint32_t>(std::popcount(attachedMask));
}

bool FrustumPlanes::IntersectsSphere(const Vec3& center, float radius) const noexcept
{
    for (const Vec4& p : planes)
    {
        const float signedDist = p.x * center.x + p.y * center.y + p.z * center.z - p.w;
        if (signedDist < -radius)
        {
            return false;
        }
    }
    return true;
}

bool FrustumPlanes::IntersectsAabb(const Aabb& box) const noexcept
{
    if (!box.IsValid())
    {
        return false;
    }
    for (const Vec4& p : planes)
    {
        const float px = p.x >= 0.0f ? box.max.x : box.min.x;
        const float py = p.y >= 0.0f ? box.max.y : box.min.y;
        const float pz = p.z >= 0.0f ? box.max.z : box.min.z;
        if (p.x * px + p.y * py + p.z * pz - p.w < 0.0f)
        {
            return false;
        }
    }
    return true;
}

namespace
{
Vec4 NormalizePlaneCoeff(float a, float b, float c, float wCoeff) noexcept
{
    const float len = std::sqrt(a * a + b * b + c * c);
    if (len <= 1e-12f)
    {
        // Degenerate plane -> always-pass slot (0*p - (-1) = +1 >= 0)
        return { 0.0f, 0.0f, 0.0f, -1.0f };
    }
    const float invLen = 1.0f / len;
    return { a * invLen, b * invLen, c * invLen, -wCoeff * invLen };
}
} // namespace

FrustumPlanes ExtractFrustumPlanesRowMajor(
    const std::array<float, 16>& m,
    bool reverseZ) noexcept
{
    // Rows of row-major matrix M where clip = mul(M, float4(pos, 1)):
    // row0 = m[0..3], row1 = m[4..7], row2 = m[8..11], row3 = m[12..15].
    const auto row = [&m](std::size_t r) -> const float* { return m.data() + r * 4u; };
    const float* r0 = row(0);
    const float* r1 = row(1);
    const float* r2 = row(2);
    const float* r3 = row(3);

    FrustumPlanes out{};
    // Near & Far (D3D clip space z in [0, w])
    if (reverseZ)
    {
        // Near: w - z >= 0, Far: z >= 0
        out.planes[0] = NormalizePlaneCoeff(r3[0] - r2[0], r3[1] - r2[1], r3[2] - r2[2], r3[3] - r2[3]);
        out.planes[1] = NormalizePlaneCoeff(r2[0], r2[1], r2[2], r2[3]);
    }
    else
    {
        // Near: z >= 0, Far: w - z >= 0
        out.planes[0] = NormalizePlaneCoeff(r2[0], r2[1], r2[2], r2[3]);
        out.planes[1] = NormalizePlaneCoeff(r3[0] - r2[0], r3[1] - r2[1], r3[2] - r2[2], r3[3] - r2[3]);
    }

    // Left: w + x >= 0
    out.planes[2] = NormalizePlaneCoeff(r3[0] + r0[0], r3[1] + r0[1], r3[2] + r0[2], r3[3] + r0[3]);
    // Right: w - x >= 0
    out.planes[3] = NormalizePlaneCoeff(r3[0] - r0[0], r3[1] - r0[1], r3[2] - r0[2], r3[3] - r0[3]);
    // Bottom: w + y >= 0
    out.planes[4] = NormalizePlaneCoeff(r3[0] + r1[0], r3[1] + r1[1], r3[2] + r1[2], r3[3] + r1[3]);
    // Top: w - y >= 0
    out.planes[5] = NormalizePlaneCoeff(r3[0] - r1[0], r3[1] - r1[1], r3[2] - r1[2], r3[3] - r1[3]);

    return out;
}

FrustumPlanes BuildCameraFrustumPlanes(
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
    float edgePadding) noexcept
{
    const Vec3 fwd = Normalize(forward, { 0.0f, 1.0f, 0.0f });
    const Vec3 rgt = Normalize(right, { 1.0f, 0.0f, 0.0f });
    const Vec3 upv = Normalize(up, { 0.0f, 0.0f, 1.0f });

    const auto makePlane = [](const Vec3& n, const Vec3& pt) -> Vec4 {
        const Vec3 nn = Normalize(n);
        return { nn.x, nn.y, nn.z, Dot(nn, pt) };
    };

    FrustumPlanes out{};
    out.planes[0] = makePlane(fwd, eyePos + fwd * fNear);
    out.planes[1] = makePlane(-fwd, eyePos + fwd * fFar);

    // For a point at forward distance z=1, x lies in [fLeft, fRight], y lies in [fBottom, fTop].
    // Left plane normal points inward (+right, -fLeft*fwd) when fLeft < 0.
    out.planes[2] = makePlane(rgt - fwd * fLeft, eyePos);
    out.planes[3] = makePlane(-rgt + fwd * fRight, eyePos);
    out.planes[4] = makePlane(upv - fwd * fBottom, eyePos);
    out.planes[5] = makePlane(-upv + fwd * fTop, eyePos);

    if (edgePadding != 0.0f)
    {
        out.planes[2].w -= edgePadding;
        out.planes[3].w -= edgePadding;
        out.planes[4].w -= edgePadding;
        out.planes[5].w -= edgePadding;
    }

    return out;
}

} // namespace streamlod
