#include "streamlod/RuleCatalog.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <system_error>

#include "streamlod/BsaArchive.h"

namespace streamlod
{
namespace
{
[[nodiscard]] char ToLowerAscii(char c) noexcept
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] std::string NormalizeGlob(std::string_view s)
{
    std::string out(s.size(), '\0');
    for (std::size_t i = 0; i < s.size(); ++i)
    {
        char c = s[i];
        if (c == '/')
        {
            c = '\\';
        }
        out[i] = ToLowerAscii(c);
    }
    return out;
}

[[nodiscard]] std::string LowerCopy(std::string_view s)
{
    std::string out(s.size(), '\0');
    for (std::size_t i = 0; i < s.size(); ++i)
    {
        out[i] = ToLowerAscii(s[i]);
    }
    return out;
}

[[nodiscard]] std::optional<BaseFormKind> ParseKind(std::string_view s) noexcept
{
    const std::string lower = LowerCopy(s);
    if (lower == "tree") return BaseFormKind::Tree;
    if (lower == "static" || lower == "stat") return BaseFormKind::Static;
    if (lower == "movablestatic" || lower == "movable_static" || lower == "mstt") return BaseFormKind::MovableStatic;
    if (lower == "activator" || lower == "acti") return BaseFormKind::Activator;
    if (lower == "door") return BaseFormKind::Door;
    if (lower == "vfx" || lower == "effect") return BaseFormKind::Vfx;
    return std::nullopt;
}

[[nodiscard]] std::optional<FormId> ParseFormIdString(std::string_view s) noexcept
{
    // Accept "0x00012345", "00012345", or "Skyrim.esm|0x00012345" (takes hex after '|').
    if (const std::size_t bar = s.rfind('|'); bar != std::string_view::npos)
    {
        s = s.substr(bar + 1u);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1u);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1u);
    if (s.empty()) return std::nullopt;
    if (s.size() >= 2u && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    {
        s.remove_prefix(2u);
    }
    if (s.empty() || s.size() > 8u) return std::nullopt;
    std::uint32_t value = 0u;
    for (const char ch : s)
    {
        std::uint32_t nibble = 0u;
        if (ch >= '0' && ch <= '9') nibble = static_cast<std::uint32_t>(ch - '0');
        else if (ch >= 'a' && ch <= 'f') nibble = static_cast<std::uint32_t>(ch - 'a' + 10);
        else if (ch >= 'A' && ch <= 'F') nibble = static_cast<std::uint32_t>(ch - 'A' + 10);
        else return std::nullopt;
        value = (value << 4u) | nibble;
    }
    return value;
}

// Minimal recursive-descent JSON parser (zero external deps in core/).
struct JsonValue
{
    enum class Type : std::uint8_t
    {
        Null,
        Bool,
        Number,
        String,
        Array,
        Object
    };

    Type type = Type::Null;
    bool boolVal = false;
    double numVal = 0.0;
    std::string strVal;
    std::vector<JsonValue> arrayVal;
    std::vector<std::string> objectKeys;
    std::vector<JsonValue> objectVals;

    [[nodiscard]] const JsonValue* Find(std::string_view key) const noexcept
    {
        if (type != Type::Object) return nullptr;
        for (std::size_t i = 0u; i < objectKeys.size(); ++i)
        {
            if (objectKeys[i] == key) return &objectVals[i];
        }
        return nullptr;
    }

    [[nodiscard]] const JsonValue* FindIgnoreCase(std::string_view key) const noexcept
    {
        if (type != Type::Object) return nullptr;
        for (std::size_t i = 0u; i < objectKeys.size(); ++i)
        {
            const std::string& k = objectKeys[i];
            if (k.size() == key.size())
            {
                bool eq = true;
                for (std::size_t j = 0; j < k.size(); ++j)
                {
                    if (ToLowerAscii(k[j]) != ToLowerAscii(key[j]))
                    {
                        eq = false;
                        break;
                    }
                }
                if (eq) return &objectVals[i];
            }
        }
        return nullptr;
    }
};

class JsonParser
{
public:
    explicit JsonParser(std::string_view input) noexcept
        : s_(input)
    {
        // Strip UTF-8 BOM if present.
        if (s_.size() >= 3u &&
            static_cast<unsigned char>(s_[0]) == 0xEFu &&
            static_cast<unsigned char>(s_[1]) == 0xBBu &&
            static_cast<unsigned char>(s_[2]) == 0xBFu)
        {
            pos_ = 3u;
        }
    }

