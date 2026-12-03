#include "streamlod/TreeMeshCacheFormat.h"

#include <cstring>

namespace streamlod
{
namespace
{
struct TreeMeshBlobHeader
{
    std::uint32_t magic = TreeMeshAssetBlob::kMagic;
    std::uint32_t version = TreeMeshAssetBlob::kVersion;
    std::uint32_t flags = 0u; // bit 0 = isTruePbr
    std::uint32_t submeshCount = 0u;
    float sphereCenterX = 0.0f;
    float sphereCenterY = 0.0f;
    float sphereCenterZ = 0.0f;
    float sphereRadius = 0.0f;
};
static_assert(sizeof(TreeMeshBlobHeader) == 32);

struct SerializedSubmeshHeader
{
    std::uint32_t diffuseLen = 0u;
    std::uint32_t rmaosLen = 0u;
    std::uint32_t vertexCount = 0u;
    std::uint32_t indexCount = 0u;
    float colorScale[3]{ 1.0f, 1.0f, 1.0f };
    float alphaTestThreshold = 0.5f;
    float roughnessScale = 1.0f;
    float roughnessOffset = 0.0f;
    std::uint32_t materialFlags = 0u;
    std::uint32_t reserved = 0u;
};
static_assert(sizeof(SerializedSubmeshHeader) == 48);

template <typename T>
void AppendPod(std::vector<std::uint8_t>& out, const T& val)
{
    const auto* raw = reinterpret_cast<const std::uint8_t*>(&val);
    out.insert(out.end(), raw, raw + sizeof(T));
}

template <typename T>
bool ReadPod(std::span<const std::uint8_t> bytes, std::size_t& offset, T& out) noexcept
{
    if (offset + sizeof(T) > bytes.size())
    {
        return false;
    }
    std::memcpy(&out, bytes.data() + offset, sizeof(T));
    offset += sizeof(T);
    return true;
}
} // namespace

std::vector<std::uint8_t> TreeMeshAssetBlob::Serialize() const
{
    std::size_t estSize = sizeof(TreeMeshBlobHeader);
    for (const auto& sm : submeshes)
    {
        estSize += sizeof(SerializedSubmeshHeader) + sm.diffusePath.size() + sm.rmaosPath.size() +
                   sm.vertices.size() * sizeof(NifVertex) + sm.indices.size() * sizeof(std::uint32_t);
    }

    std::vector<std::uint8_t> out;
    out.reserve(estSize);

    TreeMeshBlobHeader hdr{};
    hdr.magic = kMagic;
    hdr.version = kVersion;
    hdr.flags = isTruePbr ? 1u : 0u;
    hdr.submeshCount = static_cast<std::uint32_t>(submeshes.size());
    hdr.sphereCenterX = framingSphere.center.x;
    hdr.sphereCenterY = framingSphere.center.y;
    hdr.sphereCenterZ = framingSphere.center.z;
    hdr.sphereRadius = framingSphere.radius;
    AppendPod(out, hdr);

    for (const auto& sm : submeshes)
    {
        SerializedSubmeshHeader sh{};
        sh.diffuseLen = static_cast<std::uint32_t>(sm.diffusePath.size());
        sh.rmaosLen = static_cast<std::uint32_t>(sm.rmaosPath.size());
        sh.vertexCount = static_cast<std::uint32_t>(sm.vertices.size());
        sh.indexCount = static_cast<std::uint32_t>(sm.indices.size());
        sh.colorScale[0] = sm.colorScale[0];
        sh.colorScale[1] = sm.colorScale[1];
        sh.colorScale[2] = sm.colorScale[2];
        sh.alphaTestThreshold = sm.alphaTestThreshold;
        sh.roughnessScale = sm.roughnessScale;
        sh.roughnessOffset = sm.roughnessOffset;
        sh.materialFlags = sm.materialFlags;
        AppendPod(out, sh);

        out.insert(out.end(), sm.diffusePath.begin(), sm.diffusePath.end());
        out.insert(out.end(), sm.rmaosPath.begin(), sm.rmaosPath.end());

        if (!sm.vertices.empty())
        {
            const auto* vRaw = reinterpret_cast<const std::uint8_t*>(sm.vertices.data());
            out.insert(out.end(), vRaw, vRaw + sm.vertices.size() * sizeof(NifVertex));
        }
        if (!sm.indices.empty())
        {
            const auto* iRaw = reinterpret_cast<const std::uint8_t*>(sm.indices.data());
            out.insert(out.end(), iRaw, iRaw + sm.indices.size() * sizeof(std::uint32_t));
        }
    }

    return out;
}

std::optional<TreeMeshAssetBlob> TreeMeshAssetBlob::Deserialize(std::span<const std::uint8_t> bytes)
{
    std::size_t off = 0u;
    TreeMeshBlobHeader hdr{};
    if (!ReadPod(bytes, off, hdr) || hdr.magic != kMagic || hdr.version != kVersion || hdr.submeshCount > 64u)
    {
        return std::nullopt;
    }

    TreeMeshAssetBlob blob{};
    blob.isTruePbr = (hdr.flags & 1u) != 0u;
    blob.framingSphere.center = { hdr.sphereCenterX, hdr.sphereCenterY, hdr.sphereCenterZ };
    blob.framingSphere.radius = hdr.sphereRadius;
    blob.submeshes.reserve(hdr.submeshCount);

    for (std::uint32_t s = 0u; s < hdr.submeshCount; ++s)
    {
        SerializedSubmeshHeader sh{};
        if (!ReadPod(bytes, off, sh))
        {
            return std::nullopt;
        }
        if (sh.diffuseLen > 4096u || sh.rmaosLen > 4096u ||
            sh.vertexCount > 500000u || sh.indexCount > 1500000u)
        {
            return std::nullopt;
        }

        const std::size_t vBytes = static_cast<std::size_t>(sh.vertexCount) * sizeof(NifVertex);
        const std::size_t iBytes = static_cast<std::size_t>(sh.indexCount) * sizeof(std::uint32_t);
        if (off + sh.diffuseLen + sh.rmaosLen + vBytes + iBytes > bytes.size())
        {
            return std::nullopt;
        }

        SimplifiedTreeSubmeshAsset sm{};
        sm.diffusePath.assign(reinterpret_cast<const char*>(bytes.data() + off), sh.diffuseLen);
        off += sh.diffuseLen;
        sm.rmaosPath.assign(reinterpret_cast<const char*>(bytes.data() + off), sh.rmaosLen);
        off += sh.rmaosLen;

        sm.colorScale = { sh.colorScale[0], sh.colorScale[1], sh.colorScale[2] };
        sm.alphaTestThreshold = sh.alphaTestThreshold;
        sm.roughnessScale = sh.roughnessScale;
        sm.roughnessOffset = sh.roughnessOffset;
        sm.materialFlags = sh.materialFlags;

        sm.vertices.resize(sh.vertexCount);
        if (vBytes > 0u)
        {
            std::memcpy(sm.vertices.data(), bytes.data() + off, vBytes);
            off += vBytes;
        }
        sm.indices.resize(sh.indexCount);
        if (iBytes > 0u)
        {
            std::memcpy(sm.indices.data(), bytes.data() + off, iBytes);
            off += iBytes;
        }

        // Validate indices stay strictly within bounds.
        for (const std::uint32_t idx : sm.indices)
        {
            if (idx >= sh.vertexCount)
            {
                return std::nullopt;
            }
        }

        blob.submeshes.push_back(std::move(sm));
    }

    return blob;
}

} // namespace streamlod
