#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "streamlod/Types.h"
#include "streamlod/WorldIndex.h"

namespace streamlod
{
// Four-character TES4 record / subrecord tag (little-endian packed, e.g. MakeFourCC("WRLD")).
using FourCC = std::uint32_t;

[[nodiscard]] constexpr FourCC MakeFourCC(const char (&tag)[5]) noexcept
{
    return static_cast<std::uint32_t>(static_cast<std::uint8_t>(tag[0])) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(tag[1])) << 8u) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(tag[2])) << 16u) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(tag[3])) << 24u);
}

inline constexpr FourCC kTagTES4 = MakeFourCC("TES4");
inline constexpr FourCC kTagGRUP = MakeFourCC("GRUP");
inline constexpr FourCC kTagWRLD = MakeFourCC("WRLD");
inline constexpr FourCC kTagCELL = MakeFourCC("CELL");
inline constexpr FourCC kTagREFR = MakeFourCC("REFR");
inline constexpr FourCC kTagTREE = MakeFourCC("TREE");
inline constexpr FourCC kTagSTAT = MakeFourCC("STAT");
inline constexpr FourCC kTagLAND = MakeFourCC("LAND");
inline constexpr FourCC kTagLTEX = MakeFourCC("LTEX");

inline constexpr FourCC kTagMAST = MakeFourCC("MAST");
inline constexpr FourCC kTagEDID = MakeFourCC("EDID");
inline constexpr FourCC kTagMODL = MakeFourCC("MODL");
inline constexpr FourCC kTagOBND = MakeFourCC("OBND");
inline constexpr FourCC kTagNAME = MakeFourCC("NAME");
inline constexpr FourCC kTagDATA = MakeFourCC("DATA");
inline constexpr FourCC kTagXSCL = MakeFourCC("XSCL");
inline constexpr FourCC kTagXESP = MakeFourCC("XESP");
inline constexpr FourCC kTagXXXX = MakeFourCC("XXXX");

// Active load order slot descriptor for a plugin (normal 8-bit prefix or ESL 0xFExxx prefix).
struct PluginSlot
{
    std::string name; // Lowercase filename (e.g. "skyrim.esm")
    std::filesystem::path fullPath;
    std::uint16_t slotIndex = 0u; // 0..253 for standard plugins, 0..4095 for ESL light plugins
    bool isLight = false;         // TES4 header flag 0x00000200 or .esl extension
};

// Resolves a raw plugin-local FormID using the plugin's MAST list and active load order.
// Handles both standard (0x00..0xFD) and light ESL (0xFExxx###) FormID remapping cleanly.
[[nodiscard]] FormId ResolvePluginFormId(
    std::uint32_t rawFormId,
    const PluginSlot& selfSlot,
    std::span<const PluginSlot* const> masterSlots) noexcept;

struct PluginScanOptions
{
    bool scanTrees = true;
    bool scanStatics = false;   // Enabled in M3
    bool scanLandscape = false; // Enabled in M2
    std::uint32_t workerThreads = 0u; // 0 = auto hardware_concurrency
};

struct PluginScanStats
{
    std::uint32_t pluginsScanned = 0u;
    std::uint32_t pluginsMissing = 0u;
    std::uint32_t worldspacesFound = 0u;
    std::uint64_t treeModelsFound = 0u;
    std::uint64_t placementsResolved = 0u;
    std::uint64_t deletedOverridesApplied = 0u;
    double elapsedMilliseconds = 0.0;
};

struct PluginScanResult
{
    bool ok = false;
    std::string error;
    WorldIndex index;
    PluginScanStats stats;
};

// Parallel raw TES4 (.esm/.esp/.esl) scanner.
// Scans active load orders in 2 parallel passes (Pass 1: TES4/TREE/WRLD, Pass 2: exterior REFR +
// Deleted tombstones) and resolves winning overrides into a spatially bucketed WorldIndex.
class PluginScanner
{
public:
    // Parses Skyrim SE/AE `plugins.txt` (lines prefixed with '*' are active; '#' comments ignored).
    [[nodiscard]] static std::vector<std::string> ParsePluginsTxt(std::string_view contents);

    // Parses MO2 / Skyrim `loadorder.txt` (every non-empty, non-comment line in order).
    [[nodiscard]] static std::vector<std::string> ParseLoadOrderTxt(std::string_view contents);

    // Builds an authoritative PluginSlot list from `dataDir` and an ordered list of plugin names:
    // prepends implicit Skyrim base masters if absent, peeks TES4 headers to detect ESL flags,
    // and assigns standard (0x00..0xFD) and light (0xFE000..0xFEFFF) runtime slots.
    [[nodiscard]] static std::vector<PluginSlot> BuildLoadOrder(
        const std::filesystem::path& dataDir,
        std::span<const std::string> orderedPluginNames,
        bool prependImplicitBaseMasters = true);

    // Computes fast file-size + mtime stamps for every slot in `loadOrder`.
    [[nodiscard]] static std::vector<LoadOrderPluginStamp> CollectPluginStamps(
        std::span<const PluginSlot> loadOrder);

    // Scans active plugins in load order and populates a finalized WorldIndex.
    [[nodiscard]] PluginScanResult ScanLoadOrder(
        const std::filesystem::path& dataDir,
        std::span<const PluginSlot> loadOrder,
        const PluginScanOptions& options = {}) const;
};

} // namespace streamlod
