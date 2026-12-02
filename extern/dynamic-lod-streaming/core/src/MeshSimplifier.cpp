#include "streamlod/MeshSimplifier.h"

namespace streamlod
{
bool MeshSimplifier::IsBackendAvailable() noexcept
{
#if defined(STREAMLOD_HAS_MESHOPTIMIZER)
    return true;
#else
    return false;
#endif
}

SimplifiedSubmesh MeshSimplifier::Simplify(
    std::span<const NifVertex> vertices,
    std::span<const std::uint32_t> indices,
    const MeshSimplifyOptions& /*options*/)
{
    // Passthrough fallback in M0; meshoptimizer coverage-aware simplification lands in M1b/M3.
    SimplifiedSubmesh out{};
    out.vertices.assign(vertices.begin(), vertices.end());
    out.indices.assign(indices.begin(), indices.end());
    out.achievedError = 0.0f;
    return out;
}

} // namespace streamlod
