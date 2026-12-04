#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "streamlod/DiskCache.h"
#include "streamlod/PluginScanner.h"
#include "streamlod/Types.h"

namespace streamlod
{
class VirtualFileSystem;

// Skyrim seasonal state (po3_SeasonsOfSkyrim & NGIO seasonal grass cache suffixes).
enum class Season : std::uint8_t
{
    Default = 0,
    Spring = 1,
    Summer = 2,
    Autumn = 3,
    Winter = 4,
};

// Maps Skyrim Calendar month index [0..11] (Morning Star .. Evening Star) to Season.
// 11,0,1 = Winter; 2,3,4 = Spring; 5,6,7 = Summer; 8,9,10 = Autumn.
[[nodiscard]] constexpr Season SeasonFromSkyrimMonth(std::uint32_t monthIndex0to11) noexcept
{
    switch (monthIndex0to11)
    {
        case 11u:
        case 0u:
        case 1u:
            return Season::Winter;
        case 2u:
        case 3u:
        case 4u:
            return Season::Spring;
        case 5u:
        case 6u:
        case 7u:
            return Season::Summer;
        case 8u:
        case 9u:
        case 10u:
            return Season::Autumn;
        default:
            return Season::Default;
    }
}

// Returns the NGIO seasonal `.cgid` filename suffix ("" / ".SPR" / ".SUM" / ".AUT" / ".WIN").
[[nodiscard]] constexpr std::string_view SeasonFileSuffix(Season season) noexcept
{
    switch (season)
    {
        case Season::Spring:
            return ".SPR";
        case Season::Summer:
            return ".SUM";
        case Season::Autumn:
            return ".AUT";
        case Season::Winter:
            return ".WIN";
        case Season::Default:
        default:
            return "";
    }
}

[[nodiscard]] constexpr std::string_view SeasonDisplayName(Season season) noexcept
{
    switch (season)
    {
        case Season::Spring:
            return "Spring";
        case Season::Summer:
            return "Summer";
        case Season::Autumn:
            return "Autumn";
        case Season::Winter:
            return "Winter";
        case Season::Default:
        default:
            return "Default";
    }
}

// Resolved target of a seasonal form swap (for TREE, STAT, MSTT, ACTI, or LTEX forms).
struct SeasonSwapTarget
{
    bool remove = false;
    FormId targetFormId = kInvalidFormId;
    std::string targetEditorId;
};

// Zero-dependency parser for `po3_SeasonsOfSkyrim` (`*_SEASONS.ini` / `po3_SeasonsOfSkyrim.ini`).
// Supports `[Winter]`/`[Spring]`/`[Summer]`/`[Autumn]`, `[Season|Worldspace]`, `[Forms]`,
// `0xFORMID~Plugin.esm|0xTARGET~Target.esm`, `EditorID|TargetEditorID`, and `...|NONE` rules
// across TREE, STAT, MSTT, ACTI, and LTEX terrain textures.
class SeasonSwapCatalog
{
public:
    // Enumerates and parses `*_SEASONS.ini` and `po3_SeasonsOfSkyrim.ini` files from `vfs`.
    [[nodiscard]] static SeasonSwapCatalog LoadFromVfs(
        const VirtualFileSystem& vfs,
        std::span<const PluginSlot> loadOrder = {});

    // Parses a single seasonal swap INI document and appends its rules.
    void ParseIni(
        std::string_view text,
        std::span<const PluginSlot> loadOrder = {});

    // Resolves the winning seasonal swap (if any) for a form identified by FormId and/or EditorID
    // inside `worldspaceEdid` during `season`.
    [[nodiscard]] std::optional<SeasonSwapTarget> ResolveFormSwap(
        Season season,
        FormId origForm,
        std::string_view origEdid,
        std::string_view worldspaceEdid = {}) const;

    [[nodiscard]] std::size_t RuleCount() const noexcept { return rules_.size(); }
    [[nodiscard]] std::size_t FilesParsed() const noexcept { return filesParsed_; }

    // Deterministic 128-bit fingerprint over all parsed swap rules (for DDC invalidation).
    [[nodiscard]] ContentHash ComputeFingerprint() const;

private:
    struct Rule
    {
        Season season = Season::Default;
        bool wildcardSeason = false; // True for season-agnostic `[Forms]` rules
        FormId sourceFormId = kInvalidFormId;
        std::string sourceEdidLower;
        SeasonSwapTarget target{};
        std::vector<std::string> includeWorldspacesLower;
        std::vector<std::string> excludeWorldspacesLower;
        std::uint32_t order = 0u;
    };

    std::vector<Rule> rules_;
    std::unordered_map<FormId, std::vector<std::size_t>> rulesByFormId_;
    std::unordered_map<std::string, std::vector<std::size_t>> rulesByEdidLower_;
    std::size_t filesParsed_ = 0u;
};

} // namespace streamlod
