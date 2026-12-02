#include "streamlod/ImpostorCacheFormat.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace streamlod
{
namespace
{
[[nodiscard]] std::uint8_t ClampU8(float v) noexcept
{
    return static_cast<std::uint8_t>(std::clamp(std::lround(v), 0L, 255L));
}

struct ImpostorBlobHeader
{
    std::uint32_t magic = ImpostorAssetBlob::kMagic;
    std::uint32_t version = ImpostorAssetBlob::kVersion;
    std::uint32_t sheetResolution = 0u;
    std::uint32_t gridDim = 0u;
    std::uint32_t dxgiAlbedoFormat = 0u;
    std::uint32_t dxgiNormalRoughFormat = 0u;
    std::uint32_t dxgiDepthFormat = 0u;
    std::uint32_t flags = 0u; // bit 0 = isTruePbr
    float sphereCenterX = 0.0f;
    float sphereCenterY = 0.0f;
    float sphereCenterZ = 0.0f;
    float sphereRadius = 0.0f;
    std::uint32_t albedoMipCount = 0u;
    std::uint32_t normalRoughMipCount = 0u;
    std::uint32_t depthMipCount = 0u;
    std::uint32_t reserved = 0u;
};
static_assert(sizeof(ImpostorBlobHeader) == 64);

struct SerializedMipEntry
{
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::uint32_t rowPitch = 0u;
    std::uint32_t slicePitch = 0u;
    std::uint32_t dataSize = 0u;
};
static_assert(sizeof(SerializedMipEntry) == 20);
} // namespace

std::vector<Rgba8Image> GenerateNormalRoughnessMipChain(
    const Rgba8Image& mip0,
    std::uint32_t maxMipLevels)
{
    std::vector<Rgba8Image> chain;
    if (!mip0.IsValid())
    {
        return chain;
    }
    chain.push_back(mip0);

    while (chain.back().width > 1u || chain.back().height > 1u)
    {
        if (maxMipLevels > 0u && chain.size() >= maxMipLevels)
        {
            break;
        }
        const Rgba8Image& src = chain.back();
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

                Vec3 nSum{};
                float roughSum = 0.0f;
                for (const auto& c : coords)
                {
                    const std::size_t idx = (static_cast<std::size_t>(c[1]) * src.width + c[0]) * 4u;
                    nSum.x += (static_cast<float>(src.pixels[idx + 0u]) / 255.0f) * 2.0f - 1.0f;
                    nSum.y += (static_cast<float>(src.pixels[idx + 1u]) / 255.0f) * 2.0f - 1.0f;
                    nSum.z += (static_cast<float>(src.pixels[idx + 2u]) / 255.0f) * 2.0f - 1.0f;
                    roughSum += static_cast<float>(src.pixels[idx + 3u]);
                }

                const Vec3 n = Normalize(nSum, { 0.0f, 0.0f, 1.0f });
                const std::size_t outIdx = (static_cast<std::size_t>(y) * dst.width + x) * 4u;
                dst.pixels[outIdx + 0u] = ClampU8((n.x * 0.5f + 0.5f) * 255.0f);
                dst.pixels[outIdx + 1u] = ClampU8((n.y * 0.5f + 0.5f) * 255.0f);
                dst.pixels[outIdx + 2u] = ClampU8((n.z * 0.5f + 0.5f) * 255.0f);
                dst.pixels[outIdx + 3u] = ClampU8(roughSum * 0.25f);
            }
        }
        chain.push_back(std::move(dst));
    }

    return chain;
}

std::vector<R8Image> GenerateDepthMipChain(
    const R8Image& mip0,
    std::uint32_t maxMipLevels)
{
    std::vector<R8Image> chain;
    if (!mip0.IsValid())
    {
        return chain;
    }
    chain.push_back(mip0);

    while (chain.back().width > 1u || chain.back().height > 1u)
    {
        if (maxMipLevels > 0u && chain.size() >= maxMipLevels)
        {
            break;
        }
        const R8Image& src = chain.back();
        R8Image dst{};
        dst.width = std::max(1u, src.width / 2u);
        dst.height = std::max(1u, src.height / 2u);
        dst.pixels.resize(static_cast<std::size_t>(dst.width) * dst.height);

        for (std::uint32_t y = 0; y < dst.height; ++y)
        {
            const std::uint32_t sy0 = std::min(y * 2u, src.height - 1u);
            const std::uint32_t sy1 = std::min(y * 2u + 1u, src.height - 1u);
            for (std::uint32_t x = 0; x < dst.width; ++x)
            {
                const std::uint32_t sx0 = std::min(x * 2u, src.width - 1u);
                const std::uint32_t sx1 = std::min(x * 2u + 1u, src.width - 1u);
                const std::uint32_t sum =
                    static_cast<std::uint32_t>(src.pixels[static_cast<std::size_t>(sy0) * src.width + sx0]) +
                    static_cast<std::uint32_t>(src.pixels[static_cast<std::size_t>(sy0) * src.width + sx1]) +
                    static_cast<std::uint32_t>(src.pixels[static_cast<std::size_t>(sy1) * src.width + sx0]) +
                    static_cast<std::uint32_t>(src.pixels[static_cast<std::size_t>(sy1) * src.width + sx1]);
                dst.pixels[static_cast<std::size_t>(y) * dst.width + x] =
                    static_cast<std::uint8_t>((sum + 2u) / 4u);
            }
        }
        chain.push_back(std::move(dst));
    }

    return chain;
}

