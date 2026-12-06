#include "streamlod/SeasonSwapCatalog.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <unordered_set>

#include "streamlod/BsaArchive.h"

namespace streamlod
{
namespace
{
[[nodiscard]] std::string_view TrimAscii(std::string_view s) noexcept
{
    while (!s.empty() &&
           (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
    {
        s.remove_prefix(1u);
    }
    while (!s.empty() &&
           (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
    {
        s.remove_suffix(1u);
    }
    return s;
}

void StripUtf8Bom(std::string_view& text) noexcept
{
    if (text.size() >= 3u &&
        static_cast<unsigned char>(text[0]) == 0xEFu &&
        static_cast<unsigned char>(text[1]) == 0xBBu &&
        static_cast<unsigned char>(text[2]) == 0xBFu)
    {
        text.remove_prefix(3u);
    }
}

[[nodiscard]] std::string ToLowerAscii(std::string_view s)
{
    std::string out(s.size(), '\0');
    for (std::size_t i = 0u; i < s.size(); ++i)
    {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    }
    return out;
}

[[nodiscard]] bool EndsWithAscii(std::string_view s, std::string_view suffix) noexcept
{
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

[[nodiscard]] std::string_view FilenameOfLower(std::string_view path) noexcept
{
    const std::size_t sep = path.find_last_of("\\/");
    return (sep == std::string_view::npos) ? path : path.substr(sep + 1u);
}

[[nodiscard]] std::vector<std::string_view> SplitChar(std::string_view s, char delim)
{
    std::vector<std::string_view> out;
    std::size_t start = 0u;
    while (start <= s.size())
    {
        const std::size_t pos = s.find(delim, start);
        if (pos == std::string_view::npos)
        {
            out.push_back(s.substr(start));
            break;
        }
        out.push_back(s.substr(start, pos - start));
        start = pos + 1u;
    }
    return out;
}

[[nodiscard]] bool ParseIntDecimal(std::string_view token, int& outVal) noexcept
{
    token = TrimAscii(token);
    if (token.empty())
    {
        return false;
    }
    int val = 0;
    const auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), val, 10);
    if (ec != std::errc{} || ptr != token.data() + token.size())
    {
        return false;
    }
    outVal = val;
    return true;
}

[[nodiscard]] bool ParseBoolToken(std::string_view token, bool& outVal) noexcept
{
    token = TrimAscii(token);
    if (token.empty())
    {
        return false;
    }
    const std::string lower = ToLowerAscii(token);
    if (lower == "true" || lower == "1" || lower == "yes" || lower == "on")
    {
        outVal = true;
        return true;
    }
    if (lower == "false" || lower == "0" || lower == "no" || lower == "off")
    {
        outVal = false;
        return true;
    }
    return false;
}

[[nodiscard]] bool ParseHexU32(std::string_view token, std::uint32_t& outVal) noexcept
{
    token = TrimAscii(token);
    if (token.size() >= 2u && token[0] == '0' && (token[1] == 'x' || token[1] == 'X'))
    {
        token.remove_prefix(2u);
    }
    if (token.empty() || token.size() > 8u)
    {
        return false;
    }
    std::uint32_t value = 0u;
    const auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), value, 16);
    if (ec != std::errc{} || ptr != token.data() + token.size())
    {
        return false;
    }
    outVal = value;
    return true;
}

[[nodiscard]] FormId ComposeRuntimeFormId(std::uint32_t rawLocalId, const PluginSlot& slot) noexcept
{
    if (slot.isLight)
    {
        return 0xFE000000u |
               ((static_cast<std::uint32_t>(slot.slotIndex) & 0x0FFFu) << 12u) |
               (rawLocalId & 0x00000FFFu);
    }
    return ((static_cast<std::uint32_t>(slot.slotIndex) & 0xFFu) << 24u) |
           (rawLocalId & 0x00FFFFFFu);
}

[[nodiscard]] std::optional<Season> ParseSeasonToken(std::string_view lowerToken) noexcept
{
    if (lowerToken == "winter") return Season::Winter;
    if (lowerToken == "spring") return Season::Spring;
    if (lowerToken == "summer") return Season::Summer;
    if (lowerToken == "autumn" || lowerToken == "fall") return Season::Autumn;
    if (lowerToken == "default") return Season::Default;
    return std::nullopt;
}

[[nodiscard]] std::optional<SeasonFormCategory> ParseSwapCategoryKeyword(std::string_view lowerToken) noexcept
{
    if (lowerToken == "ltex" || lowerToken == "landtextures" || lowerToken == "land textures")
    {
        return SeasonFormCategory::LandTexture;
    }
    if (lowerToken == "statics")
    {
        return SeasonFormCategory::Static;
    }
    if (lowerToken == "movablestatics" || lowerToken == "movable statics")
    {
        return SeasonFormCategory::MovableStatic;
    }
    if (lowerToken == "activators")
    {
        return SeasonFormCategory::Activator;
    }
    if (lowerToken == "furniture")
    {
        return SeasonFormCategory::Furniture;
    }
    if (lowerToken == "trees")
    {
        return SeasonFormCategory::Tree;
    }
    if (lowerToken == "flora")
    {
        return SeasonFormCategory::Flora;
    }
    if (lowerToken == "visualeffects" || lowerToken == "visual effects")
    {
        return SeasonFormCategory::VisualEffect;
    }
    if (lowerToken == "forms" || lowerToken == "objects" || lowerToken == "references")
    {
        return SeasonFormCategory::Any;
    }
    return std::nullopt;
}

[[nodiscard]] bool IsNumericOrChanceField(std::string_view token) noexcept
{
    token = TrimAscii(token);
    if (token.empty())
    {
        return false;
    }
    const std::string lower = ToLowerAscii(token);
    if (lower.starts_with("chance(") || lower.starts_with("pos") ||
        lower.starts_with("rot") || lower.starts_with("scale") ||
        lower.starts_with("flag"))
    {
        return true;
    }
    bool hasDigit = false;
    for (const char ch : token)
    {
        if (std::isdigit(static_cast<unsigned char>(ch)))
        {
            hasDigit = true;
        }
        else if (ch != '.' && ch != '%' && ch != '-' && ch != '+')
        {
            return false;
        }
    }
    return hasDigit;
}

struct ParsedToken
{
    enum class Kind : std::uint8_t
    {
        Invalid = 0,
        FormId = 1,
        EditorId = 2,
        None = 3,
    };

    Kind kind = Kind::Invalid;
    FormId formId = kInvalidFormId;
    std::string editorId;
    std::string editorIdLower;
};

[[nodiscard]] ParsedToken ParseFormOrEditorToken(
    std::string_view rawToken,
    const std::unordered_map<std::string, const PluginSlot*>& pluginByLowerName,
    bool hasLoadOrder)
{
    ParsedToken out{};
    const std::string_view tok = TrimAscii(rawToken);
    if (tok.empty())
    {
        return out;
    }

    const std::string lower = ToLowerAscii(tok);
    if (lower == "none" || lower == "null")
    {
        out.kind = ParsedToken::Kind::None;
        return out;
    }

    const std::size_t tilde = tok.find('~');
    if (tilde != std::string_view::npos)
    {
        const std::string_view hexPart = TrimAscii(tok.substr(0, tilde));
        const std::string_view plugPart = TrimAscii(tok.substr(tilde + 1u));
        std::uint32_t rawId = 0u;
        if (!ParseHexU32(hexPart, rawId) || plugPart.empty())
        {
            return out;
        }
        const std::string plugLower = ToLowerAscii(plugPart);
        if (hasLoadOrder)
        {
            const auto it = pluginByLowerName.find(plugLower);
            if (it == pluginByLowerName.end() || !it->second)
            {
                return out;
            }
            out.kind = ParsedToken::Kind::FormId;
            out.formId = ComposeRuntimeFormId(rawId, *it->second);
            return out;
        }

        // Fallback when ParseIni is called without an active loadOrder table:
        // resolve Skyrim.esm into slot 0x00 and preserve raw FormIDs for other plugins.
        out.kind = ParsedToken::Kind::FormId;
        out.formId = (plugLower == "skyrim.esm") ? (rawId & 0x00FFFFFFu) : rawId;
        return out;
    }

    if (tok.size() >= 3u && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X'))
    {
        std::uint32_t rawId = 0u;
        if (ParseHexU32(tok, rawId))
        {
            out.kind = ParsedToken::Kind::FormId;
            out.formId = rawId;
            return out;
        }
    }

    out.kind = ParsedToken::Kind::EditorId;
    out.editorId = std::string(tok);
    out.editorIdLower = lower;
    return out;
}

[[nodiscard]] bool IsValidWorldspaceFilterList(std::string_view csv) noexcept
{
    bool anyItem = false;
    for (std::string_view item : SplitChar(csv, ','))
    {
        item = TrimAscii(item);
        if (item.empty())
        {
            continue;
        }
        if (item.front() == '-')
        {
            item.remove_prefix(1u);
            item = TrimAscii(item);
        }
        if (item.empty())
        {
            return false;
        }
        anyItem = true;
        if (item == "*")
        {
            continue;
        }
        const std::string lower = ToLowerAscii(item);
        if (lower == "none" || lower == "null")
        {
            return false;
        }
        if (lower.starts_with("0x"))
        {
            std::uint32_t dummy = 0u;
            if (ParseHexU32(lower, dummy))
            {
                return false;
            }
        }
        bool allDigits = true;
        for (const char ch : item)
        {
            const unsigned char uch = static_cast<unsigned char>(ch);
            if (!std::isalnum(uch) && ch != '_')
            {
                return false;
            }
            if (!std::isdigit(uch))
            {
                allDigits = false;
            }
        }
        if (allDigits)
        {
            return false;
        }
    }
    return anyItem;
}

void AppendWorldspaceFilterList(
    std::string_view csv,
    std::vector<std::string>& outInclude,
    std::vector<std::string>& outExclude)
{
    for (std::string_view item : SplitChar(csv, ','))
    {
        item = TrimAscii(item);
        if (item.empty())
        {
            continue;
        }
        bool exclude = false;
        if (item.front() == '-')
        {
            exclude = true;
            item.remove_prefix(1u);
            item = TrimAscii(item);
        }
        if (item.empty())
        {
            continue;
        }
        std::string lower = ToLowerAscii(item);
        if (lower == "all" || lower == "*")
        {
            continue;
        }
        if (exclude)
        {
            outExclude.push_back(std::move(lower));
        }
        else
        {
            outInclude.push_back(std::move(lower));
        }
    }
}

[[nodiscard]] int MapSkyrimMonthNameToIndex(std::string_view lowerKey) noexcept
{
    if (lowerKey == "morning star") return 0;
    if (lowerKey == "sun's dawn" || lowerKey == "suns dawn") return 1;
    if (lowerKey == "first seed") return 2;
    if (lowerKey == "rain's hand" || lowerKey == "rains hand") return 3;
    if (lowerKey == "second seed") return 4;
    if (lowerKey == "mid year") return 5;
    if (lowerKey == "sun's height" || lowerKey == "suns height") return 6;
    if (lowerKey == "last seed") return 7;
    if (lowerKey == "hearthfire") return 8;
    if (lowerKey == "frost fall" || lowerKey == "frostfall") return 9;
    if (lowerKey == "sun's dusk" || lowerKey == "suns dusk") return 10;
    if (lowerKey == "evening star") return 11;
    return -1;
}

[[nodiscard]] bool ShouldSkipCategoryForAutoWin(const SeasonConfig& cfg, SeasonFormCategory cat) noexcept
{
    switch (cat)
    {
        case SeasonFormCategory::LandTexture:
            return cfg.skipAutoLandTextures;
        case SeasonFormCategory::Activator:
            return cfg.skipAutoActivators;
        case SeasonFormCategory::Furniture:
            return cfg.skipAutoFurniture;
        case SeasonFormCategory::MovableStatic:
            return cfg.skipAutoMovableStatics;
        case SeasonFormCategory::Static:
            return cfg.skipAutoStatics;
        case SeasonFormCategory::Tree:
            return cfg.skipAutoTrees;
        default:
            return false;
    }
}

[[nodiscard]] bool IsCategoryEnabledInSeasonConfig(
    const SeasonConfig& cfg,
    Season season,
    SeasonFormCategory cat) noexcept
{
    if (!cfg.configFound || season == Season::Default)
    {
        return true;
    }
    const auto& ps = cfg.perSeason[static_cast<std::size_t>(season)];
    switch (cat)
    {
        case SeasonFormCategory::Static:
            return ps.enableStatics;
        case SeasonFormCategory::Tree:
            return ps.enableTrees;
        case SeasonFormCategory::MovableStatic:
            return ps.enableMovableStatics;
        case SeasonFormCategory::Activator:
            return ps.enableActivators;
        case SeasonFormCategory::Furniture:
            return ps.enableFurniture;
        default:
            return true;
    }
}
} // namespace

bool SeasonConfig::IsWorldspaceEnabledForSeason(Season season, std::string_view worldspaceEdid) const
{
    if (season == Season::Default)
    {
        return false;
    }
    const auto& list = perSeason[static_cast<std::size_t>(season)].worldspacesLower;
    if (list.empty() || worldspaceEdid.empty())
    {
        return true;
    }
    const std::string wsLower = ToLowerAscii(worldspaceEdid);
    return std::find(list.begin(), list.end(), wsLower) != list.end();
}

void SeasonSwapCatalog::ParseConfigIni(std::string_view text)
{
    StripUtf8Bom(text);
    config_.configFound = true;

    enum class ConfigSection : std::uint8_t
    {
        None = 0,
        Settings = 1,
        Season = 2,
    };

    ConfigSection curSec = ConfigSection::None;
    Season curSeason = Season::Default;

    std::size_t pos = 0u;
    while (pos < text.size())
    {
        const std::size_t nl = text.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? text.size() : nl + 1u;

        const std::size_t semi = line.find(';');
        const std::size_t hash = line.find('#');
        const std::size_t commentPos = std::min(semi, hash);
        if (commentPos != std::string_view::npos)
        {
            line = line.substr(0u, commentPos);
        }

        line = TrimAscii(line);
        if (line.empty())
        {
            continue;
        }

        if (line.front() == '[' && line.back() == ']')
        {
            const std::string lowerHeader = ToLowerAscii(TrimAscii(line.substr(1u, line.size() - 2u)));
            if (lowerHeader == "settings")
            {
                curSec = ConfigSection::Settings;
                curSeason = Season::Default;
            }
            else if (const auto s = ParseSeasonToken(lowerHeader); s && *s != Season::Default)
            {
                curSec = ConfigSection::Season;
                curSeason = *s;
            }
            else
            {
                curSec = ConfigSection::None;
                curSeason = Season::Default;
            }
            continue;
        }

        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos)
        {
            continue;
        }

        const std::string keyLower = ToLowerAscii(TrimAscii(line.substr(0u, eq)));
        const std::string_view valRaw = TrimAscii(line.substr(eq + 1u));

        if (curSec == ConfigSection::Settings)
        {
            int iv = 0;
            if (keyLower == "season type")
            {
                if (ParseIntDecimal(valRaw, iv))
                {
                    config_.seasonType = std::clamp(iv, 0, 5);
                }
            }
            else if (const int monthIdx = MapSkyrimMonthNameToIndex(keyLower); monthIdx >= 0)
            {
                if (ParseIntDecimal(valRaw, iv))
                {
                    config_.monthSeasons[static_cast<std::size_t>(monthIdx)] = SeasonFromPo3Enum(iv);
                }
            }
        }
        else if (curSec == ConfigSection::Season && curSeason != Season::Default)
        {
            auto& ps = config_.perSeason[static_cast<std::size_t>(curSeason)];
            bool bv = false;
            if (keyLower == "worldspaces")
            {
                ps.worldspacesLower.clear();
                for (std::string_view part : SplitChar(valRaw, '|'))
                {
                    for (std::string_view item : SplitChar(part, ','))
                    {
                        item = TrimAscii(item);
                        if (item.empty()) continue;
                        std::string lo = ToLowerAscii(item);
                        if (lo == "all" || lo == "*") continue;
                        if (std::find(ps.worldspacesLower.begin(), ps.worldspacesLower.end(), lo) == ps.worldspacesLower.end())
                        {
                            ps.worldspacesLower.push_back(std::move(lo));
                        }
                    }
                }
            }
            else if (keyLower == "statics" && ParseBoolToken(valRaw, bv))
            {
                ps.enableStatics = bv;
            }
            else if (keyLower == "trees" && ParseBoolToken(valRaw, bv))
            {
                ps.enableTrees = bv;
            }
            else if ((keyLower == "movable statics" || keyLower == "movablestatics") && ParseBoolToken(valRaw, bv))
            {
                ps.enableMovableStatics = bv;
            }
            else if (keyLower == "activators" && ParseBoolToken(valRaw, bv))
            {
                ps.enableActivators = bv;
            }
            else if (keyLower == "furniture" && ParseBoolToken(valRaw, bv))
            {
                ps.enableFurniture = bv;
            }
            else if (curSeason == Season::Winter)
            {
                if (keyLower == "ignore auto generated win formswap" && ParseBoolToken(valRaw, bv))
                {
                    config_.ignoreAutoGeneratedWinFormSwap = bv;
                }
                else if (keyLower == "skip land textures" && ParseBoolToken(valRaw, bv))
                {
                    config_.skipAutoLandTextures = bv;
                }
                else if (keyLower == "skip activator" && ParseBoolToken(valRaw, bv))
                {
                    config_.skipAutoActivators = bv;
                }
                else if (keyLower == "skip furniture" && ParseBoolToken(valRaw, bv))
                {
                    config_.skipAutoFurniture = bv;
                }
                else if (keyLower == "skip movable statics" && ParseBoolToken(valRaw, bv))
                {
                    config_.skipAutoMovableStatics = bv;
                }
                else if (keyLower == "skip statics" && ParseBoolToken(valRaw, bv))
                {
                    config_.skipAutoStatics = bv;
                }
                else if (keyLower == "skip tree" && ParseBoolToken(valRaw, bv))
                {
                    config_.skipAutoTrees = bv;
                }
            }
        }
    }
}

SeasonSwapCatalog SeasonSwapCatalog::LoadFromVfs(
    const VirtualFileSystem& vfs,
    std::span<const PluginSlot> loadOrder)
{
    SeasonSwapCatalog catalog;

    // Detect `SnowOverSkyrim.esp` in the active load order so Winter can match
    // po3_SeasonsOfSkyrim's dynamic directional snow shader behavior.
    for (const PluginSlot& slot : loadOrder)
    {
        if (ToLowerAscii(slot.name) == "snowoverskyrim.esp")
        {
            catalog.hasSnowOverSkyrimPlugin_ = true;
            break;
        }
    }

    // 1. Parse official `Data\SKSE\Plugins\po3_SeasonsOfSkyrim.ini` configuration first.
    if (const auto cfgBytes = vfs.ReadFile("skse\\plugins\\po3_seasonsofskyrim.ini"))
    {
        const std::string_view cfgText(reinterpret_cast<const char*>(cfgBytes->data()), cfgBytes->size());
        catalog.ParseConfigIni(cfgText);
    }

    struct SwapFileEntry
    {
        std::string path;
        Season fileSeason = Season::Default;
        bool isAutoWin = false;
        bool countOnlyIfRulesAdded = false;
    };

    std::unordered_set<std::string> seen;
    std::vector<SwapFileEntry> autoWinFiles;
    std::vector<SwapFileEntry> modSeasonFiles;
    std::vector<SwapFileEntry> legacyFiles;

    auto addFile = [&](std::vector<SwapFileEntry>& bucket, SwapFileEntry entry) {
        if (!entry.path.empty() && seen.insert(entry.path).second)
        {
            bucket.push_back(std::move(entry));
        }
    };

    // 2. Official `po3_SeasonsOfSkyrim` swap directory: `Data\Seasons\*_{WIN,SPR,SUM,AUT}.ini`
    //    (plus `MainFormSwap_WIN.ini`, loaded first so mod INIs override auto-generated swaps).
    for (std::string& p : vfs.EnumerateFiles("seasons", ".ini"))
    {
        const std::string lower = ToLowerAscii(p);
        const std::string_view fname = FilenameOfLower(lower);

        if (fname == "serialization.ini" || EndsWithAscii(fname, "_snow.ini"))
        {
            continue;
        }

        if (fname == "mainformswap_win.ini")
        {
            if (!catalog.config_.ignoreAutoGeneratedWinFormSwap)
            {
                addFile(autoWinFiles, { std::move(p), Season::Winter, true, false });
            }
        }
        else if (EndsWithAscii(fname, "_win.ini"))
        {
            addFile(modSeasonFiles, { std::move(p), Season::Winter, false, false });
        }
        else if (EndsWithAscii(fname, "_spr.ini"))
        {
            addFile(modSeasonFiles, { std::move(p), Season::Spring, false, false });
        }
        else if (EndsWithAscii(fname, "_sum.ini"))
        {
            addFile(modSeasonFiles, { std::move(p), Season::Summer, false, false });
        }
        else if (EndsWithAscii(fname, "_aut.ini"))
        {
            addFile(modSeasonFiles, { std::move(p), Season::Autumn, false, false });
        }
        else if (EndsWithAscii(fname, "_seasons.ini"))
        {
            addFile(legacyFiles, { std::move(p), Season::Default, false, false });
        }
    }

    // 3. Legacy / custom top-level `Data\*_SEASONS.ini` and root `po3_Seasons*.ini`.
    for (std::string& p : vfs.EnumerateRootFiles("_seasons.ini"))
    {
        addFile(legacyFiles, { std::move(p), Season::Default, false, false });
    }
    static constexpr std::string_view kLegacyRootCandidates[] = {
        "po3_seasonsofskyrim.ini",
        "po3_seasons.ini",
    };
    for (const std::string_view candidate : kLegacyRootCandidates)
    {
        if (vfs.Exists(candidate))
        {
            addFile(legacyFiles, { std::string(candidate), Season::Default, false, true });
        }
    }

    auto sortByPath = [](std::vector<SwapFileEntry>& v) {
        std::sort(v.begin(), v.end(), [](const SwapFileEntry& a, const SwapFileEntry& b) {
            return a.path < b.path;
        });
    };
    sortByPath(autoWinFiles);
    sortByPath(modSeasonFiles);
    sortByPath(legacyFiles);

    auto processBucket = [&](const std::vector<SwapFileEntry>& bucket) {
        for (const SwapFileEntry& entry : bucket)
        {
            const auto bytes = vfs.ReadFile(entry.path);
            if (!bytes)
            {
                continue;
            }
            const std::string_view text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
            const std::size_t rulesBefore = catalog.rules_.size();

            const bool useCfgWs = (entry.fileSeason != Season::Default && catalog.config_.configFound);
            catalog.ParseIni(text, loadOrder, entry.fileSeason, useCfgWs, entry.isAutoWin);
            if (!entry.countOnlyIfRulesAdded || catalog.rules_.size() > rulesBefore)
            {
                ++catalog.filesParsed_;
            }
        }
    };

    // Priority order: auto-generated WIN base first -> mod-authored seasonal INIs -> legacy INIs.
    processBucket(autoWinFiles);
    processBucket(modSeasonFiles);
    processBucket(legacyFiles);

    return catalog;
}

void SeasonSwapCatalog::ParseIni(
    std::string_view text,
    std::span<const PluginSlot> loadOrder,
    Season defaultSeason,
    bool useConfigWorldspaces,
    bool isAutoGeneratedWin)
{
    StripUtf8Bom(text);

    std::unordered_map<std::string, const PluginSlot*> pluginByLowerName;
    const bool hasLoadOrder = !loadOrder.empty();
    if (hasLoadOrder)
    {
        pluginByLowerName.reserve(loadOrder.size());
        for (const PluginSlot& slot : loadOrder)
        {
            pluginByLowerName.emplace(ToLowerAscii(slot.name), &slot);
        }
    }

    bool inSwapSection = false;
    Season sectionSeason = Season::Default;
    SeasonFormCategory sectionCategory = SeasonFormCategory::Any;
    bool sectionWildcardSeason = false;
    bool sectionSkipByConfig = false;
    std::vector<std::string> sectionIncWs;
    std::vector<std::string> sectionExcWs;

    std::size_t pos = 0u;
    while (pos < text.size())
    {
        const std::size_t nl = text.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? text.size() : nl + 1u;

        // Strip comments starting with ';' or '#'
        const std::size_t semi = line.find(';');
        const std::size_t hash = line.find('#');
        const std::size_t commentPos = std::min(semi, hash);
        if (commentPos != std::string_view::npos)
        {
            line = line.substr(0u, commentPos);
        }

        line = TrimAscii(line);
        if (line.empty())
        {
            continue;
        }

        // Section header `[...]`
        if (line.front() == '[' && line.back() == ']')
        {
            const std::string_view header = TrimAscii(line.substr(1u, line.size() - 2u));
            inSwapSection = false;
            sectionSeason = Season::Default;
            sectionCategory = SeasonFormCategory::Any;
            sectionWildcardSeason = false;
            sectionSkipByConfig = false;
            sectionIncWs.clear();
            sectionExcWs.clear();

            bool sawSeason = false;
            bool sawCategory = false;
            const auto parts = SplitChar(header, '|');
            for (std::string_view rawPart : parts)
            {
                const std::string_view part = TrimAscii(rawPart);
                if (part.empty()) continue;
                const std::string lower = ToLowerAscii(part);
                if (const auto parsedSeason = ParseSeasonToken(lower))
                {
                    sectionSeason = *parsedSeason;
                    sawSeason = true;
                }
                else if (const auto parsedCat = ParseSwapCategoryKeyword(lower))
                {
                    sectionCategory = *parsedCat;
                    sawCategory = true;
                }
                else if (sawSeason || sawCategory)
                {
                    AppendWorldspaceFilterList(part, sectionIncWs, sectionExcWs);
                }
            }

            if (sawSeason)
            {
                inSwapSection = true;
                sectionWildcardSeason = false;
            }
            else if (sawCategory)
            {
                inSwapSection = true;
                if (defaultSeason != Season::Default)
                {
                    // Official `Data\Seasons\*_{WIN,SPR,SUM,AUT}.ini`: filename suffix defines season!
                    sectionSeason = defaultSeason;
                    sectionWildcardSeason = false;
                }
                else
                {
                    sectionWildcardSeason = true;
                }
            }

            if (inSwapSection)
            {
                if (isAutoGeneratedWin && ShouldSkipCategoryForAutoWin(config_, sectionCategory))
                {
                    sectionSkipByConfig = true;
                }
                else if (!sectionWildcardSeason && !IsCategoryEnabledInSeasonConfig(config_, sectionSeason, sectionCategory))
                {
                    sectionSkipByConfig = true;
                }
            }
            continue;
        }

        if (!inSwapSection || sectionSkipByConfig)
        {
            continue;
        }

        // Swap rules require at least one '|' delimiter (`Source|Target...`).
        // Key=Value INI settings lines (e.g. `Worldspaces = Tamriel|WhiterunWorld`) MUST be ignored!
        const std::size_t firstPipe = line.find('|');
        if (firstPipe == std::string_view::npos)
        {
            continue;
        }
        const std::size_t firstEq = line.find('=');
        if (firstEq != std::string_view::npos && firstEq < firstPipe)
        {
            continue;
        }

        const auto fields = SplitChar(line, '|');
        if (fields.size() < 2u)
        {
            continue;
        }

        const ParsedToken src = ParseFormOrEditorToken(fields[0], pluginByLowerName, hasLoadOrder);
        if (src.kind != ParsedToken::Kind::FormId && src.kind != ParsedToken::Kind::EditorId)
        {
            continue;
        }

        // Take the first non-empty target token (supports comma-separated BOS-style target lists cleanly).
        ParsedToken dst{};
        for (std::string_view cand : SplitChar(fields[1], ','))
        {
            cand = TrimAscii(cand);
            if (cand.empty()) continue;
            dst = ParseFormOrEditorToken(cand, pluginByLowerName, hasLoadOrder);
            if (dst.kind != ParsedToken::Kind::Invalid)
            {
                break;
            }
        }
        if (dst.kind == ParsedToken::Kind::Invalid)
        {
            continue;
        }

        Rule rule{};
        rule.season = sectionSeason;
        rule.category = sectionCategory;
        rule.wildcardSeason = sectionWildcardSeason;
        rule.sourceFormId = (src.kind == ParsedToken::Kind::FormId) ? src.formId : kInvalidFormId;
        rule.sourceEdidLower = (src.kind == ParsedToken::Kind::EditorId) ? src.editorIdLower : std::string{};
        rule.includeWorldspacesLower = sectionIncWs;
        rule.excludeWorldspacesLower = sectionExcWs;
        rule.order = static_cast<std::uint32_t>(rules_.size());

        if (dst.kind == ParsedToken::Kind::None)
        {
            rule.target.remove = true;
        }
        else if (dst.kind == ParsedToken::Kind::FormId)
        {
            rule.target.targetFormId = dst.formId;
        }
        else
        {
            rule.target.targetEditorId = dst.editorId;
        }

        // Optional trailing fields (inline season override or worldspace filter; ignore chance/transform fields).
        for (std::size_t fi = 2u; fi < fields.size(); ++fi)
        {
            const std::string_view extra = TrimAscii(fields[fi]);
            if (extra.empty() || IsNumericOrChanceField(extra))
            {
                continue;
            }
            const std::string extraLower = ToLowerAscii(extra);
            if (const auto inlineSeason = ParseSeasonToken(extraLower))
            {
                rule.season = *inlineSeason;
                rule.wildcardSeason = false;
            }
            else if (!ParseSwapCategoryKeyword(extraLower).has_value() && IsValidWorldspaceFilterList(extra))
            {
                AppendWorldspaceFilterList(extra, rule.includeWorldspacesLower, rule.excludeWorldspacesLower);
            }
        }

        // If the file came from `Data\Seasons\*_{WIN,SPR,SUM,AUT}.ini` and the rule did not specify its
        // own worldspace include filter, enforce `po3_SeasonsOfSkyrim.ini` `[Season] Worldspaces = ...`.
        if (rule.includeWorldspacesLower.empty() && useConfigWorldspaces)
        {
            rule.useConfigWorldspaces = true;
        }

        const std::size_t ruleIdx = rules_.size();
        if (rule.sourceFormId != kInvalidFormId)
        {
            rulesByFormId_[rule.sourceFormId].push_back(ruleIdx);
        }
        if (!rule.sourceEdidLower.empty())
        {
            rulesByEdidLower_[rule.sourceEdidLower].push_back(ruleIdx);
        }
        rules_.push_back(std::move(rule));
    }
}

std::optional<SeasonSwapTarget> SeasonSwapCatalog::ResolveFormSwap(
    Season season,
    FormId origForm,
    std::string_view origEdid,
    std::string_view worldspaceEdid,
    SeasonFormCategory categoryFilter) const
{
    if (rules_.empty())
    {
        return std::nullopt;
    }

    const std::string wsLower = ToLowerAscii(worldspaceEdid);
    const std::string edidLower = origEdid.empty() ? std::string{} : ToLowerAscii(origEdid);

    const Rule* bestRule = nullptr;
    int bestSeasonSpec = -1;
    int bestWsSpec = -1;

    auto considerIndex = [&](std::size_t idx) {
        const Rule& r = rules_[idx];

        // 0. Optional category filter
        if (categoryFilter != SeasonFormCategory::Any &&
            r.category != SeasonFormCategory::Any &&
            r.category != categoryFilter)
        {
            return;
        }

        // 1. Season match check
        int seasonSpec = -1;
        if (!r.wildcardSeason && r.season == season)
        {
            seasonSpec = 2; // Exact season match
        }
        else if (r.wildcardSeason && season != Season::Default)
        {
            seasonSpec = 1; // Generic `[Forms]` fallback for active seasons
        }
        else
        {
            return;
        }

        // 2. Worldspace filter check
        for (const std::string& ex : r.excludeWorldspacesLower)
        {
            if (!wsLower.empty() && wsLower == ex)
            {
                return;
            }
        }
        int wsSpec = 0;
        if (!r.includeWorldspacesLower.empty())
        {
            bool matchedWs = false;
            if (!wsLower.empty())
            {
                for (const std::string& inc : r.includeWorldspacesLower)
                {
                    if (wsLower == inc)
                    {
                        matchedWs = true;
                        break;
                    }
                }
            }
            if (!matchedWs)
            {
                return;
            }
            wsSpec = 1; // Worldspace-specific rule takes precedence over global rule
        }
        else if (r.useConfigWorldspaces)
        {
            if (!config_.IsWorldspaceEnabledForSeason(season, wsLower))
            {
                return;
            }
        }

        const bool isBetter =
            (!bestRule) ||
            (seasonSpec > bestSeasonSpec) ||
            (seasonSpec == bestSeasonSpec && wsSpec > bestWsSpec) ||
            (seasonSpec == bestSeasonSpec && wsSpec == bestWsSpec && r.order > bestRule->order);

        if (isBetter)
        {
            bestRule = &r;
            bestSeasonSpec = seasonSpec;
            bestWsSpec = wsSpec;
        }
    };

    if (origForm != kInvalidFormId)
    {
        if (const auto it = rulesByFormId_.find(origForm); it != rulesByFormId_.end())
        {
            for (const std::size_t idx : it->second)
            {
                considerIndex(idx);
            }
        }
    }

    if (!edidLower.empty())
    {
        if (const auto it = rulesByEdidLower_.find(edidLower); it != rulesByEdidLower_.end())
        {
            for (const std::size_t idx : it->second)
            {
                considerIndex(idx);
            }
        }
    }

    if (!bestRule)
    {
        return std::nullopt;
    }
    return bestRule->target;
}

SeasonCatalogStats SeasonSwapCatalog::ComputeStats() const noexcept
{
    SeasonCatalogStats s{};
    for (const Rule& r : rules_)
    {
        switch (r.category)
        {
            case SeasonFormCategory::LandTexture:
                ++s.landTextureRules;
                break;
            case SeasonFormCategory::Static:
            case SeasonFormCategory::MovableStatic:
            case SeasonFormCategory::Activator:
            case SeasonFormCategory::Furniture:
                ++s.staticRules;
                break;
            case SeasonFormCategory::Tree:
            case SeasonFormCategory::Flora:
                ++s.treeRules;
                break;
            default:
                ++s.otherRules;
                break;
        }
        switch (r.season)
        {
            case Season::Winter:
                ++s.winterRules;
                break;
            case Season::Spring:
                ++s.springRules;
                break;
            case Season::Summer:
                ++s.summerRules;
                break;
            case Season::Autumn:
                ++s.autumnRules;
                break;
            default:
                break;
        }
    }
    return s;
}

ContentHash SeasonSwapCatalog::ComputeFingerprint() const
{
    ContentHasher hasher;
    hasher.UpdateU32(0x53535750u); // 'SSWP'
    hasher.UpdateU32(2u);
    hasher.UpdateU32(static_cast<std::uint32_t>(config_.configFound ? 1u : 0u) |
                     (hasSnowOverSkyrimPlugin_ ? 2u : 0u) |
                     (static_cast<std::uint32_t>(config_.seasonType & 0xFF) << 8u));
    hasher.UpdateU64(static_cast<std::uint64_t>(rules_.size()));
    for (const Rule& r : rules_)
    {
        hasher.UpdateU32(
            static_cast<std::uint32_t>(r.season) |
            (static_cast<std::uint32_t>(r.category) << 4u) |
            (r.wildcardSeason ? (1u << 8u) : 0u) |
            (r.target.remove ? (1u << 9u) : 0u) |
            (r.useConfigWorldspaces ? (1u << 10u) : 0u));
        hasher.UpdateU32(r.sourceFormId);
        hasher.UpdateU32(static_cast<std::uint32_t>(r.sourceEdidLower.size()));
        hasher.Update(r.sourceEdidLower);
        hasher.UpdateU32(r.target.targetFormId);
        hasher.UpdateU32(static_cast<std::uint32_t>(r.target.targetEditorId.size()));
        hasher.Update(r.target.targetEditorId);
        hasher.UpdateU32(static_cast<std::uint32_t>(r.includeWorldspacesLower.size()));
        for (const std::string& w : r.includeWorldspacesLower)
        {
            hasher.UpdateU32(static_cast<std::uint32_t>(w.size()));
            hasher.Update(w);
        }
        hasher.UpdateU32(static_cast<std::uint32_t>(r.excludeWorldspacesLower.size()));
        for (const std::string& w : r.excludeWorldspacesLower)
        {
            hasher.UpdateU32(static_cast<std::uint32_t>(w.size()));
            hasher.Update(w);
        }
    }
    return hasher.Finalize();
}

} // namespace streamlod
