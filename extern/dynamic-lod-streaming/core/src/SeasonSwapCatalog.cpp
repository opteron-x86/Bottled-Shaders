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

[[nodiscard]] std::string ToLowerAscii(std::string_view s)
{
    std::string out(s.size(), '\0');
    for (std::size_t i = 0u; i < s.size(); ++i)
    {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    }
    return out;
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

[[nodiscard]] bool IsSwapCategoryKeyword(std::string_view lowerToken) noexcept
{
    return lowerToken == "forms" ||
           lowerToken == "ltex" ||
           lowerToken == "landtextures" ||
           lowerToken == "trees" ||
           lowerToken == "statics" ||
           lowerToken == "objects" ||
           lowerToken == "references";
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
} // namespace

SeasonSwapCatalog SeasonSwapCatalog::LoadFromVfs(
    const VirtualFileSystem& vfs,
    std::span<const PluginSlot> loadOrder)
{
    SeasonSwapCatalog catalog;
    std::unordered_set<std::string> seen;
    std::vector<std::string> iniPaths;

    auto addUnique = [&](std::string p) {
        if (!p.empty() && seen.insert(p).second)
        {
            iniPaths.push_back(std::move(p));
        }
    };

    // 1. Standard top-level `Data\*_SEASONS.ini` files (fast non-recursive root scan).
    for (std::string& p : vfs.EnumerateRootFiles("_seasons.ini"))
    {
        addUnique(std::move(p));
    }

    // 2. Optional `Data\Seasons\*_SEASONS.ini` subdirectory.
    for (std::string& p : vfs.EnumerateFiles("seasons", "_seasons.ini"))
    {
        addUnique(std::move(p));
    }

    // 3. Explicit `po3_SeasonsOfSkyrim.ini` / `po3_Seasons.ini` paths (if present).
    static constexpr std::string_view kExplicitCandidates[] = {
        "po3_seasonsofskyrim.ini",
        "po3_seasons.ini",
        "skse\\plugins\\po3_seasonsofskyrim.ini",
    };
    for (const std::string_view candidate : kExplicitCandidates)
    {
        if (vfs.Exists(candidate))
        {
            addUnique(std::string(candidate));
        }
    }

    std::sort(iniPaths.begin(), iniPaths.end());

    for (const std::string& path : iniPaths)
    {
        const auto bytes = vfs.ReadFile(path);
        if (!bytes)
        {
            continue;
        }
        const std::string_view text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
        catalog.ParseIni(text, loadOrder);
        ++catalog.filesParsed_;
    }

    return catalog;
}

void SeasonSwapCatalog::ParseIni(
    std::string_view text,
    std::span<const PluginSlot> loadOrder)
{
    if (text.size() >= 3u &&
        static_cast<unsigned char>(text[0]) == 0xEFu &&
        static_cast<unsigned char>(text[1]) == 0xBBu &&
        static_cast<unsigned char>(text[2]) == 0xBFu)
    {
        text.remove_prefix(3u);
    }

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
    bool sectionWildcardSeason = false;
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
            sectionWildcardSeason = false;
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
                else if (IsSwapCategoryKeyword(lower))
                {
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
                sectionWildcardSeason = true;
            }
            continue;
        }

        if (!inSwapSection)
        {
            continue;
        }

        // Swap rules require at least one '|' delimiter (`Source|Target...`).
        // Key=Value INI settings lines inside season sections are safely ignored.
        if (line.find('|') == std::string_view::npos)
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
            else if (!IsSwapCategoryKeyword(extraLower))
            {
                AppendWorldspaceFilterList(extra, rule.includeWorldspacesLower, rule.excludeWorldspacesLower);
            }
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
    std::string_view worldspaceEdid) const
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

ContentHash SeasonSwapCatalog::ComputeFingerprint() const
{
    ContentHasher hasher;
    hasher.UpdateU32(0x53535750u); // 'SSWP'
    hasher.UpdateU32(1u);
    hasher.UpdateU64(static_cast<std::uint64_t>(rules_.size()));
    for (const Rule& r : rules_)
    {
        hasher.UpdateU32(
            static_cast<std::uint32_t>(r.season) |
            (r.wildcardSeason ? (1u << 8u) : 0u) |
            (r.target.remove ? (1u << 9u) : 0u));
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
