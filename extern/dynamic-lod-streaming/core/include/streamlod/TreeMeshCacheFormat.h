#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "streamlod/NifLoader.h"
#include "streamlod/Types.h"

namespace streamlod
{
namespace TreeMeshMaterialFlags
{
constexpr std::uint32_t None = 0u;
constexpr std::uint32_t AlphaTest = 1u << 0;
constexpr std::uint32_t VertexColors = 1u << 1;
constexpr std::uint32_t DoubleSided = 1u << 2;
constexpr std::uint32_t TruePbr = 1u << 3;
constexpr std::uint32_t Foliage = 1u << 4;
} // namespace TreeMeshMaterialFlags

struct SimplifiedTreeSubmeshAsset
{
    std::string diffusePath;
    std::string rmaosPath;
    std::array<float, 3> colorScale{ 1.0f, 1.0f, 1.0f };
    float alphaTestThreshold = 0.5f;
    float roughnessScale = 1.0f;
    float roughnessOffset = 0.0f;
    std::uint32_t materialFlags = TreeMeshMaterialFlags::None;

    std::vector<NifVertex> vertices;
    std::vector<std::uint32_t> indices;
};

// Binary DDC format (`StreamLOD/DDC/trees3d/<hh>/<hash>.m3d`) storing a simplified
// near-ring 3D tree mesh (Milestone 1b) so QEM simplification only runs once per NIF.
struct TreeMeshAssetBlob
{
    static constexpr std::uint32_t kMagic = 0x4D334C53u; // "SL3M"
    static constexpr std::uint32_t kVersion = 1u;

    BoundingSphere framingSphere{};
    bool isTruePbr = false;
    std::vector<SimplifiedTreeSubmeshAsset> submeshes;

    [[nodiscard]] std::vector<std::uint8_t> Serialize() const;
    [[nodiscard]] static std::optional<TreeMeshAssetBlob> Deserialize(std::span<const std::uint8_t> bytes);
};

} // namespace streamlod
