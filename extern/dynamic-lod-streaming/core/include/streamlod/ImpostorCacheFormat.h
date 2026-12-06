#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "streamlod/FoliageAlpha.h"
#include "streamlod/Types.h"

namespace streamlod
{
struct R8Image
{
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::vector<std::uint8_t> pixels;

    [[nodiscard]] bool IsValid() const noexcept
    {
        return width > 0u && height > 0u &&
               pixels.size() == static_cast<std::size_t>(width) * height;
    }
};

// Generates a mip chain for an RGBA8 object-space normal (RGB encoded 0..255) + roughness (A) sheet,
// re-normalizing the averaged RGB normal at every mip level so lighting stays crisp at long range.
[[nodiscard]] std::vector<Rgba8Image> GenerateNormalRoughnessMipChain(
    const Rgba8Image& mip0,
    std::uint32_t maxMipLevels = 0u);

// Generates a box-filtered mip chain for an R8 normalized depth-offset sheet.
[[nodiscard]] std::vector<R8Image> GenerateDepthMipChain(
    const R8Image& mip0,
    std::uint32_t maxMipLevels = 0u);

// Describes one compressed (BC3/BC4) or uncompressed mip subresource stored inside a `.imp` DDC entry.
struct ImpostorMipSlice
{
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::uint32_t rowPitch = 0u;
    std::uint32_t slicePitch = 0u;
    std::vector<std::uint8_t> bytes;
};

// Complete serialized octahedral impostor payload persisted under `StreamLOD/DDC/trees/<hh>/<hash>.imp`.
struct ImpostorAssetBlob
{
    static constexpr std::uint32_t kMagic = 0x4D494C53u; // 'SLIM'
    static constexpr std::uint32_t kVersion = 1u;

    std::uint32_t sheetResolution = 512u;
    std::uint32_t gridDim = 8u;
    std::uint32_t dxgiAlbedoFormat = 0u;       // e.g. DXGI_FORMAT_BC3_UNORM (77) or R8G8B8A8_UNORM (28)
    std::uint32_t dxgiNormalRoughFormat = 0u;
    std::uint32_t dxgiDepthFormat = 0u;        // e.g. DXGI_FORMAT_BC4_UNORM (80) or R8_UNORM (61)
    BoundingSphere framingSphere{};
    bool isTruePbr = false;

    std::vector<ImpostorMipSlice> albedoMips;
    std::vector<ImpostorMipSlice> normalRoughMips;
    std::vector<ImpostorMipSlice> depthMips;

    [[nodiscard]] std::vector<std::uint8_t> Serialize() const;
    [[nodiscard]] static std::optional<ImpostorAssetBlob> Deserialize(std::span<const std::uint8_t> bytes);
};

} // namespace streamlod
