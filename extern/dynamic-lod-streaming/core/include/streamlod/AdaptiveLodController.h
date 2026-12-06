#pragma once

#include <cstdint>

namespace streamlod
{
enum class AdaptiveLodMode : std::uint32_t
{
    TargetFps = 0u,
    TargetGpuBudgetMs = 1u,
};

struct AdaptiveLodConfig
{
    bool enabled = false;
    AdaptiveLodMode mode = AdaptiveLodMode::TargetFps;
    float targetFps = 60.0f;            // Clamped [30, 240]
    float targetGpuBudgetMs = 3.0f;     // Clamped [0.5, 12.0]
    bool aggressive = false;            // false = 40% floor (protects horizon); true = 15% floor (may trim max distance)
    float minGpuMsForFpsScaling = 0.85f; // CPU-bound guard: don't shrink LOD in TargetFps mode if LOD GPU < this threshold
};

// Pure per-frame GPU cbuffer multipliers produced by AdaptiveLodController (zero cache rebuilds / zero hitches).
struct AdaptiveLodOutput
{
    float qualityScale = 1.0f;        // Overall normalized quality [0.15..1.0] (1.0 = untouched user settings)
    float staticMidDistScale = 1.0f;  // Multiplier on Mid-Range Static LOD distance
    float staticFarDistScale = 1.0f;  // Multiplier on Far-Horizon Static LOD distance
    float staticMinPixelAdd = 0.0f;   // Additive boost (px) on Static Min Projected Size
    float tree3DMaxDistScale = 1.0f;  // Multiplier on 3D Tree handoff distance
    float staticMaxDistScale = 1.0f;  // Multiplier on Static Max Distance (1.0 unless aggressive Wave 3)
    float treeMaxDistScale = 1.0f;    // Multiplier on Tree Impostor Max Distance (1.0 unless aggressive Wave 3)
    bool cpuBoundGuarded = false;     // True when TargetFps is below target but Dynamic LOD GPU ms is tiny
};

// Zero-oscillation, hysteresis-damped closed-loop controller for Dynamic LOD GPU cost.
class AdaptiveLodController
{
public:
    void Reset() noexcept;

    // Advances the controller by one rendered gameplay frame (skip calling while menu/loading paused).
    void Update(
        const AdaptiveLodConfig& config,
        float dtSeconds,
        float totalFrameTimeMs,
        float dynamicLodGpuMs,
        bool gpuSampleValid) noexcept;

    [[nodiscard]] AdaptiveLodOutput CurrentOutput(const AdaptiveLodConfig& config) const noexcept;

    [[nodiscard]] float QualityScale() const noexcept { return qualityScale_; }
    [[nodiscard]] float SmoothedFrameMs() const noexcept { return smoothedFrameMs_; }
    [[nodiscard]] float SmoothedGpuMs() const noexcept { return smoothedGpuMs_; }

private:
    float qualityScale_ = 1.0f;
    float smoothedFrameMs_ = 0.0f;
    float smoothedGpuMs_ = 0.0f;
    float underBudgetHoldSec_ = 0.0f;
    bool initialized_ = false;
    bool cpuBoundGuarded_ = false;
};

[[nodiscard]] AdaptiveLodOutput ComputeAdaptiveLodOutput(float qualityScale, bool aggressive, bool cpuBoundGuarded = false) noexcept;

} // namespace streamlod
