#include "streamlod/StaticObjectTypes.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <string_view>

#include "streamlod/BsaArchive.h"
#include "streamlod/NifLoader.h"
#include "streamlod/PbrCatalog.h"
#include "streamlod/RuleCatalog.h"
#include "streamlod/WorldIndex.h"

namespace streamlod
{
namespace
{
[[nodiscard]] bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i])))
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool EndsWithIgnoreCaseAscii(std::string_view s, std::string_view suffix) noexcept
{
    if (s.size() < suffix.size())
    {
        return false;
    }
    return EqualsIgnoreCaseAscii(s.substr(s.size() - suffix.size()), suffix);
}

[[nodiscard]] bool ContainsLower(std::string_view haystackLower, std::string_view needleLower) noexcept
{
    return haystackLower.find(needleLower) != std::string_view::npos;
}

[[nodiscard]] bool IsPbrTexturePath(std::string_view path)
{
    return NormalizeVfsPath(path).starts_with("textures\\pbr\\");
}

[[nodiscard]] std::string ToLowerNormalizedPath(std::string_view path)
{
    std::string out(path.size(), '\0');
    for (std::size_t i = 0; i < path.size(); ++i)
    {
        char c = path[i];
        if (c == '/')
        {
            c = '\\';
        }
        else if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c - 'A' + 'a');
        }
        out[i] = c;
    }
    return out;
}

[[nodiscard]] std::string_view FilenameOfLower(std::string_view lowerPath) noexcept
{
    const std::size_t sep = lowerPath.find_last_of('\\');
    return (sep == std::string_view::npos) ? lowerPath : lowerPath.substr(sep + 1u);
}

