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

void TryExtractRule(
    const JsonObject& obj,
    const JsonObject* defaults,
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
    rule.matchDiffuse = std::move(matchToken);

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
            catalog.ParseJsonDocument(text);
        }
    }
    return catalog;
}

void TruePbrCatalog::ParseJsonDocument(std::string_view jsonText)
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

    ++filesParsed_;
    if (rootOpt->IsArray())
    {
        for (const JsonValue& elem : std::get<JsonArray>(rootOpt->data))
        {
            if (elem.IsObject())
            {
                TryExtractRule(std::get<JsonObject>(elem.data), nullptr, rules_);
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
                    TryExtractRule(std::get<JsonObject>(elem.data), defaults, rules_);
                }
            }
        }
        else
        {
            TryExtractRule(rootObj, nullptr, rules_);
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