std::vector<std::uint8_t> ImpostorAssetBlob::Serialize() const
{
    ImpostorBlobHeader hdr{};
    hdr.sheetResolution = sheetResolution;
    hdr.gridDim = gridDim;
    hdr.dxgiAlbedoFormat = dxgiAlbedoFormat;
    hdr.dxgiNormalRoughFormat = dxgiNormalRoughFormat;
    hdr.dxgiDepthFormat = dxgiDepthFormat;
    hdr.flags = isTruePbr ? 1u : 0u;
    hdr.sphereCenterX = framingSphere.center.x;
    hdr.sphereCenterY = framingSphere.center.y;
    hdr.sphereCenterZ = framingSphere.center.z;
    hdr.sphereRadius = framingSphere.radius;
    hdr.albedoMipCount = static_cast<std::uint32_t>(albedoMips.size());
    hdr.normalRoughMipCount = static_cast<std::uint32_t>(normalRoughMips.size());
    hdr.depthMipCount = static_cast<std::uint32_t>(depthMips.size());

    std::size_t totalBytes = sizeof(hdr);
    const auto measureChain = [&](const std::vector<ImpostorMipSlice>& chain) {
        for (const auto& m : chain)
        {
            totalBytes += sizeof(SerializedMipEntry) + m.bytes.size();
        }
    };
    measureChain(albedoMips);
    measureChain(normalRoughMips);
    measureChain(depthMips);

    std::vector<std::uint8_t> out;
    out.reserve(totalBytes);
    const auto appendBytes = [&](const void* ptr, std::size_t len) {
        const auto* b = static_cast<const std::uint8_t*>(ptr);
        out.insert(out.end(), b, b + len);
    };
    appendBytes(&hdr, sizeof(hdr));

    const auto writeChain = [&](const std::vector<ImpostorMipSlice>& chain) {
        for (const auto& m : chain)
        {
            SerializedMipEntry e{};
            e.width = m.width;
            e.height = m.height;
            e.rowPitch = m.rowPitch;
            e.slicePitch = m.slicePitch;
            e.dataSize = static_cast<std::uint32_t>(m.bytes.size());
            appendBytes(&e, sizeof(e));
            if (!m.bytes.empty())
            {
                appendBytes(m.bytes.data(), m.bytes.size());
            }
        }
    };
    writeChain(albedoMips);
    writeChain(normalRoughMips);
    writeChain(depthMips);

    return out;
}

std::optional<ImpostorAssetBlob> ImpostorAssetBlob::Deserialize(std::span<const std::uint8_t> bytes)
{
    if (bytes.size() < sizeof(ImpostorBlobHeader))
    {
        return std::nullopt;
    }

    ImpostorBlobHeader hdr{};
    std::memcpy(&hdr, bytes.data(), sizeof(hdr));
    if (hdr.magic != kMagic || hdr.version != kVersion ||
        hdr.sheetResolution == 0u || hdr.gridDim == 0u ||
        hdr.albedoMipCount > 16u || hdr.normalRoughMipCount > 16u || hdr.depthMipCount > 16u)
    {
        return std::nullopt;
    }

    ImpostorAssetBlob blob{};
    blob.sheetResolution = hdr.sheetResolution;
    blob.gridDim = hdr.gridDim;
    blob.dxgiAlbedoFormat = hdr.dxgiAlbedoFormat;
    blob.dxgiNormalRoughFormat = hdr.dxgiNormalRoughFormat;
    blob.dxgiDepthFormat = hdr.dxgiDepthFormat;
    blob.isTruePbr = (hdr.flags & 1u) != 0u;
    blob.framingSphere.center = { hdr.sphereCenterX, hdr.sphereCenterY, hdr.sphereCenterZ };
    blob.framingSphere.radius = hdr.sphereRadius;

    std::size_t pos = sizeof(hdr);
    const auto readChain = [&](std::uint32_t count, std::vector<ImpostorMipSlice>& dst) -> bool {
        dst.resize(count);
        for (std::uint32_t i = 0u; i < count; ++i)
        {
            if (pos + sizeof(SerializedMipEntry) > bytes.size()) return false;
            SerializedMipEntry e{};
            std::memcpy(&e, bytes.data() + pos, sizeof(e));
            pos += sizeof(e);
            if (pos + e.dataSize > bytes.size()) return false;

            dst[i].width = e.width;
            dst[i].height = e.height;
            dst[i].rowPitch = e.rowPitch;
            dst[i].slicePitch = e.slicePitch;
            dst[i].bytes.assign(bytes.data() + pos, bytes.data() + pos + e.dataSize);
            pos += e.dataSize;
        }
        return true;
    };

    if (!readChain(hdr.albedoMipCount, blob.albedoMips) ||
        !readChain(hdr.normalRoughMipCount, blob.normalRoughMips) ||
        !readChain(hdr.depthMipCount, blob.depthMips) ||
        pos != bytes.size())
    {
        return std::nullopt;
    }

    return blob;
}

} // namespace streamlod
