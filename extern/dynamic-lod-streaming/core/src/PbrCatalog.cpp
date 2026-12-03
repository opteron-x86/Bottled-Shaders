#include "streamlod/PbrCatalog.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <variant>

#include "streamlod/BsaArchive.h"

namespace streamlod
{
namespace
{
// ---------------------------------------------------------------------------
// Compact, zero-dependency JSON parser supporting comments & trailing commas
// ---------------------------------------------------------------------------
struct JsonValue;
using JsonObject = std::vector<std::pair<std::string, JsonValue>>;
using JsonArray = std::vector<JsonValue>;

struct JsonValue
{
    std::variant<std::monostate, bool, double, std::string, JsonArray, JsonObject> data;

    [[nodiscard]] bool IsObject() const noexcept { return std::holds_alternative<JsonObject>(data); }
    [[nodiscard]] bool IsArray() const noexcept { return std::holds_alternative<JsonArray>(data); }
    [[nodiscard]] bool IsString() const noexcept { return std::holds_alternative<std::string>(data); }
    [[nodiscard]] bool IsNumber() const noexcept { return std::holds_alternative<double>(data); }
    [[nodiscard]] bool IsBool() const noexcept { return std::holds_alternative<bool>(data); }
};

class JsonParser
{
public:
    explicit JsonParser(std::string_view src) noexcept
        : src_(src)
    {
    }

    [[nodiscard]] std::optional<JsonValue> Parse(int depth = 0)
    {
        if (depth > 32)
        {
            return std::nullopt;
        }
        SkipWsAndComments();
        if (pos_ >= src_.size())
        {
            return std::nullopt;
        }
        const char ch = src_[pos_];
        if (ch == '{') return ParseObject(depth + 1);
        if (ch == '[') return ParseArray(depth + 1);
        if (ch == '"')
        {
            auto s = ParseString();
            if (!s) return std::nullopt;
            return JsonValue{ std::move(*s) };
        }
        if (ch == 't' && src_.substr(pos_, 4u) == "true")
        {
            pos_ += 4u;
            return JsonValue{ true };
        }
        if (ch == 'f' && src_.substr(pos_, 5u) == "false")
        {
            pos_ += 5u;
            return JsonValue{ false };
        }
        if (ch == 'n' && src_.substr(pos_, 4u) == "null")
        {
            pos_ += 4u;
            return JsonValue{ std::monostate{} };
        }
        if (ch == '-' || ch == '+' || (ch >= '0' && ch <= '9'))
        {
            return ParseNumber();
        }
        return std::nullopt;
    }

private:
    void SkipWsAndComments() noexcept
    {
        while (pos_ < src_.size())
        {
            const unsigned char c = static_cast<unsigned char>(src_[pos_]);
            if (std::isspace(c))
            {
                ++pos_;
                continue;
            }
            if (c == '/' && pos_ + 1u < src_.size())
            {
                if (src_[pos_ + 1u] == '/')
                {
                    pos_ += 2u;
                    while (pos_ < src_.size() && src_[pos_] != '\n')
                    {
                        ++pos_;
                    }
                    continue;
                }
                if (src_[pos_ + 1u] == '*')
                {
                    pos_ += 2u;
                    while (pos_ + 1u < src_.size() &&
                           !(src_[pos_] == '*' && src_[pos_ + 1u] == '/'))
                    {
                        ++pos_;
                    }
                    pos_ = std::min(src_.size(), pos_ + 2u);
                    continue;
                }
            }
            break;
        }
    }

