#include "streamlod/BosSwapCatalog.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <numbers>
#include <unordered_set>

#include "streamlod/BsaArchive.h"

namespace streamlod
{
namespace
{
constexpr float kDegToRad = std::numbers::pi_v<float> / 180.0f;

// Vanilla Skyrim invisible marker FormIDs commonly used by BOS remover mods to hide objects.
constexpr FormId kSkyrimXMarkerFormId = 0x0000003Bu;
constexpr FormId kSkyrimXMarkerHeadingFormId = 0x00000034u;

// TES4 REFR record flags relevant to BOS `flag(...)` / `flags(...)`.
constexpr std::uint32_t kTes4FlagDeleted = 0x00000020u;
constexpr std::uint32_t kTes4FlagInitiallyDisabled = 0x00000800u;

// References buried deep under the world (standard BOS removal idiom: posA(x,y,-30000.0)).
constexpr float kBuriedRemovalZThreshold = -20000.0f;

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

[[nodiscard]] bool StartsWithIgnoreCase(std::string_view text, std::string_view prefix) noexcept
{
    if (text.size() < prefix.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i)
    {
        const unsigned char a = static_cast<unsigned char>(text[i]);
        const unsigned char b = static_cast<unsigned char>(prefix[i]);
        const unsigned char la = (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a - 'A' + 'a') : a;
        const unsigned char lb = (b >= 'A' && b <= 'Z') ? static_cast<unsigned char>(b - 'A' + 'a') : b;
        if (la != lb)
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::vector<std::string_view> SplitTopLevel(std::string_view text, char delim)
{
    std::vector<std::string_view> parts;
    std::size_t start = 0u;
    int parenDepth = 0;
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        const char ch = text[i];
        if (ch == '(')
        {
            ++parenDepth;
        }
        else if (ch == ')' && parenDepth > 0)
        {
            --parenDepth;
        }
        else if (ch == delim && parenDepth == 0)
        {
            parts.push_back(text.substr(start, i - start));
            start = i + 1u;
        }
    }
    parts.push_back(text.substr(start));
    return parts;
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

[[nodiscard]] bool ParseFloat(std::string_view token, float& outVal) noexcept
{
    token = TrimAscii(token);
    if (token.empty())
    {
        return false;
    }
    // Strip trailing '%' for chance(50%) convenience
    if (token.back() == '%')
    {
        token.remove_suffix(1u);
        token = TrimAscii(token);
        if (token.empty())
        {
            return false;
        }
    }
    // Null-terminate in small stack buffer for locale-independent strtof fallback
    char buf[64];
    if (token.size() >= sizeof(buf))
    {
        return false;
    }
    for (std::size_t i = 0; i < token.size(); ++i)
    {
        buf[i] = token[i];
    }
    buf[token.size()] = '\0';
    char* endPtr = nullptr;
    const float v = std::strtof(buf, &endPtr);
    if (endPtr != buf + token.size() || !std::isfinite(v))
    {
        return false;
    }
    outVal = v;
    return true;
}

[[nodiscard]] bool ParseRange(std::string_view token, BosRange& outRange) noexcept
{
    token = TrimAscii(token);
    const std::size_t slash = token.find('/');
    if (slash == std::string_view::npos)
    {
        float v = 0.0f;
        if (!ParseFloat(token, v))
        {
            return false;
        }
        outRange.minVal = v;
        outRange.maxVal = v;
        return true;
    }

    float a = 0.0f;
    float b = 0.0f;
    if (!ParseFloat(token.substr(0, slash), a) || !ParseFloat(token.substr(slash + 1u), b))
    {
        return false;
    }
    outRange.minVal = std::min(a, b);
    outRange.maxVal = std::max(a, b);
    return true;
}

[[nodiscard]] bool ParseVec3Range(std::string_view args, std::array<BosRange, 3>& outVec) noexcept
{
    const auto comps = SplitTopLevel(args, ',');
    if (comps.size() != 3u)
    {
        return false;
    }
    for (std::size_t i = 0; i < 3u; ++i)
    {
        if (!ParseRange(comps[i], outVec[i]))
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool LooksLikeTransformOrFlagField(std::string_view field) noexcept
{
    field = TrimAscii(field);
    return StartsWithIgnoreCase(field, "posa(") ||
           StartsWithIgnoreCase(field, "posr(") ||
           StartsWithIgnoreCase(field, "rota(") ||
           StartsWithIgnoreCase(field, "rotr(") ||
           StartsWithIgnoreCase(field, "scale(") ||
           StartsWithIgnoreCase(field, "scalea(") ||
           StartsWithIgnoreCase(field, "scaler(") ||
           StartsWithIgnoreCase(field, "flag(") ||
           StartsWithIgnoreCase(field, "flags(") ||
           StartsWithIgnoreCase(field, "chance(") ||
           StartsWithIgnoreCase(field, "chancer(") ||
           StartsWithIgnoreCase(field, "chancec(") ||
           StartsWithIgnoreCase(field, "chances(");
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

[[nodiscard]] BosFormSpec ParseFormSpec(
    std::string_view rawToken,
    const std::unordered_map<std::string, const PluginSlot*>& pluginByLowerName)
{
    BosFormSpec spec{};
    const std::string_view tok = TrimAscii(rawToken);
    if (tok.empty())
    {
        return spec;
    }

    const std::string lower = BosSwapCatalog::ToLowerAscii(tok);
    if (lower == "none" || lower == "null")
    {
        spec.kind = BosFormSpec::Kind::None;
        return spec;
    }

    const std::size_t tilde = tok.find('~');
    if (tilde != std::string_view::npos)
    {
        const std::string_view hexPart = TrimAscii(tok.substr(0, tilde));
        const std::string_view plugPart = TrimAscii(tok.substr(tilde + 1u));
        std::uint32_t rawId = 0u;
        if (!ParseHexU32(hexPart, rawId) || plugPart.empty())
        {
            return spec;
        }
        const auto it = pluginByLowerName.find(BosSwapCatalog::ToLowerAscii(plugPart));
        if (it == pluginByLowerName.end() || !it->second)
        {
            return spec; // Plugin not in active load order -> safely ignore
        }
        spec.kind = BosFormSpec::Kind::FormId;
        spec.formId = ComposeRuntimeFormId(rawId, *it->second);
        return spec;
    }

    // Bare hex FormID (e.g. `0x3B` or `0x00012345`) defaults to Skyrim.esm if < 0x01000000
    // or full runtime FormID otherwise.
    if (tok.size() >= 3u && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X'))
    {
        std::uint32_t rawId = 0u;
        if (ParseHexU32(tok, rawId))
        {
            spec.kind = BosFormSpec::Kind::FormId;
            spec.formId = rawId;
            return spec;
        }
    }

    // Bare EditorID (e.g. `TreePineForest03`, `stump01`, `TreeTundraDriftWood02`)
    spec.kind = BosFormSpec::Kind::EditorId;
    spec.editorId = std::string(tok);
    spec.editorIdLower = lower;
    return spec;
}

void ParseTransformField(std::string_view field, BosTransformSpec& out)
{
    const auto tokens = SplitTopLevel(field, ',');
    for (std::string_view rawTok : tokens)
    {
        const std::string_view tok = TrimAscii(rawTok);
        if (tok.empty())
        {
            continue;
        }

        const std::size_t openParen = tok.find('(');
        const std::size_t closeParen = tok.rfind(')');
        if (openParen == std::string_view::npos || closeParen == std::string_view::npos || closeParen <= openParen)
        {
            // Bare numeric chance (BOS allows `|chance` or `|50` in the final pipe field)
            float bareChance = 0.0f;
            if (ParseFloat(tok, bareChance))
            {
                out.chancePercent = std::clamp(bareChance, 0.0f, 100.0f);
            }
            continue;
        }

        const std::string fn = BosSwapCatalog::ToLowerAscii(TrimAscii(tok.substr(0, openParen)));
        const std::string_view args = TrimAscii(tok.substr(openParen + 1u, closeParen - openParen - 1u));

        if (fn == "posa")
        {
            if (ParseVec3Range(args, out.posAbs))
            {
                out.hasPosAbs = true;
            }
        }
        else if (fn == "posr")
        {
            if (ParseVec3Range(args, out.posRel))
            {
                out.hasPosRel = true;
            }
        }
        else if (fn == "rota")
        {
            if (ParseVec3Range(args, out.rotAbsDeg))
            {
                out.hasRotAbs = true;
            }
        }
        else if (fn == "rotr")
        {
            if (ParseVec3Range(args, out.rotRelDeg))
            {
                out.hasRotRel = true;
            }
        }
        else if (fn == "scale" || fn == "scalea" || fn == "scaler")
        {
            if (ParseRange(args, out.scale))
            {
                out.hasScale = true;
            }
        }
        else if (fn == "flag" || fn == "flags")
        {
            const auto flagParts = SplitTopLevel(args, ',');
            for (std::string_view fp : flagParts)
            {
                fp = TrimAscii(fp);
                if (fp.empty())
                {
                    continue;
                }
                bool clear = false;
                if (fp.front() == '-')
                {
                    clear = true;
                    fp.remove_prefix(1u);
                }
                std::uint32_t mask = 0u;
                if (ParseHexU32(fp, mask))
                {
                    if (clear)
                    {
                        out.clearRecordFlags |= mask;
                    }
                    else
                    {
                        out.setRecordFlags |= mask;
                    }
                }
            }
        }
        else if (fn == "chance" || fn == "chancer" || fn == "chancec" || fn == "chances")
        {
            float pct = 100.0f;
            if (ParseFloat(args, pct))
            {
                out.chancePercent = std::clamp(pct, 0.0f, 100.0f);
            }
        }
    }
}

[[nodiscard]] std::uint64_t SplitMix64(std::uint64_t x) noexcept
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27u)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31u);
}

[[nodiscard]] float DeterministicUnitFloat(std::uint64_t seed) noexcept
{
    const std::uint64_t h = SplitMix64(seed);
    return static_cast<float>(h >> 40u) * (1.0f / 16777216.0f);
}

[[nodiscard]] float SampleRange(const BosRange& r, std::uint64_t seed) noexcept
{
    if (r.minVal == r.maxVal)
    {
        return r.minVal;
    }
    return r.minVal + (r.maxVal - r.minVal) * DeterministicUnitFloat(seed);
}

[[nodiscard]] bool SectionFiltersMatchWorldspace(
    const std::vector<std::string>& filters,
    WorldspaceId worldspaceId,
    std::string_view worldspaceEditorIdLower) noexcept
{
    if (filters.empty())
    {
        return true;
    }

    bool hasPositiveFilter = false;
    bool positiveMatched = false;

    for (const std::string& rawFilter : filters)
    {
        if (rawFilter.empty())
        {
            continue;
        }
        const bool negated = rawFilter.front() == '-';
        const std::string_view tok = negated ? std::string_view(rawFilter).substr(1u) : std::string_view(rawFilter);

        bool matchesWs = false;
        if (!worldspaceEditorIdLower.empty() && tok == worldspaceEditorIdLower)
        {
            matchesWs = true;
        }
        else if (tok.size() >= 3u && tok[0] == '0' && tok[1] == 'x')
        {
            std::uint32_t hexId = 0u;
            if (ParseHexU32(tok, hexId) && hexId == worldspaceId)
            {
                matchesWs = true;
            }
        }

        if (negated)
        {
            if (matchesWs)
            {
                return false;
            }
        }
        else
        {
            hasPositiveFilter = true;
            if (matchesWs)
            {
                positiveMatched = true;
            }
        }
    }

    return !hasPositiveFilter || positiveMatched;
}

[[nodiscard]] bool IsRemovalFormId(FormId id) noexcept
{
    return id == kInvalidFormId ||
           id == kSkyrimXMarkerFormId ||
           id == kSkyrimXMarkerHeadingFormId;
}

} // namespace

std::string BosSwapCatalog::ToLowerAscii(std::string_view s)
{
    std::string out(s);
    for (char& ch : out)
    {
        if (ch >= 'A' && ch <= 'Z')
        {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return out;
}

BosSwapCatalog BosSwapCatalog::LoadFromVfs(
    const VirtualFileSystem& vfs,
    std::span<const PluginSlot> loadOrder)
{
    BosSwapCatalog catalog;
    const std::vector<std::string> swapFiles = vfs.EnumerateRootFiles("_swap.ini");
    for (const std::string& path : swapFiles)
    {
        const auto bytes = vfs.ReadFile(path);
        if (!bytes || bytes->empty())
        {
            continue;
        }
        const std::string_view text(
            reinterpret_cast<const char*>(bytes->data()),
            bytes->size());
        catalog.ParseIniDocument(text, loadOrder);
    }
    return catalog;
}

void BosSwapCatalog::ParseIniDocument(
    std::string_view iniText,
    std::span<const PluginSlot> loadOrder)
{
    ++filesParsed_;

    // Strip optional UTF-8 BOM.
    if (iniText.size() >= 3u &&
        static_cast<unsigned char>(iniText[0]) == 0xEFu &&
        static_cast<unsigned char>(iniText[1]) == 0xBBu &&
        static_cast<unsigned char>(iniText[2]) == 0xBFu)
    {
        iniText.remove_prefix(3u);
    }

    std::unordered_map<std::string, const PluginSlot*> pluginByLowerName;
    pluginByLowerName.reserve(loadOrder.size());
    for (const PluginSlot& slot : loadOrder)
    {
        pluginByLowerName.emplace(ToLowerAscii(slot.name), &slot);
    }

    BosSectionKind currentSection = BosSectionKind::None;
    std::vector<std::string> currentFilters;

    std::size_t lineStart = 0u;
    while (lineStart < iniText.size())
    {
        std::size_t lineEnd = iniText.find('\n', lineStart);
        if (lineEnd == std::string_view::npos)
        {
            lineEnd = iniText.size();
        }
        std::string_view line = iniText.substr(lineStart, lineEnd - lineStart);
        lineStart = lineEnd + 1u;

        // Strip ';' comments
        const std::size_t commentPos = line.find(';');
        if (commentPos != std::string_view::npos)
        {
            line = line.substr(0, commentPos);
        }
        line = TrimAscii(line);
        if (line.empty())
        {
            continue;
        }

        // Section header `[References]`, `[Forms]`, `[Forms|filter1,filter2]`, `[Transforms]`
        if (line.front() == '[' && line.back() == ']')
        {
            const std::string_view header = TrimAscii(line.substr(1u, line.size() - 2u));
            const std::size_t pipe = header.find('|');
            const std::string secName = ToLowerAscii(TrimAscii(
                pipe == std::string_view::npos ? header : header.substr(0, pipe)));

            currentFilters.clear();
            if (secName == "forms")
            {
                currentSection = BosSectionKind::Forms;
            }
            else if (secName == "references")
            {
                currentSection = BosSectionKind::References;
            }
            else if (secName == "transforms")
            {
                currentSection = BosSectionKind::Transforms;
            }
            else
            {
                currentSection = BosSectionKind::None;
            }

            if (currentSection != BosSectionKind::None && pipe != std::string_view::npos)
            {
                const auto rawFilters = SplitTopLevel(header.substr(pipe + 1u), ',');
                for (std::string_view rf : rawFilters)
                {
                    const std::string_view trimmed = TrimAscii(rf);
                    if (!trimmed.empty())
                    {
                        currentFilters.push_back(ToLowerAscii(trimmed));
                    }
                }
            }
            continue;
        }

        if (currentSection == BosSectionKind::None)
        {
            continue;
        }

        const auto fields = SplitTopLevel(line, '|');
        if (fields.size() < 2u)
        {
            continue;
        }

        BosRule rule{};
        rule.section = currentSection;
        rule.source = ParseFormSpec(fields[0], pluginByLowerName);
        if (rule.source.kind != BosFormSpec::Kind::FormId &&
            rule.source.kind != BosFormSpec::Kind::EditorId)
        {
            continue;
        }

        rule.locationFilters = currentFilters;
        rule.order = static_cast<std::uint32_t>(rules_.size());

        std::size_t transformStartIdx = 1u;
        if (currentSection != BosSectionKind::Transforms &&
            !LooksLikeTransformOrFlagField(fields[1]))
        {
            // Field 1 is a comma-separated target form list.
            const auto targetTokens = SplitTopLevel(fields[1], ',');
            for (std::string_view tt : targetTokens)
            {
                BosFormSpec tSpec = ParseFormSpec(tt, pluginByLowerName);
                if (tSpec.kind != BosFormSpec::Kind::Invalid)
                {
                    rule.targets.push_back(std::move(tSpec));
                }
            }
            transformStartIdx = 2u;
        }

        for (std::size_t f = transformStartIdx; f < fields.size(); ++f)
        {
            ParseTransformField(fields[f], rule.transform);
        }

        // Skip degenerate no-op rules where neither targets nor transform/flags were parsed.
        const bool hasTransform =
            rule.transform.hasPosAbs || rule.transform.hasPosRel ||
            rule.transform.hasRotAbs || rule.transform.hasRotRel ||
            rule.transform.hasScale ||
            rule.transform.setRecordFlags != 0u || rule.transform.clearRecordFlags != 0u;
        if (rule.targets.empty() && !hasTransform)
        {
            continue;
        }

        rules_.push_back(std::move(rule));
    }
}

std::vector<std::string> BosSwapCatalog::CollectReferencedEditorIds() const
{
    std::unordered_set<std::string> seenLower;
    std::vector<std::string> out;

    const auto addSpec = [&](const BosFormSpec& spec) {
        if (spec.kind == BosFormSpec::Kind::EditorId && !spec.editorIdLower.empty())
        {
            if (seenLower.insert(spec.editorIdLower).second)
            {
                out.push_back(spec.editorId);
            }
        }
    };

    for (const BosRule& r : rules_)
    {
        addSpec(r.source);
        for (const BosFormSpec& t : r.targets)
        {
            addSpec(t);
        }
    }
    return out;
}

BosWorldspaceEvaluator BosSwapCatalog::BuildWorldspaceEvaluator(
    WorldspaceId worldspaceId,
    std::string_view worldspaceEditorId,
    const std::unordered_map<std::string, FormId>& editorIdToFormIdLower,
    std::span<const IndexedBaseModel> models) const
{
    BosWorldspaceEvaluator eval;

    eval.baseFormIdToModel_.reserve(models.size());
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(models.size()); ++i)
    {
        if (models[i].baseFormId != kInvalidFormId)
        {
            eval.baseFormIdToModel_.emplace(
                models[i].baseFormId,
                BosWorldspaceEvaluator::IndexedModelRef{ i, models[i].kind });
        }
    }

    const std::string wsEditorLower = ToLowerAscii(worldspaceEditorId);

    const auto resolveSpec = [&](const BosFormSpec& spec, bool& outIsExplicitNone) -> FormId {
        outIsExplicitNone = false;
        switch (spec.kind)
        {
        case BosFormSpec::Kind::FormId:
            return spec.formId;
        case BosFormSpec::Kind::None:
            outIsExplicitNone = true;
            return kInvalidFormId;
        case BosFormSpec::Kind::EditorId: {
            const auto it = editorIdToFormIdLower.find(spec.editorIdLower);
            return (it != editorIdToFormIdLower.end()) ? it->second : kInvalidFormId;
        }
        case BosFormSpec::Kind::Invalid:
        default:
            return kInvalidFormId;
        }
    };

    for (const BosRule& rule : rules_)
    {
        if (!SectionFiltersMatchWorldspace(rule.locationFilters, worldspaceId, wsEditorLower))
        {
            continue;
        }

        bool srcNone = false;
        const FormId srcId = resolveSpec(rule.source, srcNone);
        if (srcId == kInvalidFormId)
        {
            continue;
        }

        BosWorldspaceEvaluator::CompiledRule cr{};
        cr.transform = rule.transform;
        cr.order = rule.order;
        cr.hasAnyTarget = !rule.targets.empty();

        for (const BosFormSpec& t : rule.targets)
        {
            bool isNone = false;
            const FormId targetId = resolveSpec(t, isNone);
            if (isNone)
            {
                cr.hasExplicitNoneTarget = true;
                cr.resolvedTargets.push_back(kInvalidFormId);
            }
            else if (targetId != kInvalidFormId)
            {
                cr.resolvedTargets.push_back(targetId);
            }
        }

        // If the rule had targets specified, skip it ONLY if none of its targets resolved AND
        // it has no transform/flag changes (e.g. optional patch for an uninstalled mod).
        const bool hasTransform =
            cr.transform.hasPosAbs || cr.transform.hasPosRel ||
            cr.transform.hasRotAbs || cr.transform.hasRotRel ||
            cr.transform.hasScale ||
            cr.transform.setRecordFlags != 0u || cr.transform.clearRecordFlags != 0u;
        if (cr.hasAnyTarget && cr.resolvedTargets.empty() && !hasTransform)
        {
            continue;
        }

        switch (rule.section)
        {
        case BosSectionKind::Forms:
            eval.formRules_[srcId].push_back(std::move(cr));
            break;
        case BosSectionKind::References:
            eval.refRules_[srcId].push_back(std::move(cr));
            break;
        case BosSectionKind::Transforms:
            eval.transformRules_[srcId].push_back(std::move(cr));
            break;
        case BosSectionKind::None:
        default:
            break;
        }
    }

    return eval;
}

BosPlacementOutcome BosWorldspaceEvaluator::Apply(
    WorldPlacement& placement,
    FormId origBaseFormId,
    BosApplyStats* stats) const noexcept
{
    bool anySwappedModel = false;
    bool anyTransformed = false;
    bool removed = false;

    const auto origIt = baseFormIdToModel_.find(origBaseFormId);
    const bool origIsTree = (origIt == baseFormIdToModel_.end())
        ? true
        : (origIt->second.kind == BaseFormKind::Tree);

    const auto applyRuleList = [&](const std::vector<CompiledRule>& rules, bool allowSwap) {
        for (const CompiledRule& r : rules)
        {
            const std::uint64_t ruleSeed =
                (static_cast<std::uint64_t>(placement.refFormId) << 32u) ^
                (static_cast<std::uint64_t>(r.order) * 0x9E3779B9u + 0x517CC1B7u);

            if (r.transform.chancePercent < 100.0f)
            {
                if (r.transform.chancePercent <= 0.0f)
                {
                    continue;
                }
                const float roll = DeterministicUnitFloat(ruleSeed) * 100.0f;
                if (roll >= r.transform.chancePercent)
                {
                    continue;
                }
            }

            if (allowSwap && !r.resolvedTargets.empty())
            {
                const std::size_t pickIdx = (r.resolvedTargets.size() == 1u)
                    ? 0u
                    : static_cast<std::size_t>(SplitMix64(ruleSeed ^ 0xA5A5A5A5ull) % r.resolvedTargets.size());
                const FormId chosenId = r.resolvedTargets[pickIdx];

                if (IsRemovalFormId(chosenId))
                {
                    removed = true;
                }
                else
                {
                    const auto modelIt = baseFormIdToModel_.find(chosenId);
                    const bool targetCompatible =
                        (modelIt != baseFormIdToModel_.end()) &&
                        ((modelIt->second.kind == BaseFormKind::Tree) == origIsTree);
                    if (!targetCompatible)
                    {
                        // Swapped to an unindexed form or a form belonging to a different LOD pipeline
                        // (e.g. tree swapped to non-tree stump, or static swapped to invisible/small form)
                        // -> hide from this pipeline so no ghost geometry remains.
                        removed = true;
                    }
                    else
                    {
                        removed = false;
                        if (placement.modelIndex != modelIt->second.modelIndex)
                        {
                            placement.modelIndex = modelIt->second.modelIndex;
                            anySwappedModel = true;
                        }
                    }
                }
            }

            const BosTransformSpec& tr = r.transform;
            if (tr.setRecordFlags != 0u)
            {
                if ((tr.setRecordFlags & kTes4FlagDeleted) != 0u)
                {
                    placement.flags |= static_cast<std::uint16_t>(PlacementFlags::Deleted);
                    removed = true;
                }
                if ((tr.setRecordFlags & kTes4FlagInitiallyDisabled) != 0u)
                {
                    placement.flags |= static_cast<std::uint16_t>(PlacementFlags::InitiallyDisabled);
                    if (placement.enableParentFormId == kInvalidFormId)
                    {
                        removed = true;
                    }
                }
            }
            if (tr.clearRecordFlags != 0u)
            {
                if ((tr.clearRecordFlags & kTes4FlagInitiallyDisabled) != 0u)
                {
                    placement.flags &= static_cast<std::uint16_t>(~static_cast<std::uint16_t>(PlacementFlags::InitiallyDisabled));
                }
            }

            if (tr.hasPosAbs)
            {
                placement.position.x = SampleRange(tr.posAbs[0], ruleSeed ^ 1ull);
                placement.position.y = SampleRange(tr.posAbs[1], ruleSeed ^ 2ull);
                placement.position.z = SampleRange(tr.posAbs[2], ruleSeed ^ 3ull);
                placement.cell = WorldToCell(placement.position.x, placement.position.y);
                anyTransformed = true;
                if (placement.position.z < kBuriedRemovalZThreshold)
                {
                    removed = true;
                }
            }
            if (tr.hasPosRel)
            {
                placement.position.x += SampleRange(tr.posRel[0], ruleSeed ^ 4ull);
                placement.position.y += SampleRange(tr.posRel[1], ruleSeed ^ 5ull);
                placement.position.z += SampleRange(tr.posRel[2], ruleSeed ^ 6ull);
                placement.cell = WorldToCell(placement.position.x, placement.position.y);
                anyTransformed = true;
                if (placement.position.z < kBuriedRemovalZThreshold)
                {
                    removed = true;
                }
            }
            if (tr.hasRotAbs)
            {
                placement.rotation.x = SampleRange(tr.rotAbsDeg[0], ruleSeed ^ 7ull) * kDegToRad;
                placement.rotation.y = SampleRange(tr.rotAbsDeg[1], ruleSeed ^ 8ull) * kDegToRad;
                placement.rotation.z = SampleRange(tr.rotAbsDeg[2], ruleSeed ^ 9ull) * kDegToRad;
                anyTransformed = true;
            }
            if (tr.hasRotRel)
            {
                placement.rotation.x += SampleRange(tr.rotRelDeg[0], ruleSeed ^ 10ull) * kDegToRad;
                placement.rotation.y += SampleRange(tr.rotRelDeg[1], ruleSeed ^ 11ull) * kDegToRad;
                placement.rotation.z += SampleRange(tr.rotRelDeg[2], ruleSeed ^ 12ull) * kDegToRad;
                anyTransformed = true;
            }
            if (tr.hasScale)
            {
                placement.scale = std::max(0.01f, SampleRange(tr.scale, ruleSeed ^ 13ull));
                anyTransformed = true;
            }
        }
    };

    // 1. Base-form [Forms] rules
    if (const auto it = formRules_.find(origBaseFormId); it != formRules_.end())
    {
        applyRuleList(it->second, true);
    }

    // 2. Per-reference [References] rules (highest swap precedence, matching BOS)
    if (const auto it = refRules_.find(placement.refFormId); it != refRules_.end())
    {
        applyRuleList(it->second, true);
    }

    // 3. [Transforms] rules (by base form first, then by specific reference)
    if (const auto it = transformRules_.find(origBaseFormId); it != transformRules_.end())
    {
        applyRuleList(it->second, false);
    }
    if (const auto it = transformRules_.find(placement.refFormId); it != transformRules_.end())
    {
        applyRuleList(it->second, false);
    }

    if (removed)
    {
        placement.flags |= static_cast<std::uint16_t>(PlacementFlags::Deleted);
        if (stats)
        {
            ++stats->removedCount;
        }
        return BosPlacementOutcome::Removed;
    }

    if (anySwappedModel || anyTransformed)
    {
        if (stats)
        {
            if (anySwappedModel)
            {
                ++stats->swappedModelCount;
            }
            if (anyTransformed)
            {
                ++stats->transformedCount;
            }
        }
        return BosPlacementOutcome::Modified;
    }

    return BosPlacementOutcome::Unchanged;
}

void BosWorldspaceEvaluator::ApplyToStaticPlacements(
    std::vector<WorldPlacement>& placements,
    std::span<const IndexedBaseModel> models,
    BosApplyStats* stats,
    bool eraseRemoved) const
{
    if (Empty() || placements.empty())
    {
        return;
    }

    std::size_t writeIdx = 0u;
    for (std::size_t i = 0; i < placements.size(); ++i)
    {
        WorldPlacement& pl = placements[i];
        if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::Deleted)) != 0u)
        {
            if (!eraseRemoved)
            {
                if (writeIdx != i) placements[writeIdx] = pl;
                ++writeIdx;
            }
            continue;
        }

        const FormId origBaseId =
            (pl.modelIndex < models.size()) ? models[pl.modelIndex].baseFormId : kInvalidFormId;
        const BosPlacementOutcome outcome = Apply(pl, origBaseId, stats);
        if (eraseRemoved && outcome == BosPlacementOutcome::Removed)
        {
            continue;
        }
        if (writeIdx != i)
        {
            placements[writeIdx] = pl;
        }
        ++writeIdx;
    }

    if (eraseRemoved)
    {
        placements.resize(writeIdx);
    }
}

} // namespace streamlod
