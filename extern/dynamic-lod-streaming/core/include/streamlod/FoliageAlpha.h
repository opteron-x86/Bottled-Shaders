#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace streamlod
{
struct Rgba8Image
{
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    // Tightly packed RGBA8 pixels: size == width * height * 4.
    std::vector<std::uint8_t> pixels;

    [[nodiscard]] bool IsValid() const noexcept
    {
        return width > 0u && height > 0u &&
               pixels.size() == static_cast<std::size_t>(width) * height * 4u;
    }
};

struct FoliageMipOptions
{
    // Alpha-test cutoff threshold in [0, 1] (Skyrim foliage default is ~0.5 = 128/255).
    float alphaCutoff = 0.5f;
    // Extra alpha headroom to survive BC7 block quantization without dropping thin pine needles.
    float bc7Headroom = 0.03f;
    // Number of RGB dilation passes before downsampling (0 = auto-dilate entire transparent border).
    std::uint32_t dilationPasses = 8u;
    // Alpha threshold below which a texel is considered transparent for RGB bleed dilation.
    std::uint8_t transparentAlphaThreshold = 16u;
    // Maximum mip levels to generate (0 = full chain down to 1x1).
    std::uint32_t maxMipLevels = 0u;
};

// Computes fraction of texels with normalized alpha >= alphaCutoff.
[[nodiscard]] float ComputeAlphaCoverage(const Rgba8Image& image, float alphaCutoff) noexcept;

// Fills RGB channels of transparent texels (alpha < transparentAlphaThreshold) by iteratively
// bleeding color from neighboring opaque/semi-opaque texels. Prevents black-fringe darkening on
// modded PBR pine needles when filtered or mipped (see docs/HANDOFF_CONTEXT.md lesson #1).
void DilateTransparentRgb(
    Rgba8Image& image,
    std::uint8_t transparentAlphaThreshold = 16u,
    std::uint32_t maxPasses = 8u);

// Generates a coverage-preserving mipmap chain from mip 0 (including mip 0 after optional RGB dilation).
// Each mip > 0 solves for an alpha multiplier via binary search so its coverage at `alphaCutoff`
// matches mip 0's coverage (plus optional BC7 quantization headroom).
[[nodiscard]] std::vector<Rgba8Image> GenerateCoveragePreservingMipChain(
    const Rgba8Image& mip0,
    const FoliageMipOptions& options = {});

} // namespace streamlod
