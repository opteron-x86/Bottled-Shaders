#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "streamlod/NifLoader.h"

namespace streamlod
{
struct MeshSimplifyOptions
{
    float targetIndexRatio = 0.35f;
    float maxGeometricError = 0.04f;
    bool lockBorders = true;
    bool preserveFoliageSilhouette = false;
};

struct SimplifiedSubmesh
{
    std::vector<NifVertex> vertices;
    std::vector<std::uint32_t> indices;
    float achievedError = 0.0f;
};

// Attribute-preserving Quadric Error Metric (QEM) mesh simplifier powered by vendored
// MIT meshoptimizer (`meshopt_simplifyWithAttributes` with border/seam locking) plus
// silhouette-preserving foliage card pruning for alpha-tested Skyrim tree canopies.
class MeshSimplifier
{
public:
    [[nodiscard]] static bool IsBackendAvailable() noexcept;

    [[nodiscard]] static SimplifiedSubmesh Simplify(
        std::span<const NifVertex> vertices,
        std::span<const std::uint32_t> indices,
        const MeshSimplifyOptions& options = {});

    // Simplifies `submesh.indices` directly against `submesh.vertices` WITHOUT compacting
    // or mutating the vertex buffer, returning a valid reduced index buffer referencing
    // the original vertex indices (for shared-vertex multi-tier Near/Mid/Ultra-Far LODs).
    // When `allowUnlockedFallback` is true and border-locked QEM stalls on seam-heavy NIFs,
    // falls back to unlocked attribute-preserving QEM (and optionally `meshopt_simplifySloppy`
    // for horizon Ultra-Far tiers when `allowSloppyFallback` is true).
    [[nodiscard]] static std::vector<std::uint32_t> SimplifyIndicesInPlace(
        const NifSubmesh& submesh,
        float targetRatio,
        std::uint32_t minTriangles = 16u,
        std::uint32_t maxTriangles = 65536u,
        bool allowUnlockedFallback = false,
        bool allowSloppyFallback = false);
};

} // namespace streamlod