[[nodiscard]] bool IsExcludedPathSegmentOrPrefix(std::string_view lowerPath, bool hasExplicitLod) noexcept
{
    if (lowerPath.empty() || !EndsWithIgnoreCaseAscii(lowerPath, ".nif"))
    {
        return true;
    }

    const std::string_view file = FilenameOfLower(lowerPath);

    // Always exclude invisible engine markers, triggers, collision primitives, occluders,
    // FX planes, decals, generated LOD blocks, actors, weapons, armor, UI, sky, and audio.
    static constexpr std::string_view kAlwaysExcludedSubstrings[] = {
        "\\markers\\",
        "markers\\",
        "markerx",
        "xmarker",
        "cocmarker",
        "mapmarker",
        "doormarker",
        "furnmarker",
        "idlemarker",
        "headingmarker",
        "travelmarker",
        "collision",
        "colbox",
        "trigger",
        "occluder",
        "portal",
        "roombound",
        "multibound",
        "boundbox",
        "acoustic",
        "shadowplane",
        "lightbeam",
        "godray",
        "cobweb",
        "spiderweb",
        "decal",
        "blood",
        "\\effects\\",
        "meshes\\effects\\",
        "\\fx\\",
        "meshes\\fx\\",
        "\\magic\\",
        "meshes\\magic\\",
        "\\sky\\",
        "meshes\\sky\\",
        "\\water\\",
        "meshes\\water\\",
        "meshes\\interface\\",
        "meshes\\loadscreenart\\",
        "loadscreen",
        "meshes\\actors\\",
        "meshes\\weapons\\",
        "meshes\\armor\\",
        "meshes\\clothes\\",
        "meshes\\ambient\\",
        "meshes\\terrain\\",
        "lodwindowglow",
        "windowglow",
        "glowwindow",
        "vvardenfellplume",
        "scatteredembers",
        "waterfall",
        "dyndolod",
        "ssepengulod",
        "pengulod",
        "_lod_",
        "_lod0",
        "_lod1",
        "_lod2",
        "_lod3",
        "dummy",
        "invisible",
        "placeholder",
        "editor",
        "debug"
    };

    for (const std::string_view pat : kAlwaysExcludedSubstrings)
    {
        if (ContainsLower(lowerPath, pat))
        {
            return true;
        }
    }

    // Engine marker filenames (e.g. markercocheading.nif, markerroad01.nif)
    if (file.starts_with("marker"))
    {
        return true;
    }

    // FX filenames (e.g. fxmistlow01.nif, fxfog01.nif, fxsmoke..., dlc1fx..., dlc2fx..., *fxwater*, *fxfire*)
    if (file.starts_with("fx") || file.starts_with("dlc1fx") || file.starts_with("dlc2fx"))
    {
        return true;
    }
    static constexpr std::string_view kExcludedFxFileSubstrings[] = {
        "fxfire",
        "fxflame",
        "fxsmoke",
        "fxmist",
        "fxfog",
        "fxsteam",
        "fxwater",
        "fxember",
        "fxlight",
        "fxglow"
    };
    for (const std::string_view pat : kExcludedFxFileSubstrings)
    {
        if (ContainsLower(file, pat))
        {
            return true;
        }
    }

    // Small interior/prop directories excluded unless the plugin explicitly flagged HasDistantLOD / MNAM.
    // Note: Bethesda places many large exterior structures under `meshes\clutter\` (Giant camps,
    // campfires, stockades, statues, shrines, Sky Haven Temple exterior towers, carts, tents,
    // Hagraven ritual sticks, mammoth bones), so we only exclude small/indoor clutter subcategories
    // here and enforce exterior span thresholds on the remaining `clutter\` paths below.
    if (!hasExplicitLod)
    {
        static constexpr std::string_view kSoftExcludedSubstrings[] = {
            "\\clutter\\containers\\",
            "\\clutter\\food\\",
            "\\clutter\\ingredients\\",
            "\\clutter\\potions\\",
            "\\clutter\\books\\",
            "\\clutter\\dishes\\",
            "\\clutter\\silver\\",
            "\\clutter\\gold\\",
            "\\clutter\\soulgem\\",
            "\\clutter\\jewelry\\",
            "\\clutter\\candles\\",
            "\\clutter\\upperclass\\",
            "\\clutter\\lowerclass\\",
            "\\clutter\\middleclass\\",
            "\\clutter\\rugs\\",
            "\\clutter\\carpets\\",
            "\\clutter\\curtains\\",
            "\\clutter\\paintings\\",
            "\\clutter\\dining\\",
            "\\clutter\\tavern\\",
            "\\clutter\\alchemy\\",
            "\\clutter\\enchanting\\",
            "\\clutter\\blacksmith\\",
            "\\clutter\\prison\\",
            "\\clutter\\skeevernest\\",
            "\\clutter\\eyeofmagnus\\",
            "\\clutter\\blackpool\\",
            "\\clutter\\nightingale\\",
            "\\clutter\\pelts\\",
            "\\clutter\\deadanimals\\",
            "\\clutter\\dbhood\\",
            "\\clutter\\weapons\\",
            "meshes\\furniture\\",
            "\\furniture\\",
            "meshes\\plants\\",
            "\\plants\\",
            "meshes\\flora\\",
            "\\flora\\",
            "meshes\\critters\\",
            "\\critters\\",
            "\\grass\\",
            "meshes\\grass\\",
            "\\traps\\",
            "meshes\\traps\\",
            "dust",
            "mist",
            "fogplane",
            "steam",
            "smoke"
        };

        for (const std::string_view pat : kSoftExcludedSubstrings)
        {
            if (ContainsLower(lowerPath, pat))
            {
                return true;
            }
        }
    }

    return false;
}
} // namespace