    [[nodiscard]] std::optional<std::string> ParseString()
    {
        if (pos_ >= src_.size() || src_[pos_] != '"')
        {
            return std::nullopt;
        }
        ++pos_;
        std::string out;
        while (pos_ < src_.size())
        {
            const char c = src_[pos_++];
            if (c == '"')
            {
                return out;
            }
            if (c == '\\')
            {
                if (pos_ >= src_.size())
                {
                    return std::nullopt;
                }
                const char esc = src_[pos_++];
                switch (esc)
                {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u':
                    if (pos_ + 4u > src_.size()) return std::nullopt;
                    pos_ += 4u;
                    out.push_back('?');
                    break;
                default:
                    out.push_back(esc);
                    break;
                }
            }
            else
            {
                out.push_back(c);
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<JsonValue> ParseNumber()
    {
        const std::size_t start = pos_;
        if (pos_ < src_.size() && (src_[pos_] == '-' || src_[pos_] == '+')) ++pos_;
        while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
        if (pos_ < src_.size() && src_[pos_] == '.')
        {
            ++pos_;
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E'))
        {
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '-' || src_[pos_] == '+')) ++pos_;
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
        }

        const std::string numStr(src_.substr(start, pos_ - start));
        char* endPtr = nullptr;
        const double val = std::strtod(numStr.c_str(), &endPtr);
        if (endPtr == numStr.c_str() || !std::isfinite(val))
        {
            return std::nullopt;
        }
        return JsonValue{ val };
    }

    [[nodiscard]] std::optional<JsonValue> ParseArray(int depth)
    {
        ++pos_; // '['
        JsonArray arr;
        while (true)
        {
            SkipWsAndComments();
            if (pos_ >= src_.size()) return std::nullopt;
            if (src_[pos_] == ']')
            {
                ++pos_;
                return JsonValue{ std::move(arr) };
            }
            auto elem = Parse(depth);
            if (!elem) return std::nullopt;
            arr.push_back(std::move(*elem));
            SkipWsAndComments();
            if (pos_ < src_.size() && src_[pos_] == ',')
            {
                ++pos_;
                continue;
            }
            if (pos_ < src_.size() && src_[pos_] == ']')
            {
                ++pos_;
                return JsonValue{ std::move(arr) };
            }
            return std::nullopt;
        }
    }

    [[nodiscard]] std::optional<JsonValue> ParseObject(int depth)
    {
        ++pos_; // '{'
        JsonObject obj;
        while (true)
        {
            SkipWsAndComments();
            if (pos_ >= src_.size()) return std::nullopt;
            if (src_[pos_] == '}')
            {
                ++pos_;
                return JsonValue{ std::move(obj) };
            }
            auto key = ParseString();
            if (!key) return std::nullopt;
            SkipWsAndComments();
            if (pos_ >= src_.size() || src_[pos_] != ':') return std::nullopt;
            ++pos_;
            auto val = Parse(depth);
            if (!val) return std::nullopt;
            obj.emplace_back(std::move(*key), std::move(*val));
            SkipWsAndComments();
            if (pos_ < src_.size() && src_[pos_] == ',')
            {
                ++pos_;
                continue;
            }
            if (pos_ < src_.size() && src_[pos_] == '}')
            {
                ++pos_;
                return JsonValue{ std::move(obj) };
            }
            return std::nullopt;
        }
    }

    std::string_view src_;
    std::size_t pos_ = 0u;
};

[[nodiscard]] bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size()) return false;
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

[[nodiscard]] const JsonValue* FindProp(const JsonObject& obj, std::string_view name) noexcept
{
    for (const auto& [k, v] : obj)
    {
        if (EqualsIgnoreCase(k, name))
        {
            return &v;
        }
    }
    return nullptr;
}

[[nodiscard]] std::optional<bool> TryBool(const JsonObject& obj, std::string_view name) noexcept
{
    const JsonValue* v = FindProp(obj, name);
    if (v && v->IsBool()) return std::get<bool>(v->data);
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string_view> TryString(const JsonObject& obj, std::string_view name) noexcept
{
    const JsonValue* v = FindProp(obj, name);
    if (v && v->IsString()) return std::get<std::string>(v->data);
    return std::nullopt;
}

[[nodiscard]] std::optional<float> TryFloat(const JsonObject& obj, std::string_view name) noexcept
{
    const JsonValue* v = FindProp(obj, name);
    if (v && v->IsNumber())
    {
        const float f = static_cast<float>(std::get<double>(v->data));
        if (std::isfinite(f)) return f;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::array<float, 3>> TryColorScale(const JsonObject& obj) noexcept
{
    const JsonValue* v = FindProp(obj, "base_color_scale");
    if (!v) v = FindProp(obj, "color_scale");
    if (!v) return std::nullopt;

    if (v->IsNumber())
    {
        const float s = std::clamp(static_cast<float>(std::get<double>(v->data)), 0.0f, 4.0f);
        return std::array<float, 3>{ s, s, s };
    }
    if (v->IsArray())
    {
        const auto& arr = std::get<JsonArray>(v->data);
        if (arr.size() >= 3u && arr[0].IsNumber() && arr[1].IsNumber() && arr[2].IsNumber())
        {
            return std::array<float, 3>{
                std::clamp(static_cast<float>(std::get<double>(arr[0].data)), 0.0f, 4.0f),
                std::clamp(static_cast<float>(std::get<double>(arr[1].data)), 0.0f, 4.0f),
                std::clamp(static_cast<float>(std::get<double>(arr[2].data)), 0.0f, 4.0f)
            };
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::string NormalizeMatchToken(std::string_view raw)
{
    std::string p = NormalizeVfsPath(raw);
    constexpr std::string_view kTextures = "textures\\";
    if (p.size() > kTextures.size() && std::string_view(p).substr(0, kTextures.size()) == kTextures)
    {
        p.erase(0, kTextures.size());
    }
    constexpr std::string_view kPbr = "pbr\\";
    if (p.size() > kPbr.size() && std::string_view(p).substr(0, kPbr.size()) == kPbr)
    {
        p.erase(0, kPbr.size());
    }
    constexpr std::string_view kDds = ".dds";
    if (p.size() > kDds.size() &&
        std::string_view(p).substr(p.size() - kDds.size()) == kDds)
    {
        p.erase(p.size() - kDds.size());
    }
    return p;
}

[[nodiscard]] std::string NormalizePbrTexturePath(std::string_view raw)
{
    std::string p = NormalizeVfsPath(raw);
    if (p.empty())
    {
        return {};
    }
    constexpr std::string_view kTextures = "textures\\";
    if (p.size() < kTextures.size() || std::string_view(p).substr(0, kTextures.size()) != kTextures)
    {
        p.insert(0, kTextures);
    }
    constexpr std::string_view kDds = ".dds";
    if (p.size() < kDds.size() || std::string_view(p).substr(p.size() - kDds.size()) != kDds)
    {
        p.append(kDds);
    }
    return p;
}

[[nodiscard]] int ComputeMatchRank(std::string_view normDiffuse, std::string_view token) noexcept
{
    if (normDiffuse == token)
    {
        return 2;
    }
    if (normDiffuse.size() > token.size() &&
        normDiffuse.substr(normDiffuse.size() - token.size()) == token &&
        normDiffuse[normDiffuse.size() - token.size() - 1u] == '\\')
    {
        return 2;
    }
    if (normDiffuse.size() >= token.size() && normDiffuse.substr(0, token.size()) == token)
    {
        return 1;
    }
    const std::size_t found = normDiffuse.find(token);
    if (found != std::string_view::npos && found > 0u && normDiffuse[found - 1u] == '\\')
    {
        return 1;
    }
    return 0;
}

[[nodiscard]] bool EndsWithIgnoreCase(std::string_view s, std::string_view suffix) noexcept
{
    if (s.size() < suffix.size()) return false;
    return EqualsIgnoreCase(s.substr(s.size() - suffix.size()), suffix);
}

struct JsonPathContext
{
    std::string relDir;
    bool isPbrNifPatcher = false;
    const VirtualFileSystem* vfs = nullptr;
};

[[nodiscard]] JsonPathContext MakeJsonPathContext(
    std::string_view vfsJsonPath,
    const VirtualFileSystem* vfs)
{
    JsonPathContext ctx{};
    ctx.vfs = vfs;
    if (vfsJsonPath.empty())
    {
        return ctx;
    }

    const std::string norm = NormalizeVfsPath(vfsJsonPath);
    std::string_view rest = norm;
    constexpr std::string_view kPbrNifPatcher = "pbrnifpatcher\\";
    constexpr std::string_view kPbrJsons = "pbrjsons\\";
    if (rest.starts_with(kPbrNifPatcher))
    {
        rest.remove_prefix(kPbrNifPatcher.size());
        ctx.isPbrNifPatcher = true;
    }
    else if (rest.starts_with(kPbrJsons))
    {
        rest.remove_prefix(kPbrJsons.size());
    }

    const std::size_t lastSlash = rest.rfind('\\');
    if (lastSlash != std::string_view::npos)
    {
        ctx.relDir.assign(rest.substr(0, lastSlash));
    }
    return ctx;
}

void AppendUniqueCandidate(std::vector<std::string>& out, std::string base)
{
    if (base.empty())
    {
        return;
    }
    if (std::find(out.begin(), out.end(), base) == out.end())
    {
        out.push_back(std::move(base));
    }
}

void AppendCandidateWithDiffuseSuffixStrip(std::vector<std::string>& out, const std::string& base)
{
    if (base.empty())
    {
        return;
    }
    AppendUniqueCandidate(out, base);
    if (base.size() > 2u &&
        base.ends_with("_d") &&
        base[base.size() - 3u] != '\\')
    {
        AppendUniqueCandidate(out, base.substr(0, base.size() - 2u));
    }
}

void ResolveVfsPbrTexturePaths(
    const JsonObject& obj,
    const JsonObject* defaults,
    const JsonPathContext& ctx,
    const std::string& rawMatchToken,
    TruePbrRule& rule,
    bool& outHasExplicitPath)
{
    auto pathOpt = TryString(obj, "path");
    if ((!pathOpt || pathOpt->empty()) && defaults)
    {
        pathOpt = TryString(*defaults, "path");
    }
    outHasExplicitPath = pathOpt.has_value() && !pathOpt->empty();

    if (!ctx.vfs)
    {
        return;
    }

    auto renameOpt = TryString(obj, "rename");
    const std::string renameToken = (renameOpt && !renameOpt->empty())
        ? NormalizeMatchToken(*renameOpt)
        : std::string{};

    const std::size_t tokenSlash = rawMatchToken.rfind('\\');
    const std::string_view tokenLeaf = (tokenSlash == std::string_view::npos)
        ? std::string_view(rawMatchToken)
        : std::string_view(rawMatchToken).substr(tokenSlash + 1u);

    std::vector<std::string> candidates;
    candidates.reserve(4u);

    constexpr std::string_view kTexPbr = "textures\\pbr\\";
    if (outHasExplicitPath)
    {
        const std::string normPath = NormalizeMatchToken(*pathOpt);
        if (!normPath.empty())
        {
            const std::string_view leaf = (!renameToken.empty() && renameToken.find('\\') == std::string::npos)
                ? std::string_view(renameToken)
                : tokenLeaf;
            std::string fileCand(kTexPbr);
            fileCand.append(normPath);

            std::string dirCand;
            if (!leaf.empty())
            {
                dirCand.reserve(kTexPbr.size() + normPath.size() + 1u + leaf.size());
                dirCand.append(kTexPbr);
                dirCand.append(normPath);
                dirCand.push_back('\\');
                dirCand.append(leaf);
            }

            const bool explicitDds = EndsWithIgnoreCase(*pathOpt, ".dds");
            const bool endsWithLeaf = !leaf.empty() &&
                (normPath == leaf ||
                 (normPath.size() > leaf.size() &&
                  normPath.ends_with(leaf) &&
                  normPath[normPath.size() - leaf.size() - 1u] == '\\'));

            if (explicitDds || endsWithLeaf)
            {
                AppendCandidateWithDiffuseSuffixStrip(candidates, fileCand);
                AppendCandidateWithDiffuseSuffixStrip(candidates, dirCand);
            }
            else
            {
                AppendCandidateWithDiffuseSuffixStrip(candidates, dirCand);
                AppendCandidateWithDiffuseSuffixStrip(candidates, fileCand);
            }
        }
    }
    else
    {
        if (!renameToken.empty())
        {
            if (renameToken.find('\\') != std::string::npos)
            {
                AppendCandidateWithDiffuseSuffixStrip(candidates, std::string(kTexPbr) + renameToken);
            }
            else if (!ctx.relDir.empty())
            {
                AppendCandidateWithDiffuseSuffixStrip(
                    candidates, std::string(kTexPbr) + ctx.relDir + "\\" + renameToken);
            }
            else if (tokenSlash != std::string::npos)
            {
                AppendCandidateWithDiffuseSuffixStrip(
                    candidates, std::string(kTexPbr) + rawMatchToken.substr(0, tokenSlash + 1u) + renameToken);
            }
            else
            {
                AppendCandidateWithDiffuseSuffixStrip(candidates, std::string(kTexPbr) + renameToken);
            }
        }

        if (rawMatchToken.find('\\') != std::string::npos)
        {
            AppendCandidateWithDiffuseSuffixStrip(candidates, std::string(kTexPbr) + rawMatchToken);
        }
        else if (!ctx.relDir.empty())
        {
            AppendCandidateWithDiffuseSuffixStrip(
                candidates, std::string(kTexPbr) + ctx.relDir + "\\" + rawMatchToken);
        }
        else
        {
            AppendCandidateWithDiffuseSuffixStrip(candidates, std::string(kTexPbr) + rawMatchToken);
        }
    }

    if (candidates.empty())
    {
        return;
    }

    // Resolve diffuse first; only populate rule.diffusePath when the target DDS actually exists in VFS.
    std::string matchedBase;
    for (const std::string& base : candidates)
    {
        std::string diffCand = base + ".dds";
        if (ctx.vfs->Exists(diffCand))
        {
            rule.diffusePath = std::move(diffCand);
            matchedBase = base;
            break;
        }
    }

    const auto probeSuffixed = [&](std::string_view suffix) -> std::string {
        if (!matchedBase.empty())
        {
            std::string direct = matchedBase + std::string(suffix);
            if (ctx.vfs->Exists(direct))
            {
                return direct;
            }
            if (matchedBase.size() > 2u &&
                matchedBase.ends_with("_d") &&
                matchedBase[matchedBase.size() - 3u] != '\\')
            {
                std::string stripped = matchedBase.substr(0, matchedBase.size() - 2u) + std::string(suffix);
                if (ctx.vfs->Exists(stripped))
                {
                    return stripped;
                }
            }
        }
        for (const std::string& base : candidates)
        {
            std::string cand = base + std::string(suffix);
            if (ctx.vfs->Exists(cand))
            {
                return cand;
            }
        }
        return {};
    };

    if (rule.normalPath.empty())
    {
        rule.normalPath = probeSuffixed("_n.dds");
    }
    if (rule.rmaosPath.empty())
    {
        rule.rmaosPath = probeSuffixed("_rmaos.dds");
    }
}

void TryExtractRule(
    const JsonObject& obj,
    const JsonObject* defaults,
    const JsonPathContext* pathCtx,
    std::vector<TruePbrRule>& outRules)
{
    if (TryBool(obj, "delete") == true || TryBool(obj, "pbr") == false)
    {
        return;
    }

    auto matchOpt = TryString(obj, "match_diffuse");
    if (!matchOpt) matchOpt = TryString(obj, "texture");
    if (!matchOpt) matchOpt = TryString(obj, "diffuse");
    if (!matchOpt || matchOpt->empty())
    {
        return;
    }

    std::string matchToken = NormalizeMatchToken(*matchOpt);
    if (matchToken.empty())
    {
        return;
    }

    TruePbrRule rule{};
    rule.matchDiffuse = matchToken;

    if (auto cs = TryColorScale(obj))
    {
        rule.colorScale = *cs;
    }
    else if (defaults)
    {
        if (auto dcs = TryColorScale(*defaults))
        {
            rule.colorScale = *dcs;
        }
    }

    const auto lookupFloat = [&](std::string_view a, std::string_view b, float fallback) -> float {
        if (auto f = TryFloat(obj, a)) return *f;
        if (auto f = TryFloat(obj, b)) return *f;
        if (defaults)
        {
            if (auto f = TryFloat(*defaults, a)) return *f;
            if (auto f = TryFloat(*defaults, b)) return *f;
        }
        return fallback;
    };

    rule.roughnessScale = std::clamp(lookupFloat("roughness_scale", "roughnessScale", 1.0f), 0.0f, 4.0f);
    rule.roughnessOffset = std::clamp(lookupFloat("roughness_offset", "roughnessOffset", 0.0f), -1.0f, 1.0f);
    rule.specularLevel = std::clamp(lookupFloat("specular_level", "specularLevel", 0.04f), 0.0f, 1.0f);

    if (auto n = TryString(obj, "slot2"); n && !n->empty())
    {
        rule.normalPath = NormalizePbrTexturePath(*n);
    }
    else if (auto n2 = TryString(obj, "normal"); n2 && !n2->empty())
    {
        rule.normalPath = NormalizePbrTexturePath(*n2);
    }

    if (auto r = TryString(obj, "slot6"); r && !r->empty())
    {
        rule.rmaosPath = NormalizePbrTexturePath(*r);
    }
    else if (auto r2 = TryString(obj, "rmaos"); r2 && !r2->empty())
    {
        rule.rmaosPath = NormalizePbrTexturePath(*r2);
    }

    if (pathCtx)
    {
        bool hasExplicitPath = false;
        ResolveVfsPbrTexturePaths(obj, defaults, *pathCtx, matchToken, rule, hasExplicitPath);

        // In PBRNifPatcher\<subdir>\<file>.json, unqualified texture stems (e.g. "bark01",
        // "ivy", "mountainslab02") are scoped to `<subdir>` matching Skyrim's `textures\<subdir>\`
        // hierarchy, preventing collisions between identically named textures in different folders.
        if (pathCtx->isPbrNifPatcher &&
            !pathCtx->relDir.empty() &&
            !hasExplicitPath &&
            rule.matchDiffuse.find('\\') == std::string::npos)
        {
            rule.matchDiffuse = pathCtx->relDir + "\\" + rule.matchDiffuse;
        }
    }

    outRules.push_back(std::move(rule));
}
} // namespace

TruePbrCatalog TruePbrCatalog::LoadFromVfs(const VirtualFileSystem& vfs)
{
    TruePbrCatalog catalog;
    static constexpr std::string_view kRoots[] = { "pbrnifpatcher", "pbrjsons" };

    for (const std::string_view root : kRoots)
    {
        const auto paths = vfs.EnumerateFiles(root, ".json");
        for (const std::string& path : paths)
        {
            const auto bytes = vfs.ReadFile(path);
            if (!bytes || bytes->empty())
            {
                continue;
            }
            const std::string_view text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
            catalog.ParseJsonDocument(text, path, &vfs);
        }
    }
    return catalog;
}

void TruePbrCatalog::ParseJsonDocument(std::string_view jsonText)
{
    ParseJsonDocument(jsonText, {}, nullptr);
}

void TruePbrCatalog::ParseJsonDocument(
    std::string_view jsonText,
    std::string_view vfsJsonPath,
    const VirtualFileSystem* vfs)
{
    // Strip UTF-8 BOM if present
    if (jsonText.size() >= 3u &&
        static_cast<unsigned char>(jsonText[0]) == 0xEFu &&
        static_cast<unsigned char>(jsonText[1]) == 0xBBu &&
        static_cast<unsigned char>(jsonText[2]) == 0xBFu)
    {
        jsonText.remove_prefix(3u);
    }

    JsonParser parser(jsonText);
    const auto rootOpt = parser.Parse();
    if (!rootOpt)
    {
        return;
    }

    const JsonPathContext pathCtx = MakeJsonPathContext(vfsJsonPath, vfs);
    const JsonPathContext* ctxPtr = (!vfsJsonPath.empty() || vfs != nullptr) ? &pathCtx : nullptr;

    ++filesParsed_;
    if (rootOpt->IsArray())
    {
        for (const JsonValue& elem : std::get<JsonArray>(rootOpt->data))
        {
            if (elem.IsObject())
            {
                TryExtractRule(std::get<JsonObject>(elem.data), nullptr, ctxPtr, rules_);
            }
        }
    }
    else if (rootOpt->IsObject())
    {
        const auto& rootObj = std::get<JsonObject>(rootOpt->data);
        if (const JsonValue* entries = FindProp(rootObj, "entries"); entries && entries->IsArray())
        {
            const JsonObject* defaults = nullptr;
            if (const JsonValue* defVal = FindProp(rootObj, "default"); defVal && defVal->IsObject())
            {
                defaults = &std::get<JsonObject>(defVal->data);
            }
            for (const JsonValue& elem : std::get<JsonArray>(entries->data))
            {
                if (elem.IsObject())
                {
                    TryExtractRule(std::get<JsonObject>(elem.data), defaults, ctxPtr, rules_);
                }
            }
        }
        else
        {
            TryExtractRule(rootObj, nullptr, ctxPtr, rules_);
        }
    }
}

const TruePbrRule* TruePbrCatalog::Match(std::string_view diffusePath) const noexcept
{
    if (rules_.empty() || diffusePath.empty())
    {
        return nullptr;
    }

    const std::string norm = NormalizeMatchToken(diffusePath);
    if (norm.empty())
    {
        return nullptr;
    }

    const TruePbrRule* best = nullptr;
    int bestRank = 0;
    for (const TruePbrRule& rule : rules_)
    {
        const int rank = ComputeMatchRank(norm, rule.matchDiffuse);
        if (rank == 0)
        {
            continue;
        }
        if (!best || rank > bestRank ||
            (rank == bestRank && rule.matchDiffuse.size() >= best->matchDiffuse.size()))
        {
            best = &rule;
            bestRank = rank;
        }
    }
    return best;
}

} // namespace streamlod
