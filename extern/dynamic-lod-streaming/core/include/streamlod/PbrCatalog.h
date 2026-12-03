#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace streamlod
{
class VirtualFileSystem;

// Material override rule loaded from `PBRNifPatcher\**\*.json` or `PBRJSONs\**\*.json`.
struct TruePbrRule
{
    std::string matchDiffuse; // Normalized token (stripped data\/textures\/pbr\ and .dds)
    std::array<float, 3> colorScale{ 1.0f, 1.0f, 1.0f };
    float roughnessScale = 1.0f;
    float roughnessOffset = 0.0f;
    float specularLevel = 0.04f;
    std::string diffusePath; // Optional normalized `textures\...dds`
    std::string normalPath;  // Optional normalized `textures\...dds`
    std::string rmaosPath;   // Optional normalized `textures\...dds`
};

// Zero-dependency catalog indexing Community Shaders / PGPatcher (`PBRJSONs\`) and
// PBRNifPatcher (`PBRNifPatcher\`) JSON material configs across the Skyrim VFS.
class TruePbrCatalog
{
public:
    // Loads all `.json` rules under `PBRNifPatcher\` and `PBRJSONs\` from `vfs`.
    [[nodiscard]] static TruePbrCatalog LoadFromVfs(const VirtualFileSystem& vfs);

    // Parses a single JSON document (supports array, `{default, entries}`, or single rule object,
    // plus `//` / `/* */` comments and trailing commas) and appends rules to this catalog.
    void ParseJsonDocument(std::string_view jsonText);

    // Parses a single JSON document with optional VFS JSON path context and VFS lookup so
    // PGLite / PBRNifPatcher rules can resolve existing `textures\pbr\...` diffuse/normal/rmaos paths.
    void ParseJsonDocument(
        std::string_view jsonText,
        std::string_view vfsJsonPath,
        const VirtualFileSystem* vfs);

    // Matches a normalized or raw diffuse texture path against loaded PBR rules using PenguLOD's
    // precedence: exact suffix (rank 2) > path-boundary prefix (rank 1), longer token wins,
    // later rule in load order wins ties.
    [[nodiscard]] const TruePbrRule* Match(std::string_view diffusePath) const noexcept;

    [[nodiscard]] std::size_t RuleCount() const noexcept { return rules_.size(); }
    [[nodiscard]] std::size_t FilesParsed() const noexcept { return filesParsed_; }

private:
    std::vector<TruePbrRule> rules_;
    std::size_t filesParsed_ = 0u;
};

} // namespace streamlod