std::uint32_t ApplyTextureSetOverrides(
    NifModel& model,
    const StaticModelExtra& extra,
    const std::unordered_map<FormId, IndexedTextureSet>& txstMap,
    const TruePbrCatalog* pbrCatalog)
{
    if (model.submeshes.empty() || extra.alternateTextures.empty() || txstMap.empty())
    {
        return 0u;
    }

    std::uint32_t modifiedCount = 0u;
    std::vector<bool> submeshTouched(model.submeshes.size(), false);

    for (const AlternateTextureSlot& alt : extra.alternateTextures)
    {
        if (alt.textureSetFormId == kInvalidFormId)
        {
            continue;
        }
        const auto txIt = txstMap.find(alt.textureSetFormId);
        if (txIt == txstMap.end())
        {
            continue;
        }
        const IndexedTextureSet& txst = txIt->second;

        // Match target submesh: prefer exact case-insensitive shapeName match,
        // disambiguating duplicate names with shapeIndex, or fall back to shapeIndex.
        std::size_t targetIdx = model.submeshes.size();

        if (!alt.shapeName.empty())
        {
            std::vector<std::size_t> nameMatches;
            for (std::size_t i = 0; i < model.submeshes.size(); ++i)
            {
                if (EqualsIgnoreCaseAscii(model.submeshes[i].name, alt.shapeName))
                {
                    nameMatches.push_back(i);
                }
            }

            if (nameMatches.size() == 1u)
            {
                targetIdx = nameMatches[0];
            }
            else if (nameMatches.size() > 1u)
            {
                for (const std::size_t idx : nameMatches)
                {
                    if (idx == alt.shapeIndex)
                    {
                        targetIdx = idx;
                        break;
                    }
                }
                if (targetIdx == model.submeshes.size())
                {
                    // Pick first unmatched candidate, or first match if all already touched.
                    targetIdx = nameMatches[0];
                    for (const std::size_t idx : nameMatches)
                    {
                        if (!submeshTouched[idx])
                        {
                            targetIdx = idx;
                            break;
                        }
                    }
                }
            }
            else if (alt.shapeIndex < model.submeshes.size() &&
                     model.submeshes[alt.shapeIndex].name.empty())
            {
                targetIdx = alt.shapeIndex;
            }
        }
        else if (alt.shapeIndex < model.submeshes.size())
        {
            targetIdx = alt.shapeIndex;
        }

        if (targetIdx >= model.submeshes.size())
        {
            continue;
        }

        NifMaterial& mat = model.submeshes[targetIdx].material;
        bool changed = false;

        if (!txst.diffusePath.empty())
        {
            mat.textureSlots[0] = txst.diffusePath;
            changed = true;
        }
        if (!txst.normalPath.empty())
        {
            mat.textureSlots[1] = txst.normalPath;
            changed = true;
        }
        if (!txst.rmaosOrSpecPath.empty())
        {
            mat.textureSlots[2] = txst.rmaosOrSpecPath;
            if (EndsWithIgnoreCaseAscii(txst.rmaosOrSpecPath, "_rmaos.dds"))
            {
                mat.textureSlots[6] = txst.rmaosOrSpecPath;
                mat.pbr.isTruePbr = true;
                mat.pbr.rmaosPath = txst.rmaosOrSpecPath;
            }
            changed = true;
        }
        else if (!txst.glowOrEnvPath.empty())
        {
            mat.textureSlots[2] = txst.glowOrEnvPath;
            changed = true;
        }

        if (changed && pbrCatalog && !mat.textureSlots[0].empty())
        {
            if (const TruePbrRule* rule = pbrCatalog->Match(mat.textureSlots[0]))
            {
                mat.pbr.isTruePbr = true;
                mat.pbr.colorScale = rule->colorScale;
                mat.pbr.roughnessScale = rule->roughnessScale;
                mat.pbr.roughnessOffset = rule->roughnessOffset;
                mat.pbr.specularLevel = rule->specularLevel;
                if (!rule->diffusePath.empty() && !IsPbrTexturePath(mat.textureSlots[0]))
                {
                    mat.textureSlots[0] = rule->diffusePath;
                }
                if (!rule->normalPath.empty())
                {
                    mat.pbr.normalOverridePath = rule->normalPath;
                }
                if (!rule->rmaosPath.empty())
                {
                    mat.pbr.rmaosPath = rule->rmaosPath;
                }
            }
        }

        if (changed)
        {
            if (!submeshTouched[targetIdx])
            {
                submeshTouched[targetIdx] = true;
                ++modifiedCount;
            }
        }
    }

    return modifiedCount;
}

