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
class RuleCatalog;

// Four-character TES4 record / subrecord tag (little-endian packed, e.g. MakeFourCC("WRLD")).
using FourCC = std::uint32_t;

[[nodiscard]] constexpr FourCC MakeFourCC(const char (&tag)[5]) noexcept
{
    return static_cast<std::uint32_t>(static_cast<std::uint8_t>(tag[0])) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(tag[1])) << 8u) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(tag[2])) << 16u) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(tag[3])) << 24u);
}

// Record types
inline constexpr FourCC kTagTES4 = MakeFourCC("TES4");
inline constexpr FourCC kTagGRUP = MakeFourCC("GRUP");
inline constexpr FourCC kTagWRLD = MakeFourCC("WRLD");
inline constexpr FourCC kTagCELL = MakeFourCC("CELL");
inline constexpr FourCC kTagREFR = MakeFourCC("REFR");
inline constexpr FourCC kTagTREE = MakeFourCC("TREE");
inline constexpr FourCC kTagSTAT = MakeFourCC("STAT");
inline constexpr FourCC kTagMSTT = MakeFourCC("MSTT");
inline constexpr FourCC kTagACTI = MakeFourCC("ACTI");
inline constexpr FourCC kTagDOOR = MakeFourCC("DOOR");
inline constexpr FourCC kTagLIGH = MakeFourCC("LIGH");
inline constexpr FourCC kTagLAND = MakeFourCC("LAND");
inline constexpr FourCC kTagLTEX = MakeFourCC("LTEX");
inline constexpr FourCC kTagTXST = MakeFourCC("TXST");
inline constexpr FourCC kTagMATO = MakeFourCC("MATO");
inline constexpr FourCC kTagGRAS = MakeFourCC("GRAS");

// Subrecord types
inline constexpr FourCC kTagMAST = MakeFourCC("MAST");
inline constexpr FourCC kTagEDID = MakeFourCC("EDID");
inline constexpr FourCC kTagMODL = MakeFourCC("MODL");
inline constexpr FourCC kTagMODS = MakeFourCC("MODS");
inline constexpr FourCC kTagOBND = MakeFourCC("OBND");
inline constexpr FourCC kTagNAME = MakeFourCC("NAME");
inline constexpr FourCC kTagDATA = MakeFourCC("DATA");
inline constexpr FourCC kTagDNAM = MakeFourCC("DNAM");
inline constexpr FourCC kTagFNAM = MakeFourCC("FNAM");
inline constexpr FourCC kTagGNAM = MakeFourCC("GNAM");
inline constexpr FourCC kTagHNAM = MakeFourCC("HNAM");
inline constexpr FourCC kTagSNAM = MakeFourCC("SNAM");
inline constexpr FourCC kTagTNAM = MakeFourCC("TNAM");
inline constexpr FourCC kTagMNAM = MakeFourCC("MNAM");
inline constexpr FourCC kTagWNAM = MakeFourCC("WNAM");
inline constexpr FourCC kTagPNAM = MakeFourCC("PNAM");
inline constexpr FourCC kTagONAM = MakeFourCC("ONAM");
inline constexpr FourCC kTagXSCL = MakeFourCC("XSCL");
inline constexpr FourCC kTagXESP = MakeFourCC("XESP");
inline constexpr FourCC kTagXCLC = MakeFourCC("XCLC");
inline constexpr FourCC kTagXCLW = MakeFourCC("XCLW");
inline constexpr FourCC kTagVHGT = MakeFourCC("VHGT");
inline constexpr FourCC kTagVNML = MakeFourCC("VNML");
inline constexpr FourCC kTagVCLR = MakeFourCC("VCLR");
inline constexpr FourCC kTagBTXT = MakeFourCC("BTXT");
inline constexpr FourCC kTagATXT = MakeFourCC("ATXT");
inline constexpr FourCC kTagVTXT = MakeFourCC("VTXT");
inline constexpr FourCC kTagTX00 = MakeFourCC("TX00");
inline constexpr FourCC kTagTX01 = MakeFourCC("TX01");
inline constexpr FourCC kTagTX02 = MakeFourCC("TX02");
inline constexpr FourCC kTagTX03 = MakeFourCC("TX03");
inline constexpr FourCC kTagTX04 = MakeFourCC("TX04");
inline constexpr FourCC kTagTX05 = MakeFourCC("TX05");
inline constexpr FourCC kTagTX06 = MakeFourCC("TX06");
inline constexpr FourCC kTagTX07 = MakeFourCC("TX07");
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
    bool scanStatics = true;          // M3: STAT / MSTT / ACTI + MODS / MNAM / DNAM / OBND
    bool scanDoors = true;            // M5A: Large exterior DOOR forms (gates, portcullises)
    bool scanLights = true;           // M5A: Exterior LIGH forms & placements (distant light glow sprites)
    bool scanVfx = true;              // M5B: Exterior distant VFX (waterfalls, rapids, fire, smoke plumes)
    bool scanLandscape = true;        // M2: TXST / LTEX / WRLD DNAM / CELL XCLW / LAND
    bool scanGrass = true;            // M7: GRAS forms & LTEX::GNAM links
    float staticMinSpan = 128.0f;     // Minimum bounding span for non-HasDistantLOD static models
    float doorMinSpan = 140.0f;       // Minimum bounding span for exterior DOOR models
    float lightMinRadius = 160.0f;    // Minimum LIGH radius for distant light glow sprites
    const RuleCatalog* rules = nullptr; // Optional M5 RuleCatalog overrides for forceInclude / exclude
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
    std::uint64_t textureSetsFound = 0u;
    std::uint64_t landTexturesFound = 0u;
    std::uint64_t landCellsResolved = 0u;
    std::uint64_t staticModelsFound = 0u;
    std::uint64_t staticPlacementsResolved = 0u;
    std::uint64_t doorModelsFound = 0u;
    std::uint64_t vfxModelsFound = 0u;
    std::uint64_t vfxPlacementsResolved = 0u;
    std::uint64_t lightFormsFound = 0u;
    std::uint64_t lightPlacementsResolved = 0u;
    std::uint64_t grassFormsFound = 0u;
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
// Pass 1 (parallel): TES4 MAST, TREE, STAT/MSTT/ACTI, TXST, LTEX, MATO, and WRLD headers (EDID/DNAM/WNAM/PNAM).
// Pass 2 (parallel): Exterior WRLD CELL (XCLC/XCLW), LAND (VHGT/VNML/VCLR/BTXT/ATXT/VTXT),
//                    and REFR placements + Deleted tombstones for both trees and qualifying statics.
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

    // Scans active plugins in load order and populates a finalized WorldIndex (v2).
    [[nodiscard]] PluginScanResult ScanLoadOrder(
        const std::filesystem::path& dataDir,
        std::span<const PluginSlot> loadOrder,
        const PluginScanOptions& options = {}) const;
};

} // namespace streamlod
