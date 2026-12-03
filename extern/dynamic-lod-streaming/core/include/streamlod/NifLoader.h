#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "streamlod/PbrCatalog.h"
#include "streamlod/Types.h"

namespace streamlod
{
class VirtualFileSystem;

// Resolved TruePBR / PBRNifPatcher material override metadata (Handoff Lesson #2).
struct PbrMaterialInfo
{
    bool isTruePbr = false;
    std::string rmaosPath;        // Resolved from PBR JSON or NIF slot6/slot2 fallback
    std::string normalOverridePath;
    std::string subsurfacePath;
    std::array<float, 3> colorScale{ 1.0f, 1.0f, 1.0f };
    float roughnessScale = 1.0f;
    float roughnessOffset = 0.0f;
    float specularLevel = 0.04f;
    float alphaCutoff = 0.5f;
    bool twoSided = false;
    bool isFoliage = false;
};

// Material extracted from a NIF shape's BSLightingShaderProperty / BSEffectShaderProperty.
struct NifMaterial
{
    // Skyrim BSShaderTextureSet slots (0=Diffuse, 1=Normal, 2=Glow/RMAOS, 6=Backlight/RMAOS, etc.)
    std::array<std::string, 9> textureSlots{};
    float uvOffset[2]{ 0.0f, 0.0f };
    float uvScale[2]{ 1.0f, 1.0f };
    std::array<float, 3> emissiveColor{ 0.0f, 0.0f, 0.0f };
    float emissiveMultiple = 0.0f;
    float alpha = 1.0f;
    float alphaTestThreshold = 0.5f;
    std::uint32_t shaderType = 0u;
    bool alphaTestEnabled = false;
    bool alphaBlendEnabled = false;
    bool doubleSided = false;
    bool vertexColorsEnabled = false;
    bool isTreeAnim = false;
    bool isModelSpaceNormals = false;
    bool hasGlowMap = false;
    bool externalEmittance = false;
    bool ownEmit = false;
    bool isDecal = false;
    PbrMaterialInfo pbr{};
};

struct NifVertex
{
    Vec3 position{};
    Vec3 normal{};
    Vec2 uv{};
    Vec4 color{ 1.0f, 1.0f, 1.0f, 1.0f };
};

struct NifSubmesh
{
    std::string name;
    std::vector<NifVertex> vertices;
    std::vector<std::uint32_t> indices;
    NifMaterial material;
    Aabb bounds{};
};

struct NifModel
{
    std::string sourcePath;
    std::uint32_t bsVersion = 0u;
    std::vector<NifSubmesh> submeshes;
    Aabb bounds{};
};

// Resolves RMAOS texture path from a NIF texture set using PenguLOD's proven slot6/slot2 rule:
// checks explicit PBR JSON override first, then slot 6, then slot 2 if ending in `_rmaos.dds`.
[[nodiscard]] std::string ResolveRmaosTexturePath(
    const NifMaterial& material,
    std::string_view explicitPbrRmaos = {});

// Complete Skyrim SE (BS v100) and Skyrim LE (BS v83) NIF geometry + material loader.
// Extracts scene-graph-transformed BSTriShape / BSDynamicTriShape / NiTriShape / NiTriStrips
// submeshes, BSLightingShaderProperty + NiAlphaProperty settings, and optional TruePbrCatalog overrides.
class NifLoader
{
public:
    [[nodiscard]] std::optional<NifModel> LoadFromMemory(
        std::span<const std::uint8_t> bytes,
        std::string_view sourcePath = {},
        const TruePbrCatalog* pbrCatalog = nullptr) const;

    [[nodiscard]] std::optional<NifModel> LoadFromVfs(
        const VirtualFileSystem& vfs,
        std::string_view vfsPath,
        const TruePbrCatalog* pbrCatalog = nullptr) const;
};

} // namespace streamlod