bool IsQualifyingStaticModel(
    const IndexedBaseModel& model,
    const StaticModelExtra& extra,
    float minSpan,
    const ResolvedRule* rule) noexcept
{
    if (model.kind != BaseFormKind::Static &&
        model.kind != BaseFormKind::MovableStatic &&
        model.kind != BaseFormKind::Activator &&
        model.kind != BaseFormKind::Door)
    {
        return false;
    }

    const std::string lowerPath = ToLowerNormalizedPath(model.modelPath);
    if (lowerPath.empty() || !EndsWithIgnoreCaseAscii(lowerPath, ".nif"))
    {
        return false;
    }

    if (rule)
    {
        if (rule->exclude.value_or(false))
        {
            return false;
        }
        if (rule->forceInclude.value_or(false))
        {
            // Never allow VFX meshes into the opaque static bucket even if force-included via a broad glob,
            // unless it isn't a pure FX path.
            if (!ContainsLower(lowerPath, "editormarker") &&
                !ContainsLower(lowerPath, "vvardenfellplume") &&
                !ContainsLower(lowerPath, "fxwaterfall") &&
                !ContainsLower(lowerPath, "fxrapids") &&
                !ContainsLower(lowerPath, "fxfire") &&
                !ContainsLower(lowerPath, "fxsmoke"))
            {
                return true;
            }
        }
    }

    const bool hasExplicitLod = extra.hasDistantLodFlag || !extra.lodMeshPath.empty();
    if (IsExcludedPathSegmentOrPrefix(lowerPath, hasExplicitLod))
    {
        return false;
    }

    // Extra activator filtering: exclude invisible/small interactive gadgets & water sheets
    // unless explicitly marked HasDistantLOD / MNAM.
    if (model.kind == BaseFormKind::Activator && !hasExplicitLod)
    {
        static constexpr std::string_view kActivatorExcluded[] = {
            "orevein",
            "button",
            "lever",
            "pullchain",
            "switch",
            "water",
            "waterfall",
            "rapids",
            "stream",
            "fire",
            "flame",
            "ember",
            "candle",
            "torch",
            "brazier"
        };
        for (const std::string_view pat : kActivatorExcluded)
        {
            if (ContainsLower(lowerPath, pat))
            {
                return false;
            }
        }
    }

    // Extra DOOR filtering: include exterior architecture doors, city gates, fort gates, portcullises,
    // while excluding interior trapdoors, secret panels, cages, and tiny display cases.
    if (model.kind == BaseFormKind::Door && !hasExplicitLod)
    {
        static constexpr std::string_view kDoorExcluded[] = {
            "trapdoor",
            "secret",
            "displaycase",
            "cage",
            "coffin",
            "wardrobe",
            "cabinet",
            "cupboard"
        };
        for (const std::string_view pat : kDoorExcluded)
        {
            if (ContainsLower(lowerPath, pat))
            {
                return false;
            }
        }
    }

    // If explicitly marked HasDistantLOD or has an authored MNAM LOD mesh, qualify even if OBND is absent.
    if (hasExplicitLod)
    {
        return true;
    }

    if (!model.localBounds.IsValid())
    {
        return false;
    }

    const float dx = model.localBounds.max.x - model.localBounds.min.x;
    const float dy = model.localBounds.max.y - model.localBounds.min.y;
    const float dz = model.localBounds.max.z - model.localBounds.min.z;
    if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz))
    {
        return false;
    }

    const float maxSpan = std::max({ dx, dy, dz });
    float effectiveMinSpan = std::max(minSpan, 1.0f);
    if (model.kind == BaseFormKind::Activator)
    {
        effectiveMinSpan = std::max(minSpan * 2.0f, 256.0f);
    }
    else if (model.kind == BaseFormKind::Door)
    {
        effectiveMinSpan = std::max(minSpan, 140.0f);
    }
    else if (ContainsLower(lowerPath, "\\clutter\\") || lowerPath.starts_with("clutter\\"))
    {
        // Known exterior camp, fort, monument, and architectural clutter kits qualify at normal minSpan;
        // miscellaneous clutter paths require a stricter 180u exterior span floor.
        static constexpr std::string_view kExteriorClutterKits[] = {
            "\\clutter\\giant\\",
            "\\clutter\\stockade\\",
            "\\clutter\\woodfires\\",
            "\\clutter\\bones\\",
            "\\clutter\\hagraven\\",
            "\\clutter\\civilwar\\",
            "\\clutter\\imperial\\",
            "\\clutter\\tents\\",
            "\\clutter\\carts\\",
            "\\clutter\\statues\\",
            "\\clutter\\mehrunes\\",
            "\\clutter\\powershrines\\",
            "\\architecture\\",
            "\\dungeons\\"
        };
        bool isExteriorKit = false;
        for (const std::string_view kit : kExteriorClutterKits)
        {
            if (ContainsLower(lowerPath, kit))
            {
                isExteriorKit = true;
                break;
            }
        }
        if (!isExteriorKit)
        {
            effectiveMinSpan = std::max(effectiveMinSpan, 180.0f);
        }
    }

    if (maxSpan < effectiveMinSpan)
    {
        return false;
    }

    // Reject razor-thin flat ground overlays/decals/puddles (which would z-fight with terrain clipmap).
    // Doors are vertical slabs (large dz, small dx or dy), so they naturally pass dz >= 12.0f.
    if (dz < 12.0f && std::max(dx, dy) >= 128.0f)
    {
        return false;
    }

    return true;
}