    [[nodiscard]] std::optional<JsonValue> ParseRoot()
    {
        SkipWsAndComments();
        auto v = ParseValue(0);
        if (!v) return std::nullopt;
        SkipWsAndComments();
        if (pos_ != s_.size()) return std::nullopt;
        return v;
    }

private:
    void SkipWsAndComments() noexcept
    {
        while (pos_ < s_.size())
        {
            const char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            {
                ++pos_;
            }
            else if (c == '/' && pos_ + 1u < s_.size() && s_[pos_ + 1u] == '/')
            {
                pos_ += 2u;
                while (pos_ < s_.size() && s_[pos_] != '\n') ++pos_;
            }
            else if (c == '/' && pos_ + 1u < s_.size() && s_[pos_ + 1u] == '*')
            {
                pos_ += 2u;
                while (pos_ + 1u < s_.size() && !(s_[pos_] == '*' && s_[pos_ + 1u] == '/')) ++pos_;
                if (pos_ + 1u < s_.size()) pos_ += 2u;
            }
            else
            {
                break;
            }
        }
    }

    [[nodiscard]] std::optional<JsonValue> ParseValue(int depth)
    {
        if (depth > 32) return std::nullopt;
        SkipWsAndComments();
        if (pos_ >= s_.size()) return std::nullopt;

        const char c = s_[pos_];
        if (c == '{') return ParseObject(depth + 1);
        if (c == '[') return ParseArray(depth + 1);
        if (c == '"')
        {
            auto str = ParseString();
            if (!str) return std::nullopt;
            JsonValue v;
            v.type = JsonValue::Type::String;
            v.strVal = std::move(*str);
            return v;
        }
        if (c == 't' && s_.substr(pos_, 4u) == "true")
        {
            pos_ += 4u;
            JsonValue v;
            v.type = JsonValue::Type::Bool;
            v.boolVal = true;
            return v;
        }
        if (c == 'f' && s_.substr(pos_, 5u) == "false")
        {
            pos_ += 5u;
            JsonValue v;
            v.type = JsonValue::Type::Bool;
            v.boolVal = false;
            return v;
        }
        if (c == 'n' && s_.substr(pos_, 4u) == "null")
        {
            pos_ += 4u;
            return JsonValue{};
        }
        if (c == '-' || (c >= '0' && c <= '9'))
        {
            return ParseNumber();
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<std::string> ParseString()
    {
        if (pos_ >= s_.size() || s_[pos_] != '"') return std::nullopt;
        ++pos_;
        std::string out;
        while (pos_ < s_.size())
        {
            const char c = s_[pos_++];
            if (c == '"') return out;
            if (c == '\\')
            {
                if (pos_ >= s_.size()) return std::nullopt;
                const char esc = s_[pos_++];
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
                    if (pos_ + 4u > s_.size()) return std::nullopt;
                    // Basic ASCII \u00XX decode
                    {
                        unsigned int code = 0u;
                        for (int i = 0; i < 4; ++i)
                        {
                            const char h = s_[pos_++];
                            code <<= 4u;
                            if (h >= '0' && h <= '9') code |= static_cast<unsigned int>(h - '0');
                            else if (h >= 'a' && h <= 'f') code |= static_cast<unsigned int>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') code |= static_cast<unsigned int>(h - 'A' + 10);
                            else return std::nullopt;
                        }
                        if (code < 0x80u) out.push_back(static_cast<char>(code));
                    }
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
        if (s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) return std::nullopt;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        if (pos_ < s_.size() && s_[pos_] == '.')
        {
            ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) return std::nullopt;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E'))
        {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) return std::nullopt;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }

        const std::string token(s_.substr(start, pos_ - start));
        char* endPtr = nullptr;
        const double val = std::strtod(token.c_str(), &endPtr);
        if (!endPtr || endPtr != token.c_str() + token.size() || !std::isfinite(val))
        {
            return std::nullopt;
        }
        JsonValue v;
        v.type = JsonValue::Type::Number;
        v.numVal = val;
        return v;
    }

    [[nodiscard]] std::optional<JsonValue> ParseArray(int depth)
    {
        ++pos_; // '['
        JsonValue arr;
        arr.type = JsonValue::Type::Array;
        SkipWsAndComments();
        if (pos_ < s_.size() && s_[pos_] == ']')
        {
            ++pos_;
            return arr;
        }
        while (pos_ < s_.size())
        {
            auto elem = ParseValue(depth);
            if (!elem) return std::nullopt;
            arr.arrayVal.push_back(std::move(*elem));
            SkipWsAndComments();
            if (pos_ >= s_.size()) return std::nullopt;
            if (s_[pos_] == ',')
            {
                ++pos_;
                SkipWsAndComments();
                if (pos_ < s_.size() && s_[pos_] == ']')
                {
                    ++pos_;
                    return arr; // tolerate trailing comma
                }
            }
            else if (s_[pos_] == ']')
            {
                ++pos_;
                return arr;
            }
            else
            {
                return std::nullopt;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<JsonValue> ParseObject(int depth)
    {
        ++pos_; // '{'
        JsonValue obj;
        obj.type = JsonValue::Type::Object;
        SkipWsAndComments();
        if (pos_ < s_.size() && s_[pos_] == '}')
        {
            ++pos_;
            return obj;
        }
        while (pos_ < s_.size())
        {
            SkipWsAndComments();
            auto key = ParseString();
            if (!key) return std::nullopt;
            SkipWsAndComments();
            if (pos_ >= s_.size() || s_[pos_] != ':') return std::nullopt;
            ++pos_;
            auto val = ParseValue(depth);
            if (!val) return std::nullopt;
            obj.objectKeys.push_back(std::move(*key));
            obj.objectVals.push_back(std::move(*val));
            SkipWsAndComments();
            if (pos_ >= s_.size()) return std::nullopt;
            if (s_[pos_] == ',')
            {
                ++pos_;
                SkipWsAndComments();
                if (pos_ < s_.size() && s_[pos_] == '}')
                {
                    ++pos_;
                    return obj; // tolerate trailing comma
                }
            }
            else if (s_[pos_] == '}')
            {
                ++pos_;
                return obj;
            }
            else
            {
                return std::nullopt;
            }
        }
        return std::nullopt;
    }

    std::string_view s_;
    std::size_t pos_ = 0u;
};

[[nodiscard]] std::optional<Vec3> ReadVec3(const JsonValue* v) noexcept
{
    if (!v || v->type != JsonValue::Type::Array || v->arrayVal.size() < 3u)
    {
        return std::nullopt;
    }
    if (v->arrayVal[0].type != JsonValue::Type::Number ||
        v->arrayVal[1].type != JsonValue::Type::Number ||
        v->arrayVal[2].type != JsonValue::Type::Number)
    {
        return std::nullopt;
    }
    return Vec3{
        static_cast<float>(v->arrayVal[0].numVal),
        static_cast<float>(v->arrayVal[1].numVal),
        static_cast<float>(v->arrayVal[2].numVal)
    };
}

[[nodiscard]] std::optional<StreamLodRule> ParseRuleObject(
    const JsonValue& obj,
    std::string_view sourceLabel,
    std::int32_t defaultPriority,
    std::uint32_t orderIndex)
{
    if (obj.type != JsonValue::Type::Object)
    {
        return std::nullopt;
    }

    StreamLodRule r{};
    r.sourceFile = std::string(sourceLabel);
    r.priority = defaultPriority;
    r.orderIndex = orderIndex;

    if (const JsonValue* pv = obj.FindIgnoreCase("priority"); pv && pv->type == JsonValue::Type::Number)
    {
        r.priority = static_cast<std::int32_t>(std::lround(pv->numVal));
    }

    // Match predicates can sit directly on the rule object or inside a nested `"match": { ... }` object.
    const JsonValue& matchObj = [&]() -> const JsonValue& {
        if (const JsonValue* m = obj.FindIgnoreCase("match"); m && m->type == JsonValue::Type::Object)
        {
            return *m;
        }
        return obj;
    }();

    if (const JsonValue* mp = matchObj.FindIgnoreCase("modelPath"))
    {
        if (mp->type == JsonValue::Type::String && !mp->strVal.empty())
        {
            r.modelPathGlob = NormalizeGlob(mp->strVal);
        }
    }
    else if (const JsonValue* mp2 = matchObj.FindIgnoreCase("model"))
    {
        if (mp2->type == JsonValue::Type::String && !mp2->strVal.empty())
        {
            r.modelPathGlob = NormalizeGlob(mp2->strVal);
        }
    }

    if (const JsonValue* ed = matchObj.FindIgnoreCase("editorId");
        ed && ed->type == JsonValue::Type::String && !ed->strVal.empty())
    {
        r.editorIdGlob = LowerCopy(ed->strVal);
    }
    if (const JsonValue* ws = matchObj.FindIgnoreCase("worldspace");
        ws && ws->type == JsonValue::Type::String && !ws->strVal.empty())
    {
        r.worldspaceGlob = LowerCopy(ws->strVal);
    }
    if (const JsonValue* fid = matchObj.FindIgnoreCase("formId"))
    {
        if (fid->type == JsonValue::Type::String)
        {
            r.formId = ParseFormIdString(fid->strVal);
        }
        else if (fid->type == JsonValue::Type::Number && fid->numVal >= 0.0)
        {
            r.formId = static_cast<FormId>(fid->numVal);
        }
    }
    if (const JsonValue* k = matchObj.FindIgnoreCase("kind"); k && k->type == JsonValue::Type::String)
    {
        r.kind = ParseKind(k->strVal);
    }

    // Require at least one match predicate so a malformed empty rule doesn't blanket-override everything.
    if (r.modelPathGlob.empty() && r.editorIdGlob.empty() && r.worldspaceGlob.empty() &&
        !r.formId.has_value() && !r.kind.has_value())
    {
        return std::nullopt;
    }

    // Actions can sit directly on the rule object or inside `"actions": { ... }`.
    const JsonValue& actObj = [&]() -> const JsonValue& {
        if (const JsonValue* a = obj.FindIgnoreCase("actions"); a && a->type == JsonValue::Type::Object)
        {
            return *a;
        }
        return obj;
    }();

    auto readBool = [&](std::string_view key, std::optional<bool>& dst) {
        if (const JsonValue* v = actObj.FindIgnoreCase(key); v && v->type == JsonValue::Type::Bool)
        {
            dst = v->boolVal;
        }
    };
    auto readFloat = [&](std::string_view key, std::optional<float>& dst) {
        if (const JsonValue* v = actObj.FindIgnoreCase(key); v && v->type == JsonValue::Type::Number)
        {
            dst = static_cast<float>(v->numVal);
        }
    };

    readBool("forceInclude", r.forceInclude);
    readBool("exclude", r.exclude);
    readBool("isOccluder", r.isOccluder);
    readFloat("minPixelSize", r.minPixelSize);
    readFloat("maxDistance", r.maxDistance);
    readFloat("emissiveScale", r.emissiveScale);
    readBool("disableAnimation", r.disableAnimation);
    readFloat("spinSpeedRadPerSec", r.spinSpeedRadPerSec);
    if (!r.spinSpeedRadPerSec.has_value())
    {
        if (const JsonValue* rpm = actObj.FindIgnoreCase("spinRpm"); rpm && rpm->type == JsonValue::Type::Number)
        {
            r.spinSpeedRadPerSec = static_cast<float>(rpm->numVal * (2.0 * 3.14159265358979323846 / 60.0));
        }
    }
    if (auto ax = ReadVec3(actObj.FindIgnoreCase("spinAxis")))
    {
        r.spinAxis = *ax;
    }
    if (auto pv = ReadVec3(actObj.FindIgnoreCase("spinPivot")))
    {
        r.spinPivot = *pv;
    }
    readFloat("uvScrollU", r.uvScrollU);
    readFloat("uvScrollV", r.uvScrollV);

    // Optional nested `"animation": { "spinSpeedRadPerSec": ..., "spinAxis": [...], "spinPivot": [...], "disable": ... }`
    if (const JsonValue* anim = actObj.FindIgnoreCase("animation"); anim && anim->type == JsonValue::Type::Object)
    {
        if (const JsonValue* v = anim->FindIgnoreCase("disable"); v && v->type == JsonValue::Type::Bool)
        {
            r.disableAnimation = v->boolVal;
        }
        if (const JsonValue* v = anim->FindIgnoreCase("spinSpeedRadPerSec"); v && v->type == JsonValue::Type::Number)
        {
            r.spinSpeedRadPerSec = static_cast<float>(v->numVal);
        }
        if (auto ax = ReadVec3(anim->FindIgnoreCase("spinAxis"))) r.spinAxis = *ax;
        if (auto pv = ReadVec3(anim->FindIgnoreCase("spinPivot"))) r.spinPivot = *pv;
    }

    return r;
}

void HashPod(std::vector<std::uint8_t>& buf, const void* ptr, std::size_t n)
{
    const auto* b = static_cast<const std::uint8_t*>(ptr);
    buf.insert(buf.end(), b, b + n);
}

void HashString(std::vector<std::uint8_t>& buf, std::string_view s)
{
    const std::uint32_t len = static_cast<std::uint32_t>(s.size());
    HashPod(buf, &len, sizeof(len));
    HashPod(buf, s.data(), s.size());
}
} // namespace

bool MatchGlobIgnoreCase(std::string_view pattern, std::string_view text) noexcept
{
    std::size_t p = 0u;
    std::size_t t = 0u;
    std::size_t starIdx = std::string_view::npos;
    std::size_t matchIdx = 0u;

    while (t < text.size())
    {
        if (p < pattern.size() &&
            (pattern[p] == '?' || ToLowerAscii(pattern[p]) == ToLowerAscii(text[t])))
        {
            ++p;
            ++t;
        }
        else if (p < pattern.size() && pattern[p] == '*')
        {
            starIdx = p++;
            matchIdx = t;
        }
        else if (starIdx != std::string_view::npos)
        {
            p = starIdx + 1u;
            t = ++matchIdx;
        }
        else
        {
            return false;
        }
    }

    while (p < pattern.size() && pattern[p] == '*')
    {
        ++p;
    }
    return p == pattern.size();
}

void RuleCatalog::Clear() noexcept
{
    rules_.clear();
    nextOrderIndex_ = 0u;
}

void RuleCatalog::AddBuiltInDefaults()
{
    // Built-in low-priority defaults (-100) that any mod or user JSON rule can override.
    // 1. Force-include Skyrim's iconic windmills and waterwheels regardless of bounding span.
    auto addForceInclude = [&](std::string_view glob) {
        StreamLodRule r{};
        r.sourceFile = "<builtin>";
        r.priority = -100;
        r.orderIndex = nextOrderIndex_++;
        r.modelPathGlob = NormalizeGlob(glob);
        r.forceInclude = true;
        rules_.push_back(std::move(r));
    };

    addForceInclude("*windmillfan*.nif");
    addForceInclude("*waterwheel*.nif");
    addForceInclude("*swindmill*.nif");
    addForceInclude("*wrfarmhousewindmill*.nif");

    // 2. Force-include iconic distant VFX landmarks (Red Mountain plume, waterfalls, campfire flames).
    addForceInclude("*vvardenfellplume*.nif");

    // 3. Always exclude engine editor markers & invisible trigger planes even if a mod adds HasDistantLOD.
    auto addExclude = [&](std::string_view glob) {
        StreamLodRule r{};
        r.sourceFile = "<builtin>";
        r.priority = -100;
        r.orderIndex = nextOrderIndex_++;
        r.modelPathGlob = NormalizeGlob(glob);
        r.exclude = true;
        rules_.push_back(std::move(r));
    };

    addExclude("*editormarker*.nif");
    addExclude("*xmarker*.nif");

    SortRules();
}

std::uint32_t RuleCatalog::LoadFromJsonString(
    std::string_view jsonText,
    std::string_view sourceLabel,
    std::int32_t defaultPriority)
{
    JsonParser parser(jsonText);
    const auto rootOpt = parser.ParseRoot();
    if (!rootOpt)
    {
        return 0u;
    }

    std::int32_t filePriority = defaultPriority;
    const std::vector<JsonValue>* ruleArray = nullptr;

    if (rootOpt->type == JsonValue::Type::Array)
    {
        ruleArray = &rootOpt->arrayVal;
    }
    else if (rootOpt->type == JsonValue::Type::Object)
    {
        if (const JsonValue* pv = rootOpt->FindIgnoreCase("priority"); pv && pv->type == JsonValue::Type::Number)
        {
            filePriority = static_cast<std::int32_t>(std::lround(pv->numVal));
        }
        if (const JsonValue* rv = rootOpt->FindIgnoreCase("rules"); rv && rv->type == JsonValue::Type::Array)
        {
            ruleArray = &rv->arrayVal;
        }
    }

    if (!ruleArray)
    {
        return 0u;
    }

    std::uint32_t loaded = 0u;
    for (const JsonValue& elem : *ruleArray)
    {
        if (auto rule = ParseRuleObject(elem, sourceLabel, filePriority, nextOrderIndex_++))
        {
            rules_.push_back(std::move(*rule));
            ++loaded;
        }
    }

    if (loaded > 0u)
    {
        SortRules();
    }
    return loaded;
}

RuleLoadStats RuleCatalog::LoadDirectory(const std::filesystem::path& rulesDir)
{
    RuleLoadStats stats{};
    std::error_code ec;
    if (rulesDir.empty() || !std::filesystem::exists(rulesDir, ec) || !std::filesystem::is_directory(rulesDir, ec))
    {
        return stats;
    }

    std::vector<std::filesystem::path> jsonFiles;
    for (const auto& entry : std::filesystem::directory_iterator(rulesDir, ec))
    {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const std::string ext = LowerCopy(entry.path().extension().string());
        if (ext == ".json")
        {
            jsonFiles.push_back(entry.path());
        }
    }

    std::sort(jsonFiles.begin(), jsonFiles.end(), [](const auto& a, const auto& b) {
        return LowerCopy(a.filename().string()) < LowerCopy(b.filename().string());
    });

    for (const std::filesystem::path& p : jsonFiles)
    {
        std::ifstream in(p, std::ios::binary);
        if (!in)
        {
            ++stats.filesFailed;
            continue;
        }
        std::ostringstream oss;
        oss << in.rdbuf();
        const std::string text = oss.str();
        const std::string label = p.filename().string();

        // Derive default priority from numeric filename prefix if present (e.g. "00_default.json" -> 0, "99_user.json" -> 99).
        std::int32_t defaultPri = 0;
        if (label.size() >= 2u &&
            std::isdigit(static_cast<unsigned char>(label[0])) &&
            std::isdigit(static_cast<unsigned char>(label[1])))
        {
            defaultPri = (label[0] - '0') * 10 + (label[1] - '0');
        }

        const std::uint32_t count = LoadFromJsonString(text, label, defaultPri);
        if (count > 0u)
        {
            ++stats.filesLoaded;
            stats.rulesLoaded += count;
        }
        else
        {
            // Check if it was valid JSON with 0 rules vs invalid syntax.
            JsonParser check(text);
            if (check.ParseRoot().has_value())
            {
                ++stats.filesLoaded;
            }
            else
            {
                ++stats.filesFailed;
            }
        }
    }

    return stats;
}

ResolvedRule RuleCatalog::Evaluate(const RuleQuery& query) const noexcept
{
    ResolvedRule out{};
    if (rules_.empty())
    {
        return out;
    }

    // Normalize slashes in modelPath on stack for fast zero-allocation matching when path <= 255 bytes.
    char normPathBuf[260];
    std::string normPathHeap;
    std::string_view normPath = query.modelPath;
    if (!query.modelPath.empty())
    {
        bool needsFix = false;
        for (const char c : query.modelPath)
        {
            if (c == '/' || (c >= 'A' && c <= 'Z'))
            {
                needsFix = true;
                break;
            }
        }
        if (needsFix)
        {
            if (query.modelPath.size() < sizeof(normPathBuf))
            {
                for (std::size_t i = 0; i < query.modelPath.size(); ++i)
                {
                    char c = query.modelPath[i];
                    normPathBuf[i] = (c == '/') ? '\\' : ToLowerAscii(c);
                }
                normPath = std::string_view(normPathBuf, query.modelPath.size());
            }
            else
            {
                normPathHeap = NormalizeGlob(query.modelPath);
                normPath = normPathHeap;
            }
        }
    }

    for (const StreamLodRule& r : rules_)
    {
        if (!r.modelPathGlob.empty())
        {
            if (normPath.empty() || !MatchGlobIgnoreCase(r.modelPathGlob, normPath))
            {
                continue;
            }
        }
        if (!r.editorIdGlob.empty())
        {
            if (query.editorId.empty() || !MatchGlobIgnoreCase(r.editorIdGlob, query.editorId))
            {
                continue;
            }
        }
        if (!r.worldspaceGlob.empty())
        {
            if (query.worldspace.empty() || !MatchGlobIgnoreCase(r.worldspaceGlob, query.worldspace))
            {
                continue;
            }
        }
        if (r.formId.has_value())
        {
            if (query.formId != *r.formId)
            {
                continue;
            }
        }
        if (r.kind.has_value())
        {
            if (!query.kind.has_value() || *query.kind != *r.kind)
            {
                continue;
            }
        }

        ++out.matchedRuleCount;
        if (r.forceInclude.has_value()) out.forceInclude = r.forceInclude;
        if (r.exclude.has_value()) out.exclude = r.exclude;
        if (r.isOccluder.has_value()) out.isOccluder = r.isOccluder;
        if (r.minPixelSize.has_value()) out.minPixelSize = r.minPixelSize;
        if (r.maxDistance.has_value()) out.maxDistance = r.maxDistance;
        if (r.emissiveScale.has_value()) out.emissiveScale = r.emissiveScale;
        if (r.disableAnimation.has_value()) out.disableAnimation = r.disableAnimation;
        if (r.spinSpeedRadPerSec.has_value()) out.spinSpeedRadPerSec = r.spinSpeedRadPerSec;
        if (r.spinAxis.has_value()) out.spinAxis = r.spinAxis;
        if (r.spinPivot.has_value()) out.spinPivot = r.spinPivot;
        if (r.uvScrollU.has_value()) out.uvScrollU = r.uvScrollU;
        if (r.uvScrollV.has_value()) out.uvScrollV = r.uvScrollV;
    }

    return out;
}

ContentHash RuleCatalog::ComputeFingerprint() const
{
    std::vector<std::uint8_t> buf;
    buf.reserve(rules_.size() * 64u);
    for (const StreamLodRule& r : rules_)
    {
        HashPod(buf, &r.priority, sizeof(r.priority));
        HashString(buf, r.modelPathGlob);
        HashString(buf, r.editorIdGlob);
        HashString(buf, r.worldspaceGlob);
        const std::uint8_t hasFid = r.formId.has_value() ? 1u : 0u;
        HashPod(buf, &hasFid, 1u);
        if (r.formId) HashPod(buf, &(*r.formId), sizeof(*r.formId));
        const std::uint8_t hasKind = r.kind.has_value() ? 1u : 0u;
        HashPod(buf, &hasKind, 1u);
        if (r.kind)
        {
            const auto k = static_cast<std::uint8_t>(*r.kind);
            HashPod(buf, &k, 1u);
        }
        auto hashOptBool = [&](const std::optional<bool>& b) {
            const std::uint8_t v = b.has_value() ? (*b ? 2u : 1u) : 0u;
            HashPod(buf, &v, 1u);
        };
        auto hashOptFloat = [&](const std::optional<float>& f) {
            const std::uint8_t h = f.has_value() ? 1u : 0u;
            HashPod(buf, &h, 1u);
            if (f) HashPod(buf, &(*f), sizeof(*f));
        };
        hashOptBool(r.forceInclude);
        hashOptBool(r.exclude);
        hashOptBool(r.isOccluder);
        hashOptFloat(r.minPixelSize);
        hashOptFloat(r.maxDistance);
        hashOptFloat(r.emissiveScale);
        hashOptBool(r.disableAnimation);
        hashOptFloat(r.spinSpeedRadPerSec);
        if (r.spinAxis) HashPod(buf, &(*r.spinAxis), sizeof(Vec3));
        if (r.spinPivot) HashPod(buf, &(*r.spinPivot), sizeof(Vec3));
        hashOptFloat(r.uvScrollU);
        hashOptFloat(r.uvScrollV);
    }
    ContentHasher hasher;
    hasher.Update(buf);
    return hasher.Finalize();
}

void RuleCatalog::SortRules()
{
    std::stable_sort(rules_.begin(), rules_.end(), [](const StreamLodRule& a, const StreamLodRule& b) {
        if (a.priority != b.priority)
        {
            return a.priority < b.priority;
        }
        return a.orderIndex < b.orderIndex;
    });
}

} // namespace streamlod
