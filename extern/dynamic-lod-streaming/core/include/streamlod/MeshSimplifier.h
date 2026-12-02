#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "streamlod/NifLoader.h"

namespace streamlod
{
struct MeshSimplifyOptions
{
    float targetIndexRatio = 0.25f;
    float maxGeometricError = 0.02f;
    bool lockBorders = true;
    bool preserveFoliageSilhouette = true;
};

struct SimplifiedSubmesh
{
    std::vector<NifVertex> vertices;
    std::vector<std::uint32_t> indices;
    float achievedError = 0.0f;
};

// Coverage-aware mesh simplification wrapper (backed by meshoptimizer in M1b / M3).
// In M0 this exposes the stable API and an identity passthrough fallback when meshoptimizer
// is not linked yet.
class MeshSimplifier
{
public:
    [[nodiscard]] static bool IsBackendAvailable() noexcept;

    [[nodiscard]] static SimplifiedSubmesh Simplify(
        std::span<const NifVertex> vertices,
        std::span<const std::uint32_t> indices,
        const MeshSimplifyOptions& options = {});
};

} // namespace streamlod