bool IsPreAuthoredLodMeshPath(std::string_view modelPath) noexcept
{
    if (modelPath.empty())
    {
        return false;
    }
    const std::string lowerPath = ToLowerNormalizedPath(modelPath);
    const std::string_view file = FilenameOfLower(lowerPath);
    if (!EndsWithIgnoreCaseAscii(file, ".nif"))
    {
        return false;
    }
    if (ContainsLower(file, "_lod_") ||
        EndsWithIgnoreCaseAscii(file, "_lod.nif") ||
        EndsWithIgnoreCaseAscii(file, "_lod0.nif") ||
        EndsWithIgnoreCaseAscii(file, "_lod1.nif") ||
        EndsWithIgnoreCaseAscii(file, "_lod2.nif") ||
        EndsWithIgnoreCaseAscii(file, "_lod3.nif"))
    {
        return true;
    }
    if (EndsWithIgnoreCaseAscii(file, "lod.nif") &&
        !EndsWithIgnoreCaseAscii(file, "clod.nif") &&
        !EndsWithIgnoreCaseAscii(file, "plod.nif"))
    {
        return true;
    }
    return false;
}

bool IsLandmarkStaticModel(
    std::string_view modelPath,
    const StaticModelExtra& extra,
    float maxWorldBoundRadius,
    bool ruleForceInclude) noexcept
{
    if (ruleForceInclude)
    {
        return true;
    }

    // Any large visible structure, peak, mountain, castle, bridge, or keep (>= 650u world radius)
    // is always protected from Adaptive LOD culling/tier compression.
    if (std::isfinite(maxWorldBoundRadius) && maxWorldBoundRadius >= 650.0f)
    {
        return true;
    }

    if (modelPath.empty())
    {
        return false;
    }

    const std::string lowerPath = ToLowerNormalizedPath(modelPath);
    const std::string_view file = FilenameOfLower(lowerPath);

    // Never treat small ground clutter, loose rocks, furniture, plants, or debris as landmarks
    // (unless they already crossed the >= 650u world radius threshold above).
    // Preserve architectural clutter kits (e.g. `Architecture\SkyHavenTemple\Clutter\*`) and `Clutter\Statues\*`.
    const bool isArchOrStatueClutter =
        ContainsLower(lowerPath, "\\architecture\\") ||
        ContainsLower(lowerPath, "\\clutter\\statues\\") ||
        ContainsLower(lowerPath, "\\clutter\\mehrunes\\");
    static constexpr std::string_view kNonLandmarkSubstrings[] = {
        "\\furniture\\",
        "\\plants\\",
        "\\flora\\",
        "\\rocks\\",
        "\\rubble\\",
        "\\debris\\",
        "\\dirtcliffs\\",
        "\\trees\\",
        "boulder",
        "pebble",
        "stump",
        "barrel",
        "crate",
        "fence",
        "bush",
        "shrub",
        "fern",
        "grass",
        "weed"
    };
    if (!isArchOrStatueClutter && ContainsLower(lowerPath, "\\clutter\\"))
    {
        return false;
    }
    for (const std::string_view pat : kNonLandmarkSubstrings)
    {
        if (ContainsLower(lowerPath, pat))
        {
            return false;
        }
    }

    // Iconic named landmarks and their modular exterior kits (catches smaller modular walls/arches/towers
    // on High Hrothgar, Dragonsreach, Blue Palace, College of Winterhold, etc. whose radius is 150..649u).
    static constexpr std::string_view kIconicLandmarkSubstrings[] = {
        "dragonsreach",
        "wrcastle",
        "wrcitywall",
        "wrkeep",
        "wrskyforge",
        "wrgildergreen",
        "bluepalace",
        "castledour",
        "solitude\\sarch",
        "solitude\\sbluepalace",
        "solitude\\scastledour",
        "solitude\\slighthouse",
        "solitude\\scitywall",
        "solitude\\stemple",
        "highhrothgar",
        "\\highhrothgar\\",
        "winterhold",
        "\\winterhold\\",
        "windhelm\\whpalace",
        "windhelm\\whbridge",
        "windhelm\\whwall",
        "windhelm\\whgate",
        "understone",
        "riften\\rtwall",
        "riften\\rtkeep",
        "mistveil",
        "skyhaven",
        "sovngarde",
        "volkihar",
        "fortdawnguard",
        "chantry",
        "telmithryn",
        "redmountain",
        "azura",
        "meridia",
        "boethiah",
        "malacath",
        "mehrunes",
        "talos",
        "bleakfalls",
        "labyrinthian",
        "saarthal",
        "skuldafn",
        "valtheim",
        "westernwatchtower",
        "whitewatch"
    };
    for (const std::string_view pat : kIconicLandmarkSubstrings)
    {
        if (ContainsLower(lowerPath, pat))
        {
            return true;
        }
    }

    // General skyline architectural structures (castles, palaces, keeps, towers, temples, statues,
    // forts, bridges, windmills, city walls, aqueducts) inside architecture/dungeon/DLC folders
    // or explicitly tagged HasDistantLOD.
    const bool isArchOrExplicitLod =
        extra.hasDistantLodFlag ||
        !extra.lodMeshPath.empty() ||
        ContainsLower(lowerPath, "\\architecture\\") ||
        ContainsLower(lowerPath, "\\dungeons\\") ||
        ContainsLower(lowerPath, "\\dlc01\\") ||
        ContainsLower(lowerPath, "\\dlc02\\");

    if (isArchOrExplicitLod)
    {
        static constexpr std::string_view kMajorStructureTokens[] = {
            "castle",
            "palace",
            "keep",
            "citadel",
            "cathedral",
            "temple",
            "statue",
            "shrine",
            "lighthouse",
            "monument",
            "obelisk",
            "aqueduct",
            "viaduct",
            "watchtower",
            "belltower",
            "clocktower",
            "tower",
            "bastion",
            "battlement",
            "gatehouse",
            "citywall",
            "windmill",
            "bridge"
        };
        for (const std::string_view tok : kMajorStructureTokens)
        {
            if (ContainsLower(file, tok) || ContainsLower(lowerPath, tok))
            {
                return true;
            }
        }
    }

    return false;
}

