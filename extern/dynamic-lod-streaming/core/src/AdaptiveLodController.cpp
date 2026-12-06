#include "streamlod/AdaptiveLodController.h"

#include <algorithm>
#include <cmath>

namespace streamlod
{
namespace
{
[[nodiscard]] float Lerp(float a, float b, float t) noexcept
{
    return a + (b - a) * std::clamp(t, 0.0f, 1.0f);
}

[[nodiscard]] float SmoothStep01(float edge0, float edge1, float x) noexcept
{
    if (std::abs(edge1 - edge0) < 1e-6f)
    {
        return (x >= edge1) ? 1.0f : 0.0f;
    }
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
} // namespace

void AdaptiveLodController::Reset() noexcept
{
    qualityScale_ = 1.0f;
    smoothedFrameMs_ = 0.0f;
    smoothedGpuMs_ = 0.0f;
    underBudgetHoldSec_ = 0.0f;
    initialized_ = false;
    cpuBoundGuarded_ = false;
}

void AdaptiveLodController::Update(
    const AdaptiveLodConfig& config,
    float dtSeconds,
    float totalFrameTimeMs,
    float dynamicLodGpuMs,
    bool gpuSampleValid) noexcept
{
    if (!config.enabled)
    {
        Reset();
        return;
    }

    if (!std::isfinite(dtSeconds) || dtSeconds <= 1e-5f)
    {
        return;
    }
    const float dt = std::clamp(dtSeconds, 0.001f, 0.1f);
    const float frameMs = (std::isfinite(totalFrameTimeMs) && totalFrameTimeMs > 0.1f)
        ? std::clamp(totalFrameTimeMs, 1.0f, 250.0f)
        : (dt * 1000.0f);
    const float gpuMs = (gpuSampleValid && std::isfinite(dynamicLodGpuMs) && dynamicLodGpuMs >= 0.0f)
        ? std::clamp(dynamicLodGpuMs, 0.0f, 100.0f)
        : 0.0f;

    // Exponential moving average with ~0.25s time constant to reject single-frame micro-stutters.
    const float emaAlpha = 1.0f - std::exp(-dt / 0.25f);
    if (!initialized_)
    {
        smoothedFrameMs_ = frameMs;
        smoothedGpuMs_ = gpuSampleValid ? gpuMs : 0.0f;
        initialized_ = true;
    }
    else
    {
        smoothedFrameMs_ += (frameMs - smoothedFrameMs_) * emaAlpha;
        if (gpuSampleValid)
        {
            smoothedGpuMs_ += (gpuMs - smoothedGpuMs_) * emaAlpha;
        }
    }

    const float minFloor = config.aggressive ? 0.15f : 0.40f;
    cpuBoundGuarded_ = false;

    float overRatio = 0.0f;
    float underRatio = 0.0f;

    if (config.mode == AdaptiveLodMode::TargetGpuBudgetMs)
    {
        if (!gpuSampleValid)
        {
            // No GPU timing sample available — stay gently parked without swinging.
            qualityScale_ = std::clamp(qualityScale_, minFloor, 1.0f);
            return;
        }
        const float budget = std::clamp(config.targetGpuBudgetMs, 0.5f, 12.0f);
        const float upperBand = budget * 1.06f;
        const float lowerBand = budget * 0.88f;
        if (smoothedGpuMs_ > upperBand)
        {
            overRatio = (smoothedGpuMs_ - upperBand) / budget;
        }
        else if (smoothedGpuMs_ < lowerBand)
        {
            underRatio = (lowerBand - smoothedGpuMs_) / budget;
        }
    }
    else
    {
        const float targetFps = std::clamp(config.targetFps, 30.0f, 240.0f);
        const float targetFrameMs = 1000.0f / targetFps;
        const float upperBand = targetFrameMs * 1.05f;
        const float lowerBand = targetFrameMs * 0.90f;

        if (smoothedFrameMs_ > upperBand)
        {
            const float guardMs = std::max(0.0f, config.minGpuMsForFpsScaling);
            if (gpuSampleValid && smoothedGpuMs_ < guardMs)
            {
                // Whole-frame dip is CPU-bound or non-LOD; do not crush LOD needlessly.
                cpuBoundGuarded_ = true;
                underBudgetHoldSec_ = 0.0f;
            }
            else
            {
                overRatio = (smoothedFrameMs_ - upperBand) / targetFrameMs;
            }
        }
        else if (smoothedFrameMs_ < lowerBand)
        {
            underRatio = (lowerBand - smoothedFrameMs_) / targetFrameMs;
        }
    }

    if (overRatio > 0.0f)
    {
        underBudgetHoldSec_ = 0.0f;
        const float downRate = std::clamp(0.14f + overRatio * 0.55f, 0.08f, 0.45f);
        qualityScale_ -= downRate * dt;
    }
    else if (underRatio > 0.0f)
    {
        // Require sustained headroom before climbing back up to eliminate oscillation/pumping.
        underBudgetHoldSec_ += dt;
        constexpr float kRecoveryDelaySec = 0.80f;
        if (underBudgetHoldSec_ >= kRecoveryDelaySec)
        {
            const float upRate = std::clamp(0.05f + underRatio * 0.16f, 0.04f, 0.14f);
            qualityScale_ += upRate * dt;
        }
    }
    else
    {
        // Inside deadband — decay recovery timer smoothly and keep current quality rock-solid.
        underBudgetHoldSec_ = std::max(0.0f, underBudgetHoldSec_ - dt * 0.5f);
    }

    qualityScale_ = std::clamp(qualityScale_, minFloor, 1.0f);
}

AdaptiveLodOutput ComputeAdaptiveLodOutput(float qualityScale, bool aggressive, bool cpuBoundGuarded) noexcept
{
    AdaptiveLodOutput out{};
    const float minFloor = aggressive ? 0.15f : 0.40f;
    const float q = std::clamp(qualityScale, minFloor, 1.0f);
    out.qualityScale = q;
    out.cpuBoundGuarded = cpuBoundGuarded;

    if (q >= 0.999f)
    {
        return out;
    }

    // Wave 1 (1.00 -> 0.65): nearly invisible static Mid/Far LOD pull-in + modest small-clutter pixel cull.
    const float w1 = SmoothStep01(1.00f, 0.65f, q);
    // Wave 2 (0.75 -> 0.40): pull 3D Trees smoothly into impostors + further static tier compression.
    const float w2 = SmoothStep01(0.75f, 0.40f, q);
    // Wave 3 (0.40 -> 0.15, aggressive only): trim horizon draw distances as a last resort.
    const float w3 = aggressive ? SmoothStep01(0.40f, 0.15f, q) : 0.0f;

    out.staticMidDistScale = Lerp(1.0f, 0.55f, w1) * Lerp(1.0f, 0.64f, w2);
    out.staticFarDistScale = Lerp(1.0f, 0.60f, w1) * Lerp(1.0f, 0.66f, w2);
    out.staticMinPixelAdd = Lerp(0.0f, 2.5f, w1) + Lerp(0.0f, 2.5f, w2) + Lerp(0.0f, 3.5f, w3);
    out.tree3DMaxDistScale = Lerp(1.0f, 0.50f, w2) * Lerp(1.0f, 0.50f, w3);
    out.staticMaxDistScale = Lerp(1.0f, 0.60f, w3);
    out.treeMaxDistScale = Lerp(1.0f, 0.65f, w3);
    return out;
}

AdaptiveLodOutput AdaptiveLodController::CurrentOutput(const AdaptiveLodConfig& config) const noexcept
{
    if (!config.enabled)
    {
        return AdaptiveLodOutput{};
    }
    return ComputeAdaptiveLodOutput(qualityScale_, config.aggressive, cpuBoundGuarded_);
}

} // namespace streamlod
