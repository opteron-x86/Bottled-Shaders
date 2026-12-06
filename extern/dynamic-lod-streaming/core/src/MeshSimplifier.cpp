#include "streamlod/MeshSimplifier.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <unordered_map>
#include <vector>

#if defined(__clang__)
#    pragma clang diagnostic push
#    pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#    pragma GCC diagnostic push
#    pragma GCC diagnostic ignored "-Wall"
#    pragma GCC diagnostic ignored "-Wextra"
#    pragma GCC diagnostic ignored "-Wpedantic"
#    pragma GCC diagnostic ignored "-Wconversion"
#elif defined(_MSC_VER)
#    pragma warning(push, 0)
#endif
#include "../third_party/meshoptimizer/meshoptimizer.h"
#if defined(__clang__)
#    pragma clang diagnostic pop
#elif defined(__GNUC__)
#    pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#    pragma warning(pop)
#endif

namespace streamlod
{
namespace
{
[[nodiscard]] bool IsFiniteVec3(const Vec3& v) noexcept
{
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

[[nodiscard]] NifVertex SanitizeVertex(const NifVertex& src) noexcept
{
    NifVertex dst{};
    dst.position = IsFiniteVec3(src.position) ? src.position : Vec3{ 0.0f, 0.0f, 0.0f };
    dst.normal = IsFiniteVec3(src.normal) ? Normalize(src.normal, { 0.0f, 0.0f, 1.0f }) : Vec3{ 0.0f, 0.0f, 1.0f };
    dst.uv = {
        std::isfinite(src.uv.x) ? src.uv.x : 0.0f,
        std::isfinite(src.uv.y) ? src.uv.y : 0.0f
    };
    dst.color = {
        std::isfinite(src.color.x) ? src.color.x : 1.0f,
        std::isfinite(src.color.y) ? src.color.y : 1.0f,
        std::isfinite(src.color.z) ? src.color.z : 1.0f,
        std::isfinite(src.color.w) ? src.color.w : 1.0f
    };
    return dst;
}

[[nodiscard]] std::vector<std::uint32_t> StripDegenerateTriangles(
    const std::vector<NifVertex>& cleanVerts,
    std::span<const std::uint32_t> indices)
{
    std::vector<std::uint32_t> out;
    out.reserve(indices.size());
    for (std::size_t i = 0u; i + 2u < indices.size(); i += 3u)
    {
        const std::uint32_t i0 = indices[i + 0u];
        const std::uint32_t i1 = indices[i + 1u];
        const std::uint32_t i2 = indices[i + 2u];
        if (i0 >= cleanVerts.size() || i1 >= cleanVerts.size() || i2 >= cleanVerts.size())
        {
            continue;
        }
        if (i0 == i1 || i1 == i2 || i0 == i2)
        {
            continue;
        }
        const Vec3& p0 = cleanVerts[i0].position;
        const Vec3& p1 = cleanVerts[i1].position;
        const Vec3& p2 = cleanVerts[i2].position;
        if (Length(Cross(p1 - p0, p2 - p0)) <= 1e-12f)
        {
            continue;
        }
        out.push_back(i0);
        out.push_back(i1);
        out.push_back(i2);
    }
    return out;
}

[[nodiscard]] SimplifiedSubmesh CompactResult(
    const std::vector<NifVertex>& sourceVerts,
    std::span<const std::uint32_t> indices,
    float achievedError)
{
    SimplifiedSubmesh out{};
    out.achievedError = std::isfinite(achievedError) ? std::max(achievedError, 0.0f) : 0.0f;

    std::vector<std::uint32_t> remap(sourceVerts.size(), UINT32_MAX);
    out.indices.reserve(indices.size());
    out.vertices.reserve(std::min(sourceVerts.size(), indices.size()));

    for (std::size_t i = 0u; i + 2u < indices.size(); i += 3u)
    {
        const std::uint32_t i0 = indices[i + 0u];
        const std::uint32_t i1 = indices[i + 1u];
        const std::uint32_t i2 = indices[i + 2u];
        if (i0 >= sourceVerts.size() || i1 >= sourceVerts.size() || i2 >= sourceVerts.size())
        {
            continue;
        }
        if (i0 == i1 || i1 == i2 || i0 == i2)
        {
            continue;
        }
        const Vec3& p0 = sourceVerts[i0].position;
        const Vec3& p1 = sourceVerts[i1].position;
        const Vec3& p2 = sourceVerts[i2].position;
        if (Length(Cross(p1 - p0, p2 - p0)) <= 1e-12f)
        {
            continue;
        }

        const std::uint32_t tri[3] = { i0, i1, i2 };
        for (const std::uint32_t oldIdx : tri)
        {
            std::uint32_t newIdx = remap[oldIdx];
            if (newIdx == UINT32_MAX)
            {
                newIdx = static_cast<std::uint32_t>(out.vertices.size());
                remap[oldIdx] = newIdx;
                out.vertices.push_back(sourceVerts[oldIdx]);
            }
            out.indices.push_back(newIdx);
        }
    }

    return out;
}

// Foliage branch cards in Skyrim NIFs are typically disconnected 2..8 triangle quads/fronds.
// When border-locked QEM reaches its interior-edge ceiling, prune the smallest/innermost cards
// while preserving outer crown silhouette and canopy height cleanly with zero UV distortion.
void PruneSmallestFoliageCards(
    const std::vector<NifVertex>& verts,
    std::vector<std::uint32_t>& indices,
    std::size_t targetLiveTris)
{
    const std::size_t triCount = indices.size() / 3u;
    if (triCount <= targetLiveTris || verts.empty())
    {
        return;
    }

    const std::size_t vertCount = verts.size();
    std::vector<std::uint32_t> parent(vertCount);
    std::iota(parent.begin(), parent.end(), 0u);

    const auto findRoot = [&](std::uint32_t x) {
        while (parent[x] != x)
        {
            parent[x] = parent[parent[x]];
            x = parent[x];
        }
        return x;
    };
    const auto unite = [&](std::uint32_t a, std::uint32_t b) {
        a = findRoot(a);
        b = findRoot(b);
        if (a != b)
        {
            parent[b] = a;
        }
    };

    Aabb liveBounds{};
    for (std::size_t t = 0u; t < triCount; ++t)
    {
        const std::uint32_t i0 = indices[t * 3u + 0u];
        const std::uint32_t i1 = indices[t * 3u + 1u];
        const std::uint32_t i2 = indices[t * 3u + 2u];
        unite(i0, i1);
        unite(i1, i2);
        liveBounds.Expand(verts[i0].position);
        liveBounds.Expand(verts[i1].position);
        liveBounds.Expand(verts[i2].position);
    }

    if (!liveBounds.IsValid())
    {
        return;
    }

    const Vec3 center = liveBounds.Center();
    const float maxRadius = std::max(Length(liveBounds.Extents()), 1e-4f);
    const float heightSpan = std::max(liveBounds.max.z - liveBounds.min.z, 1e-4f);

    struct CardComponent
    {
        double score = 0.0;
        std::vector<std::size_t> triIndices;
    };
    std::unordered_map<std::uint32_t, CardComponent> components;
    components.reserve(triCount / 2u + 1u);

    for (std::size_t t = 0u; t < triCount; ++t)
    {
        const std::uint32_t i0 = indices[t * 3u + 0u];
        const std::uint32_t i1 = indices[t * 3u + 1u];
        const std::uint32_t i2 = indices[t * 3u + 2u];
        const std::uint32_t root = findRoot(i0);

        const Vec3& p0 = verts[i0].position;
        const Vec3& p1 = verts[i1].position;
        const Vec3& p2 = verts[i2].position;
        const double area = 0.5 * static_cast<double>(Length(Cross(p1 - p0, p2 - p0)));
        const Vec3 triCenter = (p0 + p1 + p2) * (1.0f / 3.0f);
        const double radialWeight = 0.35 + 0.65 * std::clamp(
            static_cast<double>(Length(triCenter - center)) / static_cast<double>(maxRadius),
            0.0,
            1.0);
        // Slightly favor higher crown cards so tree tops stay lush and full.
        const double heightWeight = 0.85 + 0.30 * std::clamp(
            static_cast<double>((triCenter.z - liveBounds.min.z) / heightSpan),
            0.0,
            1.0);

        auto& comp = components[root];
        comp.score += area * radialWeight * heightWeight;
        comp.triIndices.push_back(t);
    }

    if (components.size() < 8u)
    {
        return;
    }

    std::vector<const CardComponent*> ranked;
    ranked.reserve(components.size());
    for (const auto& [root, comp] : components)
    {
        ranked.push_back(&comp);
    }
    std::sort(ranked.begin(), ranked.end(), [](const CardComponent* a, const CardComponent* b) {
        return a->score > b->score;
    });

    std::vector<std::uint32_t> prunedIndices;
    prunedIndices.reserve(targetLiveTris * 3u + 24u);
    std::size_t keptTris = 0u;
    for (std::size_t i = 0u; i < ranked.size(); ++i)
    {
        const CardComponent* comp = ranked[i];
        if (i == 0u || keptTris < targetLiveTris)
        {
            keptTris += comp->triIndices.size();
            for (const std::size_t ti : comp->triIndices)
            {
                prunedIndices.push_back(indices[ti * 3u + 0u]);
                prunedIndices.push_back(indices[ti * 3u + 1u]);
                prunedIndices.push_back(indices[ti * 3u + 2u]);
            }
        }
    }

    if (!prunedIndices.empty())
    {
        indices.swap(prunedIndices);
    }
}
} // namespace

bool MeshSimplifier::IsBackendAvailable() noexcept
{
    return true;
}

SimplifiedSubmesh MeshSimplifier::Simplify(
    std::span<const NifVertex> vertices,
    std::span<const std::uint32_t> indices,
    const MeshSimplifyOptions& options)
{
    SimplifiedSubmesh passthrough{};
    if (vertices.empty() || indices.size() < 3u)
    {
        passthrough.vertices.assign(vertices.begin(), vertices.end());
        passthrough.indices.assign(indices.begin(), indices.end());
        return passthrough;
    }

    const float ratio = std::clamp(options.targetIndexRatio, 0.05f, 1.0f);
    const std::size_t inputTris = indices.size() / 3u;
    const std::size_t targetTris = std::max<std::size_t>(
        1u,
        static_cast<std::size_t>(std::llround(static_cast<double>(inputTris) * static_cast<double>(ratio))));

    if (ratio >= 0.999f || inputTris <= 4u || targetTris >= inputTris)
    {
        passthrough.vertices.assign(vertices.begin(), vertices.end());
        passthrough.indices.assign(indices.begin(), indices.end());
        return passthrough;
    }

    // 1. Sanitize vertices and filter out-of-range / degenerate triangles before meshoptimizer.
    std::vector<NifVertex> cleanVerts(vertices.size());
    float minU = 0.0f, maxU = 0.0f, minV = 0.0f, maxV = 0.0f;
    bool uvInit = false;
    for (std::size_t i = 0u; i < vertices.size(); ++i)
    {
        cleanVerts[i] = SanitizeVertex(vertices[i]);
        const Vec2& uv = cleanVerts[i].uv;
        if (!uvInit)
        {
            minU = maxU = uv.x;
            minV = maxV = uv.y;
            uvInit = true;
        }
        else
        {
            minU = std::min(minU, uv.x);
            maxU = std::max(maxU, uv.x);
            minV = std::min(minV, uv.y);
            maxV = std::max(maxV, uv.y);
        }
    }

    std::vector<std::uint32_t> cleanIndices;
    cleanIndices.reserve(inputTris * 3u);
    for (std::size_t i = 0u; i + 2u < indices.size(); i += 3u)
    {
        const std::uint32_t i0 = indices[i + 0u];
        const std::uint32_t i1 = indices[i + 1u];
        const std::uint32_t i2 = indices[i + 2u];
        if (i0 >= cleanVerts.size() || i1 >= cleanVerts.size() || i2 >= cleanVerts.size())
        {
            continue;
        }
        if (i0 == i1 || i1 == i2 || i0 == i2)
        {
            continue;
        }
        const Vec3& p0 = cleanVerts[i0].position;
        const Vec3& p1 = cleanVerts[i1].position;
        const Vec3& p2 = cleanVerts[i2].position;
        if (Length(Cross(p1 - p0, p2 - p0)) <= 1e-12f)
        {
            continue;
        }
        cleanIndices.push_back(i0);
        cleanIndices.push_back(i1);
        cleanIndices.push_back(i2);
    }

    const std::size_t cleanTris = cleanIndices.size() / 3u;
    if (cleanTris == 0u)
    {
        return passthrough;
    }
    if (cleanTris <= targetTris)
    {
        return CompactResult(cleanVerts, cleanIndices, 0.0f);
    }

    // 2. Pack contiguous positions (float3) and attributes (normal xyz + uv xy) for meshoptimizer.
    std::vector<std::array<float, 3>> positions(cleanVerts.size());
    std::vector<std::array<float, 5>> attributes(cleanVerts.size());
    for (std::size_t i = 0u; i < cleanVerts.size(); ++i)
    {
        const NifVertex& v = cleanVerts[i];
        positions[i] = { v.position.x, v.position.y, v.position.z };
        attributes[i] = { v.normal.x, v.normal.y, v.normal.z, v.uv.x, v.uv.y };
    }

    // Normalize UV error weight by UV span so tiled Skyrim rock/wall UVs never stall simplification,
    // while unit normals (0.5) strongly preserve cliff ridges, bevels, and shading continuity.
    const float uvSpan = std::max({ maxU - minU, maxV - minV, 1.0f });
    const float uvWeight = 0.25f / uvSpan;
    const float attrWeights[5] = { 0.5f, 0.5f, 0.5f, uvWeight, uvWeight };

    const std::size_t targetIndexCount = std::min(cleanIndices.size(), targetTris * 3u);
    const float targetError = std::isfinite(options.maxGeometricError)
        ? std::clamp(options.maxGeometricError, 1e-4f, 1.0f)
        : 0.04f;
    const unsigned int meshoptOptions =
        (options.lockBorders || options.preserveFoliageSilhouette)
            ? static_cast<unsigned int>(meshopt_SimplifyLockBorder)
            : 0u;

    // 3. Simplify via meshopt_simplifyWithAttributes (preserves normals + UVs + topology,
    //    rejects triangle fold-overs, and locks open borders against cliff/seam tears).
    std::vector<std::uint32_t> simplifiedIndices(cleanIndices.size());
    float resultError = 0.0f;
    const std::size_t outCount = meshopt_simplifyWithAttributes(
        simplifiedIndices.data(),
        cleanIndices.data(),
        cleanIndices.size(),
        positions[0].data(),
        cleanVerts.size(),
        sizeof(positions[0]),
        attributes[0].data(),
        sizeof(attributes[0]),
        attrWeights,
        5u,
        nullptr,
        targetIndexCount,
        targetError,
        meshoptOptions,
        &resultError);

    if (outCount >= 3u)
    {
        simplifiedIndices.resize(outCount);
    }
    else
    {
        simplifiedIndices = cleanIndices;
        resultError = 0.0f;
    }

    // 4. For alpha-tested foliage cards (disconnected 2..8 tri quads/fronds), prune the
    //    smallest/innermost cards when border-locked QEM stops above targetTris.
    if (options.preserveFoliageSilhouette && (simplifiedIndices.size() / 3u) > targetTris)
    {
        PruneSmallestFoliageCards(cleanVerts, simplifiedIndices, targetTris);
    }

    SimplifiedSubmesh result = CompactResult(cleanVerts, simplifiedIndices, resultError);
    if (result.indices.empty())
    {
        return CompactResult(cleanVerts, cleanIndices, 0.0f);
    }
    return result;
}

std::vector<std::uint32_t> MeshSimplifier::SimplifyIndicesInPlace(
    const NifSubmesh& submesh,
    float targetRatio,
    std::uint32_t minTriangles,
    std::uint32_t maxTriangles,
    bool allowUnlockedFallback,
    bool allowSloppyFallback)
{
    if (submesh.vertices.empty() || submesh.indices.size() < 3u)
    {
        return {};
    }

    // 1. Sanitize a temporary copy of vertices (1-to-1 with `submesh.vertices` indices, never
    //    compacted or mutated) and strip out-of-range / degenerate triangles.
    std::vector<NifVertex> cleanVerts(submesh.vertices.size());
    float minU = 0.0f, maxU = 0.0f, minV = 0.0f, maxV = 0.0f;
    bool uvInit = false;
    for (std::size_t i = 0u; i < submesh.vertices.size(); ++i)
    {
        cleanVerts[i] = SanitizeVertex(submesh.vertices[i]);
        const Vec2& uv = cleanVerts[i].uv;
        if (!uvInit)
        {
            minU = maxU = uv.x;
            minV = maxV = uv.y;
            uvInit = true;
        }
        else
        {
            minU = std::min(minU, uv.x);
            maxU = std::max(maxU, uv.x);
            minV = std::min(minV, uv.y);
            maxV = std::max(maxV, uv.y);
        }
    }

    std::vector<std::uint32_t> cleanIndices = StripDegenerateTriangles(cleanVerts, submesh.indices);
    const std::size_t srcTris = cleanIndices.size() / 3u;
    if (srcTris == 0u)
    {
        return {};
    }

    const std::uint32_t clampedMinTris = std::max<std::uint32_t>(1u, minTriangles);
    const std::uint32_t clampedMaxTris = std::max<std::uint32_t>(clampedMinTris, maxTriangles);
    const float ratio = std::isfinite(targetRatio) ? std::clamp(targetRatio, 0.01f, 1.0f) : 1.0f;

    if (ratio >= 0.999f || srcTris <= static_cast<std::size_t>(clampedMinTris))
    {
        return cleanIndices;
    }

    const std::size_t scaledTargetTris = static_cast<std::size_t>(
        std::llround(static_cast<double>(srcTris) * static_cast<double>(ratio)));
    const std::size_t targetTris = std::clamp<std::size_t>(
        scaledTargetTris,
        static_cast<std::size_t>(clampedMinTris),
        static_cast<std::size_t>(clampedMaxTris));

    if (targetTris >= srcTris)
    {
        return cleanIndices;
    }

    // 2. Pack contiguous positions and attributes (normal xyz + uv xy) indexed identically to `submesh.vertices`.
    std::vector<std::array<float, 3>> positions(cleanVerts.size());
    std::vector<std::array<float, 5>> attributes(cleanVerts.size());
    for (std::size_t i = 0u; i < cleanVerts.size(); ++i)
    {
        const NifVertex& v = cleanVerts[i];
        positions[i] = { v.position.x, v.position.y, v.position.z };
        attributes[i] = { v.normal.x, v.normal.y, v.normal.z, v.uv.x, v.uv.y };
    }

    const float uvSpan = std::max({ maxU - minU, maxV - minV, 1.0f });
    const float uvWeight = 0.25f / uvSpan;
    const float attrWeights[5] = { 0.5f, 0.5f, 0.5f, uvWeight, uvWeight };

    const std::size_t targetIndexCount = std::min(cleanIndices.size(), targetTris * 3u);
    constexpr unsigned int kLockedOptions = meshopt_SimplifyLockBorder;

    // 3. Attribute-preserving border-locked pass first.
    constexpr float kAttrTargetError = 0.08f;
    std::vector<std::uint32_t> bestIndices(cleanIndices.size());
    float attrError = 0.0f;
    const std::size_t attrOutCount = meshopt_simplifyWithAttributes(
        bestIndices.data(),
        cleanIndices.data(),
        cleanIndices.size(),
        positions[0].data(),
        cleanVerts.size(),
        sizeof(positions[0]),
        attributes[0].data(),
        sizeof(attributes[0]),
        attrWeights,
        5u,
        nullptr,
        targetIndexCount,
        kAttrTargetError,
        kLockedOptions,
        &attrError);
    bestIndices.resize(attrOutCount);

    const std::size_t stallThreshold = std::min(
        cleanIndices.size(),
        targetIndexCount + std::max<std::size_t>(targetIndexCount / 2u, 30u));

    if (!allowUnlockedFallback)
    {
        // 4a. Legacy border-locked fallback when the attribute pass stalled well above target.
        if (bestIndices.size() < 3u || bestIndices.size() > stallThreshold)
        {
            constexpr float kFallbackTargetError = 0.15f;
            std::vector<std::uint32_t> posIndices(cleanIndices.size());
            float posError = 0.0f;
            const std::size_t posOutCount = meshopt_simplify(
                posIndices.data(),
                cleanIndices.data(),
                cleanIndices.size(),
                positions[0].data(),
                cleanVerts.size(),
                sizeof(positions[0]),
                targetIndexCount,
                kFallbackTargetError,
                kLockedOptions,
                &posError);
            posIndices.resize(posOutCount);
            if (posIndices.size() >= 3u &&
                (bestIndices.size() < 3u || posIndices.size() < bestIndices.size()))
            {
                bestIndices = std::move(posIndices);
            }
        }
    }
    else
    {
        // 4b. Seam-heavy modded NIFs (bricks, modular kits, UV-split rocks) stall under LockBorder.
        //     Run unlocked attribute-preserving QEM first so seams collapse cleanly without UV scrambling.
        if (bestIndices.size() < 3u || bestIndices.size() > stallThreshold)
        {
            const float unlockedAttrErr = allowSloppyFallback ? 0.16f : 0.10f;
            std::vector<std::uint32_t> unlockedAttr(cleanIndices.size());
            float uAttrErr = 0.0f;
            const std::size_t uAttrCount = meshopt_simplifyWithAttributes(
                unlockedAttr.data(),
                cleanIndices.data(),
                cleanIndices.size(),
                positions[0].data(),
                cleanVerts.size(),
                sizeof(positions[0]),
                attributes[0].data(),
                sizeof(attributes[0]),
                attrWeights,
                5u,
                nullptr,
                targetIndexCount,
                unlockedAttrErr,
                0u,
                &uAttrErr);
            unlockedAttr.resize(uAttrCount);
            if (unlockedAttr.size() >= 3u &&
                (bestIndices.size() < 3u || unlockedAttr.size() < bestIndices.size()))
            {
                bestIndices = std::move(unlockedAttr);
            }
        }

        // 4c. Unlocked position-only QEM if still well above target.
        if (bestIndices.size() < 3u || bestIndices.size() > stallThreshold)
        {
            const float unlockedPosErr = allowSloppyFallback ? 0.22f : 0.14f;
            std::vector<std::uint32_t> posIndices(cleanIndices.size());
            float posError = 0.0f;
            const std::size_t posOutCount = meshopt_simplify(
                posIndices.data(),
                cleanIndices.data(),
                cleanIndices.size(),
                positions[0].data(),
                cleanVerts.size(),
                sizeof(positions[0]),
                targetIndexCount,
                unlockedPosErr,
                0u,
                &posError);
            posIndices.resize(posOutCount);
            if (posIndices.size() >= 3u &&
                (bestIndices.size() < 3u || posIndices.size() < bestIndices.size()))
            {
                bestIndices = std::move(posIndices);
            }
        }

        // 4d. Horizon Ultra-Far sloppy fallback for disconnected multi-part 50k-100k tri solid kits.
        const std::size_t sloppyThreshold = std::min(
            cleanIndices.size(),
            targetIndexCount + std::max<std::size_t>((targetIndexCount * 3u) / 4u, 60u));
        if (allowSloppyFallback &&
            !submesh.material.alphaTestEnabled &&
            srcTris >= 256u &&
            (bestIndices.size() < 3u || bestIndices.size() > sloppyThreshold))
        {
            std::vector<std::uint32_t> sloppyIndices(cleanIndices.size());
            float sloppyErr = 0.0f;
            const std::size_t sloppyCount = meshopt_simplifySloppy(
                sloppyIndices.data(),
                cleanIndices.data(),
                cleanIndices.size(),
                positions[0].data(),
                cleanVerts.size(),
                sizeof(positions[0]),
                nullptr,
                targetIndexCount,
                0.25f,
                &sloppyErr);
            sloppyIndices.resize(sloppyCount);
            if (sloppyIndices.size() >= 3u &&
                (bestIndices.size() < 3u || sloppyIndices.size() < bestIndices.size()))
            {
                bestIndices = std::move(sloppyIndices);
            }
        }
    }

    // 5. Strip any degenerate triangles while preserving exact original vertex indices.
    std::vector<std::uint32_t> result = StripDegenerateTriangles(cleanVerts, bestIndices);
    if (result.size() < 3u)
    {
        return cleanIndices;
    }
    return result;
}

} // namespace streamlod