bool IsQualifyingVfxModel(
    const IndexedBaseModel& model,
    const StaticModelExtra& extra,
    const ResolvedRule* rule) noexcept
{
    (void)extra;
    if (model.kind != BaseFormKind::Static &&
        model.kind != BaseFormKind::MovableStatic &&
        model.kind != BaseFormKind::Activator &&
        model.kind != BaseFormKind::Vfx)
    {
        return false;
    }

    const std::string lowerPath = ToLowerNormalizedPath(model.modelPath);
    if (lowerPath.empty() || !EndsWithIgnoreCaseAscii(lowerPath, ".nif"))
    {
        return false;
    }

    if (rule && rule->exclude.value_or(false))
    {
        return false;
    }

    // Always exclude engine markers, triggers, collision boxes, indoor dust/cobwebs/beams/fog planes.
    static constexpr std::string_view kVfxExcluded[] = {
        "editormarker",
        "\\markers\\",
        "markerx",
        "xmarker",
        "trigger",
        "collision",
        "lightbeam",
        "godray",
        "fxdust",
        "fxfog",
        "fxspiderweb",
        "cobweb",
        "fxinsect",
        "fxmoth",
        "fxfish",
        "fxleaves",
        "fxfalling",
        "fxaurora",
        "fxsky",
        "fxsnow",
        "fxrain",
        "fxsplash",
        "fxripple",
        "fxglow"
    };
    for (const std::string_view pat : kVfxExcluded)
    {
        if (ContainsLower(lowerPath, pat))
        {
            return false;
        }
    }

    if (rule && rule->forceInclude.value_or(false))
    {
        if (ContainsLower(lowerPath, "vvardenfellplume") ||
            ContainsLower(lowerPath, "\\effects\\") ||
            ContainsLower(lowerPath, "\\fx\\") ||
            model.kind == BaseFormKind::Vfx)
        {
            return true;
        }
    }

    const std::string_view file = FilenameOfLower(lowerPath);
    static constexpr std::string_view kVfxIncluded[] = {
        "fxwaterfall",
        "fxrapids",
        "fxfire",
        "fxflame",
        "fxsmokechimney",
        "fxsmokelarge",
        "fxsmokewispslg",
        "fxsteamcrack",
        "vvardenfellplume",
        "fxgeyser",
        "fxvolcano"
    };
    for (const std::string_view pat : kVfxIncluded)
    {
        if (ContainsLower(file, pat) || ContainsLower(lowerPath, pat))
        {
            return true;
        }
    }

    return false;
}

} // namespace streamlod
