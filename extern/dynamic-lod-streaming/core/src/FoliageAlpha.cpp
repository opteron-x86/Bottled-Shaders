#include "streamlod/FoliageAlpha.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace streamlod
{
namespace
{
[[nodiscard]] std::uint8_t ClampToU8(float v) noexcept
{
    return static_cast<std::uint8_t>(std::clamp(std::lround(v), 0L, 255L));
}

[[nodiscard]] float ComputeScaledCoverage(
    const Rgba8Image& image,
    float alphaCutoff,
    float alphaScale) noexcept
{
    if (!image.IsValid())
    {
        return 0.0f;
    }
    const std::size_t pixelCount = static_cast<std::size_t>(image.width) * image.height;
    std::size_t passed = 0u;
    for (std::size_t i = 0; i < pixelCount; ++i)
    {
        const float a = (static_cast<float>(image.pixels[i * 4u + 3u]) / 255.0f) * alphaScale;
        if (a >= alphaCutoff)
        {
            ++passed;
        }
    }
    return static_cast<float>(passed) / static_cast<float>(pixelCount);
}

[[nodiscard]] Rgba8Image DownsampleBox2x2(const Rgba8Image& src)
{
    Rgba8Image dst{};
    dst.width = std::max(1u, src.width / 2u);
    dst.height = std::max(1u, src.height / 2u);
    dst.pixels.resize(static_cast<std::size_t>(dst.width) * dst.height * 4u);

    for (std::uint32_t y = 0; y < dst.height; ++y)
    {
        const std::uint32_t sy0 = std::min(y * 2u, src.height - 1u);
        const std::uint32_t sy1 = std::min(y * 2u + 1u, src.height - 1u);
        for (std::uint32_t x = 0; x < dst.width; ++x)
        {
            const std::uint32_t sx0 = std::min(x * 2u, src.width - 1u);
            const std::uint32_t sx1 = std::min(x * 2u + 1u, src.width - 1u);

            const std::uint32_t coords[4][2] = {
                { sx0, sy0 }, { sx1, sy0 }, { sx0, sy1 }, { sx1, sy1 }
            };

            float rWeighted = 0.0f;
            float gWeighted = 0.0f;
            float bWeighted = 0.0f;
            float weightSum = 0.0f;
            float rPlain = 0.0f;
            float gPlain = 0.0f;
            float bPlain = 0.0f;
            float aSum = 0.0f;

            for (const auto& c : coords)
            {
                const std::size_t idx =
                    (static_cast<std::size_t>(c[1]) * src.width + c[0]) * 4u;
                const float r = static_cast<float>(src.pixels[idx + 0u]);
                const float g = static_cast<float>(src.pixels[idx + 1u]);
                const float b = static_cast<float>(src.pixels[idx + 2u]);
                const float a = static_cast<float>(src.pixels[idx + 3u]);

                rPlain += r;
                gPlain += g;
                bPlain += b;
                aSum += a;

                if (a > 0.0f)
                {
                    rWeighted += r * a;
                    gWeighted += g * a;
                    bWeighted += b * a;
                    weightSum += a;
                }
            }

            const std::size_t outIdx = (static_cast<std::size_t>(y) * dst.width + x) * 4u;
            if (weightSum > 0.0f)
            {
                dst.pixels[outIdx + 0u] = ClampToU8(rWeighted / weightSum);
                dst.pixels[outIdx + 1u] = ClampToU8(gWeighted / weightSum);
                dst.pixels[outIdx + 2u] = ClampToU8(bWeighted / weightSum);
            }
            else
            {
                dst.pixels[outIdx + 0u] = ClampToU8(rPlain * 0.25f);
                dst.pixels[outIdx + 1u] = ClampToU8(gPlain * 0.25f);
                dst.pixels[outIdx + 2u] = ClampToU8(bPlain * 0.25f);
            }
            dst.pixels[outIdx + 3u] = ClampToU8(aSum * 0.25f);
        }
    }

    return dst;
}
} // namespace

float ComputeAlphaCoverage(const Rgba8Image& image, float alphaCutoff) noexcept
{
    return ComputeScaledCoverage(image, alphaCutoff, 1.0f);
}

void DilateTransparentRgb(
    Rgba8Image& image,
    std::uint8_t transparentAlphaThreshold,
    std::uint32_t maxPasses)
{
    if (!image.IsValid())
    {
        return;
    }

    const std::size_t pixelCount = static_cast<std::size_t>(image.width) * image.height;
    std::vector<std::uint8_t> filled(pixelCount, 0u);
    std::size_t unfilledCount = 0u;
    for (std::size_t i = 0; i < pixelCount; ++i)
    {
        if (image.pixels[i * 4u + 3u] >= transparentAlphaThreshold)
        {
            filled[i] = 1u;
        }
        else
        {
            ++unfilledCount;
        }
    }

    if (unfilledCount == 0u || unfilledCount == pixelCount)
    {
        return;
    }

    const std::uint32_t limit = maxPasses == 0u ? std::max(image.width, image.height) : maxPasses;
    std::vector<std::uint8_t> nextPixels = image.pixels;
    std::vector<std::uint8_t> nextFilled = filled;

    constexpr int kDx[8] = { -1, 0, 1, -1, 1, -1, 0, 1 };
    constexpr int kDy[8] = { -1, -1, -1, 0, 0, 1, 1, 1 };
    constexpr float kWeight[8] = { 0.7071f, 1.0f, 0.7071f, 1.0f, 1.0f, 0.7071f, 1.0f, 0.7071f };

    for (std::uint32_t pass = 0; pass < limit && unfilledCount > 0u; ++pass)
    {
        bool progressed = false;

        for (std::uint32_t y = 0; y < image.height; ++y)
        {
            for (std::uint32_t x = 0; x < image.width; ++x)
            {
                const std::size_t idx = static_cast<std::size_t>(y) * image.width + x;
                if (filled[idx] != 0u)
                {
                    continue;
                }

                float sumR = 0.0f;
                float sumG = 0.0f;
                float sumB = 0.0f;
                float sumW = 0.0f;

                for (int n = 0; n < 8; ++n)
                {
                    const int nx = static_cast<int>(x) + kDx[n];
                    const int ny = static_cast<int>(y) + kDy[n];
                    if (nx < 0 || ny < 0 ||
                        nx >= static_cast<int>(image.width) ||
                        ny >= static_cast<int>(image.height))
                    {
                        continue;
                    }
                    const std::size_t nIdx =
                        static_cast<std::size_t>(ny) * image.width + static_cast<std::size_t>(nx);
                    if (filled[nIdx] == 0u)
                    {
                        continue;
                    }
                    const float w = kWeight[n];
                    sumR += static_cast<float>(image.pixels[nIdx * 4u + 0u]) * w;
                    sumG += static_cast<float>(image.pixels[nIdx * 4u + 1u]) * w;
                    sumB += static_cast<float>(image.pixels[nIdx * 4u + 2u]) * w;
                    sumW += w;
                }

                if (sumW > 0.0f)
                {
                    nextPixels[idx * 4u + 0u] = ClampToU8(sumR / sumW);
                    nextPixels[idx * 4u + 1u] = ClampToU8(sumG / sumW);
                    nextPixels[idx * 4u + 2u] = ClampToU8(sumB / sumW);
                    nextFilled[idx] = 1u;
                    --unfilledCount;
                    progressed = true;
                }
            }
        }

        image.pixels.swap(nextPixels);
        filled.swap(nextFilled);
        nextPixels = image.pixels;
        nextFilled = filled;

        if (!progressed)
        {
            break;
        }
    }
}

std::vector<Rgba8Image> GenerateCoveragePreservingMipChain(
    const Rgba8Image& mip0,
    const FoliageMipOptions& options)
{
    std::vector<Rgba8Image> chain;
    if (!mip0.IsValid())
    {
        return chain;
    }

    Rgba8Image level0 = mip0;
    DilateTransparentRgb(level0, options.transparentAlphaThreshold, options.dilationPasses);
    const float targetCoverage = ComputeAlphaCoverage(level0, options.alphaCutoff);
    Rgba8Image unscaledPrev = level0;
    chain.push_back(std::move(level0));

    while (unscaledPrev.width > 1u || unscaledPrev.height > 1u)
    {
        if (options.maxMipLevels > 0u && chain.size() >= options.maxMipLevels)
        {
            break;
        }

        // Downsample from the unscaled previous mip so per-mip alpha scaling
        // and BC7 headroom never compound across successive mip levels.
        Rgba8Image unscaledNext = DownsampleBox2x2(unscaledPrev);
        Rgba8Image next = unscaledNext;

        if (targetCoverage > 0.0f && targetCoverage < 1.0f)
        {
            // Binary-search alpha multiplier so coverage at options.alphaCutoff matches mip 0.
            float lo = 0.25f;
            float hi = 4.0f;
            float bestScale = 1.0f;
            float bestErr = std::abs(ComputeScaledCoverage(next, options.alphaCutoff, 1.0f) - targetCoverage);

            for (int iter = 0; iter < 20; ++iter)
            {
                const float mid = 0.5f * (lo + hi);
                const float cov = ComputeScaledCoverage(next, options.alphaCutoff, mid);
                const float err = std::abs(cov - targetCoverage);
                if (err < bestErr)
                {
                    bestErr = err;
                    bestScale = mid;
                }
                if (cov < targetCoverage)
                {
                    lo = mid;
                }
                else
                {
                    hi = mid;
                }
            }

            const std::size_t count = static_cast<std::size_t>(next.width) * next.height;
            for (std::size_t i = 0; i < count; ++i)
            {
                const std::uint8_t aRaw = next.pixels[i * 4u + 3u];
                if (aRaw == 0u)
                {
                    continue;
                }
                float aNorm = (static_cast<float>(aRaw) / 255.0f) * bestScale;
                // Only give BC7 quantization headroom to texels that already pass alpha test,
                // preventing sub-cutoff fringe texels from flipping opaque.
                if (aNorm >= options.alphaCutoff && options.bc7Headroom > 0.0f)
                {
                    aNorm += options.bc7Headroom;
                }
                next.pixels[i * 4u + 3u] = ClampToU8(std::clamp(aNorm, 0.0f, 1.0f) * 255.0f);
            }
        }

        DilateTransparentRgb(next, options.transparentAlphaThreshold, std::min(options.dilationPasses, 4u));
        unscaledPrev = std::move(unscaledNext);
        chain.push_back(std::move(next));
    }

    return chain;
}

} // namespace streamlod
