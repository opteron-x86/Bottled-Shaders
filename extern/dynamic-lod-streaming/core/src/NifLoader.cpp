#include "streamlod/NifLoader.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

#include "streamlod/BsaArchive.h"

namespace streamlod
{
namespace
{
constexpr std::uint32_t kNifVersion20207 = 0x14020007u;
constexpr std::uint32_t kNifUserVersion = 12u;
constexpr std::uint32_t kNifBsVersionSse = 100u;
constexpr std::uint32_t kNifBsVersionLe = 83u;

// BSLightingShaderProperty / BSEffectShaderProperty flags (f1 = bits 0..31, f2 = bits 32..63)
constexpr std::uint32_t kSf1LightingVertexAlpha = 0x00000008u;     // bit 3 on BSLightingShaderProperty (SLSF1_Vertex_Alpha)
constexpr std::uint32_t kSf1GreyscaleToPaletteColor = 0x00000008u; // bit 3 on BSEffectShaderProperty
constexpr std::uint32_t kSf1GreyscaleToPaletteAlpha = 0x00000010u; // bit 4 on BSEffectShaderProperty
constexpr std::uint32_t kSf1Falloff = 0x00000020u;                 // bit 5 on BSEffectShaderProperty (SLSF1_Falloff)
constexpr std::uint32_t kSf1ModelSpaceNormals = 0x00001000u;       // bit 12
constexpr std::uint32_t kSf1Refraction = 0x00008000u;              // bit 15 (SLSF1_Refraction)
constexpr std::uint32_t kSf1FireRefraction = 0x00010000u;          // bit 16 (SLSF1_Fire_Refraction)
constexpr std::uint32_t kSf1OwnEmit = 0x00400000u;                 // bit 22
constexpr std::uint32_t kSf1Decal = 0x04000000u;                   // bit 26
constexpr std::uint32_t kSf1DynamicDecal = 0x08000000u;            // bit 27
constexpr std::uint32_t kSf1ExternalEmittance = 0x20000000u;       // bit 29

constexpr std::uint32_t kSf2DoubleSided = 0x00000010u;       // bit 36 (32 + 4)
constexpr std::uint32_t kSf2VertexColors = 0x00000020u;      // bit 37 (32 + 5)
constexpr std::uint32_t kSf2GlowMap = 0x00000040u;           // bit 38 (32 + 6)
constexpr std::uint32_t kSf2EffectLighting = 0x00000080u;    // bit 39 (32 + 7, SLSF2_Effect_Lighting)
constexpr std::uint32_t kSf2TruePbr = 0x00800000u;           // bit 55 (32 + 23, EShaderPropertyFlag::kMenuScreen)
constexpr std::uint32_t kSf2TreeAnim = 0x20000000u;          // bit 61 (32 + 29)

constexpr std::uint32_t kShaderTypeEnvMap = 1u;
constexpr std::uint32_t kShaderTypeGlow = 2u;

// NiAlphaProperty flags (Gamebryo AlphaFunction: 0=ONE, 1=ZERO, 6=SRC_ALPHA, 7=INV_SRC_ALPHA)
constexpr std::uint16_t kAlphaBlendMask = 0x0001u;
constexpr std::uint16_t kAlphaTestMask = 0x0200u;
constexpr std::uint8_t kAlphaBlendOne = 0u;

[[nodiscard]] std::string LowerAsciiNif(std::string_view s)
{
    std::string out(s.size(), '\0');
    for (std::size_t i = 0; i < s.size(); ++i)
    {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    }
    return out;
}

[[nodiscard]] bool IsSkippedHelperShapeName(std::string_view name) noexcept
{
    if (name.empty()) return false;
    const std::string low = LowerAsciiNif(name);
    return low.find("editormarker") != std::string::npos ||
           low.find("wheelemitgeo") != std::string::npos;
}

[[nodiscard]] bool EndsWith(std::string_view s, std::string_view suffix) noexcept
{
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

[[nodiscard]] bool IsPbrTexturePath(std::string_view path)
{
    return NormalizeVfsPath(path).starts_with("textures\\pbr\\");
}

[[nodiscard]] bool IsNormalMarker(std::string_view raw) noexcept
{
    std::string_view s = raw;
    const std::size_t slash = s.find_last_of("/\\");
    if (slash != std::string_view::npos)
    {
        s = s.substr(slash + 1u);
    }
    return s.size() == 4u && s[0] == '\b' && s[1] == 'N' && s[2] == 'O' && s[3] == 'R';
}

// IEEE 754 binary16 (half float) -> binary32 float decoder (handles subnormals, inf, NaN cleanly).
[[nodiscard]] float HalfToFloat(std::uint16_t h) noexcept
{
    const std::uint32_t sign = (static_cast<std::uint32_t>(h) & 0x8000u) << 16u;
    const std::uint32_t exp = (h >> 10u) & 0x1Fu;
    const std::uint32_t mant = h & 0x03FFu;

    std::uint32_t bits = 0u;
    if (exp == 0u)
    {
        if (mant == 0u)
        {
            bits = sign;
        }
        else
        {
            // Subnormal half -> normalized float
            std::uint32_t m = mant;
            std::uint32_t e = 127u - 14u;
            while ((m & 0x0400u) == 0u)
            {
                m <<= 1u;
                --e;
            }
            m &= 0x03FFu;
            bits = sign | (e << 23u) | (m << 13u);
        }
    }
    else if (exp == 31u)
    {
        bits = sign | 0x7F800000u | (mant << 13u);
    }
    else
    {
        bits = sign | ((exp + (127u - 15u)) << 23u) | (mant << 13u);
    }

    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return std::isfinite(f) ? f : 0.0f;
}

[[nodiscard]] float DecodeSignedByte(std::uint8_t b) noexcept
{
    return (static_cast<float>(b) / 255.0f) * 2.0f - 1.0f;
}

// 3x4 affine transform storing linear matrix L (rows 0..2) and translation t, applying:
//   p' = L * p + t
struct AffineTransform
{
    float m[3][3] = {
        { 1.0f, 0.0f, 0.0f },
        { 0.0f, 1.0f, 0.0f },
        { 0.0f, 0.0f, 1.0f }
    };
    Vec3 t{ 0.0f, 0.0f, 0.0f };

    [[nodiscard]] static AffineTransform FromNif(const float r[9], float scale, const Vec3& trans) noexcept
    {
        AffineTransform out{};
        for (int row = 0; row < 3; ++row)
        {
            for (int col = 0; col < 3; ++col)
            {
                out.m[row][col] = r[row * 3 + col] * scale;
            }
        }
        out.t = trans;
        return out;
    }

    [[nodiscard]] Vec3 TransformPoint(const Vec3& p) const noexcept
    {
        return {
            m[0][0] * p.x + m[0][1] * p.y + m[0][2] * p.z + t.x,
            m[1][0] * p.x + m[1][1] * p.y + m[1][2] * p.z + t.y,
            m[2][0] * p.x + m[2][1] * p.y + m[2][2] * p.z + t.z
        };
    }

    [[nodiscard]] Vec3 TransformDirection(const Vec3& v) const noexcept
    {
        return Normalize({
            m[0][0] * v.x + m[0][1] * v.y + m[0][2] * v.z,
            m[1][0] * v.x + m[1][1] * v.y + m[1][2] * v.z,
            m[2][0] * v.x + m[2][1] * v.y + m[2][2] * v.z
        });
    }

    // Composes parent * child: (p -> parent(child(p)))
    [[nodiscard]] static AffineTransform Compose(const AffineTransform& parent, const AffineTransform& child) noexcept
    {
        AffineTransform out{};
        for (int r = 0; r < 3; ++r)
        {
            for (int c = 0; c < 3; ++c)
            {
                out.m[r][c] = parent.m[r][0] * child.m[0][c] +
                              parent.m[r][1] * child.m[1][c] +
                              parent.m[r][2] * child.m[2][c];
            }
        }
        out.t = parent.TransformPoint(child.t);
        return out;
    }
};

class NifCursor
{
public:
    NifCursor(std::span<const std::uint8_t> data, std::size_t start, std::size_t len) noexcept
        : data_(data)
        , start_(start)
        , pos_(start)
        , end_(std::min(data.size(), start + len))
    {
    }

    [[nodiscard]] std::size_t Pos() const noexcept { return pos_; }
    [[nodiscard]] std::size_t Remaining() const noexcept { return pos_ <= end_ ? (end_ - pos_) : 0u; }

    bool Seek(std::size_t absPos) noexcept
    {
        if (absPos < start_ || absPos > end_) return false;
        pos_ = absPos;
        return true;
    }

    bool Skip(std::size_t n) noexcept
    {
        if (n > Remaining()) return false;
        pos_ += n;
        return true;
    }

    template <typename T>
    bool Read(T& out) noexcept
    {
        if (sizeof(T) > Remaining()) return false;
        std::memcpy(&out, data_.data() + pos_, sizeof(T));
        pos_ += sizeof(T);
        return true;
    }

    bool ReadSizedString(std::string& out)
    {
        std::uint32_t len = 0u;
        if (!Read(len) || len > Remaining()) return false;
        out.assign(reinterpret_cast<const char*>(data_.data() + pos_), len);
        pos_ += len;
        return true;
    }

    bool SkipExportString() noexcept
    {
        std::uint8_t len = 0u;
        if (!Read(len)) return false;
        return Skip(len);
    }

private:
    std::span<const std::uint8_t> data_;
    std::size_t start_ = 0u;
    std::size_t pos_ = 0u;
    std::size_t end_ = 0u;
};

struct NifBlockInfo
{
    std::string type;
    std::size_t offset = 0u;
    std::size_t size = 0u;
};

struct ParsedNifArchive
{
    std::span<const std::uint8_t> bytes;
    std::uint32_t bsVersion = 0u;
    std::vector<std::string> strings;
    std::vector<NifBlockInfo> blocks;
    std::vector<std::int32_t> roots;

    [[nodiscard]] std::string GetString(std::int32_t idx) const
    {
        if (idx >= 0 && static_cast<std::size_t>(idx) < strings.size())
        {
            return strings[static_cast<std::size_t>(idx)];
        }
        return {};
    }

    [[nodiscard]] NifCursor CursorFor(std::size_t blockIdx) const noexcept
    {
        const NifBlockInfo& b = blocks[blockIdx];
        return NifCursor(bytes, b.offset, b.size);
    }
};

struct AvObjectHeader
{
    std::string name;
    std::int32_t controllerRef = -1;
    std::uint32_t flags = 0u;
    bool zeroScale = false;
    AffineTransform local{};
};

[[nodiscard]] bool ReadAvObject(const ParsedNifArchive& nif, NifCursor& r, AvObjectHeader& out)
{
    std::int32_t nameIdx = -1;
    std::uint32_t numExtra = 0u;
    std::int32_t controller = -1;
    if (!r.Read(nameIdx) || !r.Read(numExtra)) return false;
    if (numExtra > 4096u || !r.Skip(static_cast<std::size_t>(numExtra) * 4u)) return false;
    if (!r.Read(controller) || !r.Read(out.flags)) return false;
    out.controllerRef = controller;

    Vec3 trans{};
    float rot[9]{};
    float scale = 1.0f;
    std::int32_t collisionObj = -1;
    if (!r.Read(trans.x) || !r.Read(trans.y) || !r.Read(trans.z)) return false;
    for (int i = 0; i < 9; ++i)
    {
        if (!r.Read(rot[i])) return false;
    }
    if (!r.Read(scale) || !r.Read(collisionObj)) return false;
    (void)collisionObj;

    out.zeroScale = (!std::isfinite(scale) || std::abs(scale) <= 1e-6f);
    out.name = nif.GetString(nameIdx);
    out.local = AffineTransform::FromNif(rot, scale, trans);
    return true;
}

[[nodiscard]] bool IsNodeBlockType(std::string_view type) noexcept
{
    return type == "NiNode" || type == "BSFadeNode" || type == "BSMultiBoundNode" ||
           type == "BSLeafAnimNode" || type == "BSTreeNode" || type == "BSOrderedNode" ||
           type == "BSValueNode" || type == "NiBillboardNode" || type == "NiSwitchNode" ||
           type == "NiLODNode" || type == "BSDebrisNode" || type == "BSBlastNode" ||
           type == "BSDamageStage" || type == "BSRangeNode" || type == "BSWArray" ||
           type == "NiSortAdjustNode";
}

[[nodiscard]] bool IsSseShapeBlockType(std::string_view type) noexcept
{
    return type == "BSTriShape" || type == "BSSubIndexTriShape" ||
           type == "BSMeshLODTriShape" || type == "BSDynamicTriShape";
}

[[nodiscard]] bool IsLeShapeBlockType(std::string_view type) noexcept
{
    return type == "NiTriShape" || type == "BSLODTriShape" || type == "NiTriStrips";
}

[[nodiscard]] std::string NormalizeNifTexturePath(std::string_view raw)
{
    while (!raw.empty() && (raw.back() == '\0' || raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r' || raw.back() == '\n'))
    {
        raw.remove_suffix(1u);
    }
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t'))
    {
        raw.remove_prefix(1u);
    }
    std::string p = NormalizeVfsPath(raw);
    if (p.empty())
    {
        return {};
    }

    // Strip leaked author absolute/relative prefixes like "d:\skyrim\data\textures\..." or "..\textures\..."
    constexpr std::string_view kTextures = "textures\\";
    constexpr std::string_view kSlashTextures = "\\textures\\";
    if (p.size() < kTextures.size() || std::string_view(p).substr(0, kTextures.size()) != kTextures)
    {
        if (const std::size_t pos = p.find(kSlashTextures); pos != std::string::npos)
        {
            p.erase(0, pos + 1u);
        }
        else
        {
            // Strip leading "..\" or ".\" relative segments if present.
            while (p.starts_with("..\\") || p.starts_with(".\\"))
            {
                p.erase(0, p.starts_with("..\\") ? 3u : 2u);
            }
            if (!p.starts_with(kTextures))
            {
                p.insert(0, kTextures);
            }
        }
    }
    return p;
}

struct ParentSpaceSpin
{
    bool active = false;
    Vec3 axis{ 0.0f, 0.0f, 1.0f };
    float angularSpeedRadPerSec = 0.0f;
};

[[nodiscard]] bool ReadFloatKeyTrack(
    NifCursor& r,
    std::uint32_t& outCount,
    float& outFirstTime,
    float& outFirstVal,
    float& outLastTime,
    float& outLastVal) noexcept
{
    outCount = 0u;
    outFirstTime = outLastTime = 0.0f;
    outFirstVal = outLastVal = 0.0f;

    std::uint32_t numKeys = 0u;
    if (!r.Read(numKeys)) return false;
    if (numKeys == 0u) return true;
    if (numKeys > 16384u) return false;

    std::uint32_t interpType = 0u;
    if (!r.Read(interpType)) return false;

    for (std::uint32_t k = 0u; k < numKeys; ++k)
    {
        float t = 0.0f;
        float v = 0.0f;
        if (!r.Read(t) || !r.Read(v)) return false;
        if (interpType == 2u)
        {
            if (!r.Skip(8u)) return false; // forward/backward tangents
        }
        else if (interpType == 3u)
        {
            if (!r.Skip(12u)) return false; // TBC
        }
        if (k == 0u)
        {
            outFirstTime = t;
            outFirstVal = v;
        }
        if (k + 1u == numKeys)
        {
            outLastTime = t;
            outLastVal = v;
        }
    }
    outCount = numKeys;
    return true;
}

[[nodiscard]] ParentSpaceSpin ExtractSpinFromTransformInterpolator(
    const ParsedNifArchive& nif,
    std::int32_t interpRef,
    float controllerFreq) noexcept
{
    ParentSpaceSpin out{};
    if (interpRef < 0 || static_cast<std::size_t>(interpRef) >= nif.blocks.size())
    {
        return out;
    }
    if (nif.blocks[static_cast<std::size_t>(interpRef)].type != "NiTransformInterpolator")
    {
        return out;
    }

    NifCursor ir = nif.CursorFor(static_cast<std::size_t>(interpRef));
    std::int32_t dataRef = -1;
    // NiTransformInterpolator: translation (12B) + rotation quat (16B) + scale (4B) + dataRef (4B)
    if (!ir.Skip(32u) || !ir.Read(dataRef)) return out;
    if (dataRef < 0 || static_cast<std::size_t>(dataRef) >= nif.blocks.size()) return out;
    if (nif.blocks[static_cast<std::size_t>(dataRef)].type != "NiTransformData") return out;

    const float freqScale = (std::isfinite(controllerFreq) && controllerFreq > 0.01f && controllerFreq < 100.0f)
        ? controllerFreq
        : 1.0f;

    NifCursor dr = nif.CursorFor(static_cast<std::size_t>(dataRef));
    std::uint32_t numRotKeys = 0u;
    if (!dr.Read(numRotKeys) || numRotKeys == 0u) return out;
    std::uint32_t rotType = 0u;
    if (!dr.Read(rotType)) return out;

    if (rotType == 4u)
    {
        // XYZ_ROTATION_KEY: exact Gamebryo/Skyrim Euler convention R_local(t) = Rz(z) * Ry(y) * Rx(x).
        std::uint32_t counts[3]{};
        float t0[3]{}, v0[3]{}, t1[3]{}, v1[3]{};
        for (int ax = 0; ax < 3; ++ax)
        {
            if (!ReadFloatKeyTrack(dr, counts[ax], t0[ax], v0[ax], t1[ax], v1[ax]))
            {
                return out;
            }
        }

        int spinAx = -1;
        for (int ax = 0; ax < 3; ++ax)
        {
            const float delta = v1[ax] - v0[ax];
            const float dur = t1[ax] - t0[ax];
            if (counts[ax] >= 2u && std::isfinite(delta) && std::isfinite(dur) &&
                dur > 0.05f && std::abs(delta) >= 0.5f)
            {
                if (spinAx >= 0)
                {
                    return out; // Multi-axis rotation (not a clean constant spin)
                }
                spinAx = ax;
            }
            else if (counts[ax] >= 2u && std::abs(delta) > 0.15f)
            {
                return out;
            }
        }
        if (spinAx < 0) return out;

        const float ax0 = std::isfinite(v0[0]) ? v0[0] : 0.0f;
        const float ay0 = std::isfinite(v0[1]) ? v0[1] : 0.0f;
        const float az0 = std::isfinite(v0[2]) ? v0[2] : 0.0f;
        (void)ax0;

        Vec3 parentAxis{ 0.0f, 0.0f, 1.0f };
        if (spinAx == 2)
        {
            parentAxis = { 0.0f, 0.0f, 1.0f };
        }
        else if (spinAx == 1)
        {
            // Rz(az0) * (0, 1, 0)
            parentAxis = { -std::sin(az0), std::cos(az0), 0.0f };
        }
        else
        {
            // Rz(az0) * Ry(ay0) * (1, 0, 0)
            const float cy = std::cos(ay0);
            parentAxis = { std::cos(az0) * cy, std::sin(az0) * cy, -std::sin(ay0) };
        }

        const float speed = ((v1[spinAx] - v0[spinAx]) / (t1[spinAx] - t0[spinAx])) * freqScale;
        if (std::isfinite(speed) && std::abs(speed) > 1e-4f && std::abs(speed) < 60.0f)
        {
            out.active = true;
            out.axis = Normalize(parentAxis, { 0.0f, 0.0f, 1.0f });
            out.angularSpeedRadPerSec = speed;
        }
    }
    else if ((rotType == 1u || rotType == 2u || rotType == 3u) && numRotKeys >= 2u && numRotKeys <= 4096u)
    {
        float firstTime = 0.0f;
        float lastTime = 0.0f;
        float prevQ[4]{ 1.0f, 0.0f, 0.0f, 0.0f }; // w, x, y, z
        bool hasAxis = false;
        Vec3 refAxis{ 0.0f, 0.0f, 1.0f };
        float totalAngle = 0.0f;

        for (std::uint32_t k = 0u; k < numRotKeys; ++k)
        {
            float tm = 0.0f;
            float q[4]{};
            if (!dr.Read(tm) || !dr.Read(q[0]) || !dr.Read(q[1]) || !dr.Read(q[2]) || !dr.Read(q[3]))
            {
                return out;
            }
            if (rotType == 3u && !dr.Skip(12u)) return out;
            if (k == 0u)
            {
                firstTime = tm;
                std::memcpy(prevQ, q, sizeof(prevQ));
                continue;
            }
            lastTime = tm;
            // Ensure shortest arc hemisphere
            float dot = prevQ[0] * q[0] + prevQ[1] * q[1] + prevQ[2] * q[2] + prevQ[3] * q[3];
            if (dot < 0.0f)
            {
                for (float& c : q) c = -c;
            }
            // dq = q * conj(prevQ) (parent-space incremental rotation)
            const float dw = q[0] * prevQ[0] + q[1] * prevQ[1] + q[2] * prevQ[2] + q[3] * prevQ[3];
            const float dx = q[1] * prevQ[0] - q[0] * prevQ[1] - q[2] * prevQ[3] + q[3] * prevQ[2];
            const float dy = q[2] * prevQ[0] - q[0] * prevQ[2] - q[3] * prevQ[1] + q[1] * prevQ[3];
            const float dz = q[3] * prevQ[0] - q[0] * prevQ[3] - q[1] * prevQ[2] + q[2] * prevQ[1];
            const float vLen = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (vLen > 1e-4f)
            {
                const Vec3 ax{ dx / vLen, dy / vLen, dz / vLen };
                const float ang = 2.0f * std::atan2(vLen, std::clamp(dw, -1.0f, 1.0f));
                if (!hasAxis)
                {
                    refAxis = ax;
                    hasAxis = true;
                    totalAngle += ang;
                }
                else
                {
                    const float align = Dot(ax, refAxis);
                    if (std::abs(align) < 0.9f)
                    {
                        return out; // Non-constant rotation axis
                    }
                    totalAngle += (align >= 0.0f) ? ang : -ang;
                }
            }
            std::memcpy(prevQ, q, sizeof(prevQ));
        }

        const float dur = lastTime - firstTime;
        if (hasAxis && dur > 0.05f && std::abs(totalAngle) >= 0.5f)
        {
            const float speed = (totalAngle / dur) * freqScale;
            if (std::isfinite(speed) && std::abs(speed) > 1e-4f && std::abs(speed) < 60.0f)
            {
                out.active = true;
                out.axis = refAxis;
                out.angularSpeedRadPerSec = speed;
            }
        }
    }

    return out;
}

[[nodiscard]] ParentSpaceSpin ExtractDirectNodeSpin(
    const ParsedNifArchive& nif,
    std::int32_t controllerRef) noexcept
{
    std::int32_t cur = controllerRef;
    for (int hop = 0; hop < 16 && cur >= 0 && static_cast<std::size_t>(cur) < nif.blocks.size(); ++hop)
    {
        const NifBlockInfo& b = nif.blocks[static_cast<std::size_t>(cur)];
        NifCursor cr = nif.CursorFor(static_cast<std::size_t>(cur));
        std::int32_t nextCtrl = -1;
        std::uint16_t flags = 0u;
        float freq = 1.0f, phase = 0.0f, startT = 0.0f, stopT = 0.0f;
        std::int32_t targetRef = -1;
        if (!cr.Read(nextCtrl) || !cr.Read(flags) || !cr.Read(freq) || !cr.Read(phase) ||
            !cr.Read(startT) || !cr.Read(stopT) || !cr.Read(targetRef))
        {
            break;
        }
        (void)flags;
        (void)phase;
        (void)startT;
        (void)stopT;
        (void)targetRef;

        if (b.type == "NiTransformController")
        {
            std::int32_t interpRef = -1;
            if (cr.Read(interpRef))
            {
                const ParentSpaceSpin spin = ExtractSpinFromTransformInterpolator(nif, interpRef, freq);
                if (spin.active)
                {
                    return spin;
                }
            }
        }
        cur = nextCtrl;
    }
    return {};
}

[[nodiscard]] std::unordered_map<std::string, ParentSpaceSpin> CollectControllerManagerSpins(
    const ParsedNifArchive& nif)
{
    std::unordered_map<std::string, ParentSpaceSpin> result;
    std::unordered_map<std::string, int> priorityByNode;

    for (std::size_t bi = 0u; bi < nif.blocks.size(); ++bi)
    {
        if (nif.blocks[bi].type != "NiControllerManager") continue;
        NifCursor mr = nif.CursorFor(bi);
        std::int32_t nextCtrl = -1;
        std::uint16_t flags = 0u;
        float freq = 1.0f, phase = 0.0f, startT = 0.0f, stopT = 0.0f;
        std::int32_t targetRef = -1;
        std::uint8_t cumulative = 0u;
        std::uint32_t numSeqs = 0u;
        if (!mr.Read(nextCtrl) || !mr.Read(flags) || !mr.Read(freq) || !mr.Read(phase) ||
            !mr.Read(startT) || !mr.Read(stopT) || !mr.Read(targetRef) ||
            !mr.Read(cumulative) || !mr.Read(numSeqs) || numSeqs > 128u)
        {
            continue;
        }

        for (std::uint32_t si = 0u; si < numSeqs; ++si)
        {
            std::int32_t seqRef = -1;
            if (!mr.Read(seqRef)) break;
            if (seqRef < 0 || static_cast<std::size_t>(seqRef) >= nif.blocks.size()) continue;
            if (nif.blocks[static_cast<std::size_t>(seqRef)].type != "NiControllerSequence") continue;

            NifCursor sr = nif.CursorFor(static_cast<std::size_t>(seqRef));
            std::int32_t seqNameIdx = -1;
            std::uint32_t numCtrlBlocks = 0u;
            std::uint32_t arrayGrowBy = 0u;
            if (!sr.Read(seqNameIdx) || !sr.Read(numCtrlBlocks) || !sr.Read(arrayGrowBy) || numCtrlBlocks > 256u)
            {
                continue;
            }
            const std::string seqNameLow = LowerAsciiNif(nif.GetString(seqNameIdx));
            const int seqPriority = (seqNameLow.find("idle") != std::string::npos ||
                                     seqNameLow.find("loop") != std::string::npos) ? 2 : 1;

            struct CtrlBlockEntry
            {
                std::int32_t interpRef = -1;
                std::string nodeNameLow;
            };
            std::vector<CtrlBlockEntry> entries;
            entries.reserve(numCtrlBlocks);
            bool ok = true;
            for (std::uint32_t cb = 0u; cb < numCtrlBlocks; ++cb)
            {
                std::int32_t interpRef = -1;
                std::int32_t ctrlRef = -1;
                std::uint8_t pri = 0u;
                std::int32_t nodeNameIdx = -1;
                std::int32_t propTypeIdx = -1;
                std::int32_t ctrlTypeIdx = -1;
                std::int32_t ctrlIdIdx = -1;
                std::int32_t interpIdIdx = -1;
                if (!sr.Read(interpRef) || !sr.Read(ctrlRef) || !sr.Read(pri) ||
                    !sr.Read(nodeNameIdx) || !sr.Read(propTypeIdx) || !sr.Read(ctrlTypeIdx) ||
                    !sr.Read(ctrlIdIdx) || !sr.Read(interpIdIdx))
                {
                    ok = false;
                    break;
                }
                entries.push_back({ interpRef, LowerAsciiNif(nif.GetString(nodeNameIdx)) });
            }
            if (!ok) continue;

            // Optional trailing sequence frequency (after weight(4B) + textKeys(4B) + cycleType(4B))
            float seqFreq = freq;
            float seqWeight = 1.0f;
            std::int32_t textKeys = -1;
            std::uint32_t cycleType = 0u;
            if (sr.Read(seqWeight) && sr.Read(textKeys) && sr.Read(cycleType))
            {
                float sf = 1.0f;
                if (sr.Read(sf) && std::isfinite(sf) && sf > 0.01f && sf < 100.0f)
                {
                    seqFreq = sf;
                }
            }

            for (const CtrlBlockEntry& e : entries)
            {
                if (e.nodeNameLow.empty()) continue;
                const auto pIt = priorityByNode.find(e.nodeNameLow);
                if (pIt != priorityByNode.end() && pIt->second >= seqPriority)
                {
                    continue;
                }
                const ParentSpaceSpin spin = ExtractSpinFromTransformInterpolator(nif, e.interpRef, seqFreq);
                if (spin.active)
                {
                    result[e.nodeNameLow] = spin;
                    priorityByNode[e.nodeNameLow] = seqPriority;
                }
            }
        }
    }

    return result;
}

void ReadAlphaProperty(const ParsedNifArchive& nif, std::int32_t alphaRef, NifMaterial& mat) noexcept
{
    if (alphaRef < 0 || static_cast<std::size_t>(alphaRef) >= nif.blocks.size() ||
        nif.blocks[static_cast<std::size_t>(alphaRef)].type != "NiAlphaProperty")
    {
        return;
    }

    NifCursor ar = nif.CursorFor(static_cast<std::size_t>(alphaRef));
    std::int32_t aName = -1;
    std::uint32_t aNumExtra = 0u;
    std::int32_t aCtrl = -1;
    std::uint16_t aFlags = 0u;
    std::uint8_t aThreshold = 128u;
    if (ar.Read(aName) && ar.Read(aNumExtra) && aNumExtra <= 4096u &&
        ar.Skip(static_cast<std::size_t>(aNumExtra) * 4u) &&
        ar.Read(aCtrl) && ar.Read(aFlags) && ar.Read(aThreshold))
    {
        mat.alphaBlendEnabled = (aFlags & kAlphaBlendMask) != 0u;
        mat.alphaTestEnabled = (aFlags & kAlphaTestMask) != 0u;
        mat.alphaTestThreshold = static_cast<float>(aThreshold) / 255.0f;
        mat.srcBlendMode = static_cast<std::uint8_t>((aFlags >> 1u) & 0xFu);
        mat.dstBlendMode = static_cast<std::uint8_t>((aFlags >> 5u) & 0xFu);
        mat.isAdditiveBlend = mat.alphaBlendEnabled && (mat.dstBlendMode == kAlphaBlendOne);
        mat.isPureAdditiveBlend = mat.isAdditiveBlend && (mat.srcBlendMode == kAlphaBlendOne);
    }
}

void ExtractEffectUvScroll(const ParsedNifArchive& nif, std::int32_t controllerRef, NifMaterial& mat) noexcept
{
    std::int32_t cur = controllerRef;
    for (int hop = 0; hop < 16 && cur >= 0 && static_cast<std::size_t>(cur) < nif.blocks.size(); ++hop)
    {
        const NifBlockInfo& b = nif.blocks[static_cast<std::size_t>(cur)];
        NifCursor cr = nif.CursorFor(static_cast<std::size_t>(cur));
        std::int32_t nextCtrl = -1;
        std::uint16_t flags = 0u;
        float freq = 1.0f, phase = 0.0f, startT = 0.0f, stopT = 0.0f;
        std::int32_t targetRef = -1;
        if (!cr.Read(nextCtrl) || !cr.Read(flags) || !cr.Read(freq) || !cr.Read(phase) ||
            !cr.Read(startT) || !cr.Read(stopT) || !cr.Read(targetRef))
        {
            break;
        }
        (void)flags;
        (void)phase;
        (void)startT;
        (void)stopT;
        (void)targetRef;

        if (b.type == "BSEffectShaderPropertyFloatController")
        {
            std::int32_t interpRef = -1;
            std::uint32_t controlledVar = 0u;
            if (cr.Read(interpRef) && cr.Read(controlledVar) &&
                (controlledVar == 6u || controlledVar == 8u) &&
                interpRef >= 0 && static_cast<std::size_t>(interpRef) < nif.blocks.size() &&
                nif.blocks[static_cast<std::size_t>(interpRef)].type == "NiFloatInterpolator")
            {
                NifCursor ir = nif.CursorFor(static_cast<std::size_t>(interpRef));
                float initVal = 0.0f;
                std::int32_t dataRef = -1;
                if (ir.Read(initVal) && ir.Read(dataRef) &&
                    dataRef >= 0 && static_cast<std::size_t>(dataRef) < nif.blocks.size() &&
                    nif.blocks[static_cast<std::size_t>(dataRef)].type == "NiFloatData")
                {
                    NifCursor dr = nif.CursorFor(static_cast<std::size_t>(dataRef));
                    std::uint32_t count = 0u;
                    float t0 = 0.0f, v0 = 0.0f, t1 = 0.0f, v1 = 0.0f;
                    if (ReadFloatKeyTrack(dr, count, t0, v0, t1, v1) && count >= 2u && (t1 - t0) > 1e-3f)
                    {
                        const float freqScale = (std::isfinite(freq) && freq > 0.01f && freq < 100.0f) ? freq : 1.0f;
                        const float speed = ((v1 - v0) / (t1 - t0)) * freqScale;
                        if (std::isfinite(speed) && std::abs(speed) < 50.0f)
                        {
                            mat.uvScrollSpeed[(controlledVar == 6u) ? 0 : 1] = speed;
                        }
                    }
                }
            }
        }
        cur = nextCtrl;
    }
}

[[nodiscard]] std::optional<NifMaterial> ReadEffectMaterial(
    const ParsedNifArchive& nif,
    std::int32_t shaderRef,
    std::int32_t alphaRef)
{
    NifCursor r = nif.CursorFor(static_cast<std::size_t>(shaderRef));
    std::int32_t nameIdx = -1;
    std::uint32_t numExtra = 0u;
    std::int32_t controller = -1;
    std::uint32_t f1 = 0u;
    std::uint32_t f2 = 0u;
    float uvOx = 0.0f, uvOy = 0.0f, uvSx = 1.0f, uvSy = 1.0f;
    std::string sourceTex;

    if (!r.Read(nameIdx) || !r.Read(numExtra)) return std::nullopt;
    if (numExtra > 4096u || !r.Skip(static_cast<std::size_t>(numExtra) * 4u)) return std::nullopt;
    if (!r.Read(controller) || !r.Read(f1) || !r.Read(f2)) return std::nullopt;
    if (!r.Read(uvOx) || !r.Read(uvOy) || !r.Read(uvSx) || !r.Read(uvSy) || !r.ReadSizedString(sourceTex))
    {
        return std::nullopt;
    }
    (void)nameIdx;

    NifMaterial mat{};
    mat.isEffectShader = true;
    mat.textureSlots[0] = NormalizeNifTexturePath(sourceTex);
    mat.uvOffset[0] = std::isfinite(uvOx) ? uvOx : 0.0f;
    mat.uvOffset[1] = std::isfinite(uvOy) ? uvOy : 0.0f;
    mat.uvScale[0] = (std::isfinite(uvSx) && std::abs(uvSx) > 1e-6f) ? uvSx : 1.0f;
    mat.uvScale[1] = (std::isfinite(uvSy) && std::abs(uvSy) > 1e-6f) ? uvSy : 1.0f;
    mat.doubleSided = (f2 & kSf2DoubleSided) != 0u;
    mat.vertexColorsEnabled = (f2 & kSf2VertexColors) != 0u;
    mat.hasEffectLighting = (f2 & kSf2EffectLighting) != 0u;
    mat.greyscaleToPaletteColor = (f1 & kSf1GreyscaleToPaletteColor) != 0u;
    mat.greyscaleToPaletteAlpha = (f1 & kSf1GreyscaleToPaletteAlpha) != 0u;
    mat.useFalloff = (f1 & kSf1Falloff) != 0u;
    mat.isRefraction = (f1 & (kSf1Refraction | kSf1FireRefraction)) != 0u;

    std::uint8_t texClamp = 3u, lightInf = 0u, envMinLod = 0u, unkByte = 0u;
    float falloffStartAngle = 0.0f, falloffStopAngle = 0.0f, falloffStartOp = 1.0f, falloffStopOp = 1.0f;
    float baseC[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
    float baseScale = 1.0f;
    float softDepth = 0.0f;
    if (r.Read(texClamp) && r.Read(lightInf) && r.Read(envMinLod) && r.Read(unkByte) &&
        r.Read(falloffStartAngle) && r.Read(falloffStopAngle) && r.Read(falloffStartOp) && r.Read(falloffStopOp) &&
        r.Read(baseC[0]) && r.Read(baseC[1]) && r.Read(baseC[2]) && r.Read(baseC[3]) &&
        r.Read(baseScale) && r.Read(softDepth))
    {
        (void)texClamp;
        (void)envMinLod;
        (void)unkByte;
        mat.falloffParams[0] = std::isfinite(falloffStartAngle) ? falloffStartAngle : 1.0f;
        mat.falloffParams[1] = std::isfinite(falloffStopAngle) ? falloffStopAngle : 0.0f;
        mat.falloffParams[2] = std::isfinite(falloffStartOp) ? std::clamp(falloffStartOp, 0.0f, 1.0f) : 1.0f;
        mat.falloffParams[3] = std::isfinite(falloffStopOp) ? std::clamp(falloffStopOp, 0.0f, 1.0f) : 1.0f;
        mat.lightingInfluence = static_cast<float>(lightInf) / 255.0f;
        for (int c = 0; c < 4; ++c)
        {
            mat.baseColor[c] = std::isfinite(baseC[c]) ? std::clamp(baseC[c], 0.0f, 4.0f) : 1.0f;
        }
        mat.baseColorScale = (std::isfinite(baseScale) && baseScale >= 0.0f) ? std::min(baseScale, 16.0f) : 1.0f;
        mat.softFalloffDepth = (std::isfinite(softDepth) && softDepth >= 0.0f) ? softDepth : 0.0f;
        mat.alpha = std::clamp(mat.baseColor[3], 0.0f, 1.0f);

        std::string greyTex;
        if (r.Remaining() >= 4u && r.ReadSizedString(greyTex) && !greyTex.empty())
        {
            mat.greyscaleTexPath = NormalizeNifTexturePath(greyTex);
        }
    }

    if (mat.textureSlots[0].empty() && mat.greyscaleTexPath.empty())
    {
        return std::nullopt;
    }

    ExtractEffectUvScroll(nif, controller, mat);
    ReadAlphaProperty(nif, alphaRef, mat);
    // Additive flames/glows (e.g. giantcampfire01burning.nif Flames) frequently carry lightInf=255
    // in the NIF while SLSF2_Effect_Lighting is OFF; keep unlit additive fire glowing at night!
    if (mat.isAdditiveBlend && !mat.hasEffectLighting)
    {
        mat.lightingInfluence = 0.0f;
    }
    mat.pbr.twoSided = mat.doubleSided;
    return mat;
}

[[nodiscard]] std::optional<NifMaterial> ReadMaterial(
    const ParsedNifArchive& nif,
    std::int32_t shaderRef,
    std::int32_t alphaRef,
    const TruePbrCatalog* pbrCatalog)
{
    if (shaderRef < 0 || static_cast<std::size_t>(shaderRef) >= nif.blocks.size())
    {
        return std::nullopt;
    }

    const NifBlockInfo& sb = nif.blocks[static_cast<std::size_t>(shaderRef)];
    if (sb.type == "BSEffectShaderProperty")
    {
        return ReadEffectMaterial(nif, shaderRef, alphaRef);
    }
    if (sb.type != "BSLightingShaderProperty")
    {
        return std::nullopt;
    }

    NifCursor r = nif.CursorFor(static_cast<std::size_t>(shaderRef));
    std::uint32_t shaderType = 0u;
    std::int32_t nameIdx = -1;
    std::uint32_t numExtra = 0u;
    std::int32_t controller = -1;
    std::uint32_t f1 = 0u;
    std::uint32_t f2 = 0u;
    float uvOx = 0.0f, uvOy = 0.0f, uvSx = 1.0f, uvSy = 1.0f;
    std::int32_t texSetRef = -1;

    if (!r.Read(shaderType) || !r.Read(nameIdx) || !r.Read(numExtra)) return std::nullopt;
    if (numExtra > 4096u || !r.Skip(static_cast<std::size_t>(numExtra) * 4u)) return std::nullopt;
    if (!r.Read(controller) || !r.Read(f1) || !r.Read(f2)) return std::nullopt;
    if (!r.Read(uvOx) || !r.Read(uvOy) || !r.Read(uvSx) || !r.Read(uvSy) || !r.Read(texSetRef))
    {
        return std::nullopt;
    }
    (void)nameIdx;
    (void)controller;

    NifMaterial mat{};
    mat.shaderType = shaderType;
    mat.uvOffset[0] = std::isfinite(uvOx) ? uvOx : 0.0f;
    mat.uvOffset[1] = std::isfinite(uvOy) ? uvOy : 0.0f;
    mat.uvScale[0] = (std::isfinite(uvSx) && std::abs(uvSx) > 1e-6f) ? uvSx : 1.0f;
    mat.uvScale[1] = (std::isfinite(uvSy) && std::abs(uvSy) > 1e-6f) ? uvSy : 1.0f;
    mat.doubleSided = (f2 & kSf2DoubleSided) != 0u;
    mat.vertexColorsEnabled = (f2 & kSf2VertexColors) != 0u;
    mat.vertexAlphaEnabled = (f1 & kSf1LightingVertexAlpha) != 0u;
    mat.hasTruePbrFlag = (f2 & kSf2TruePbr) != 0u;
    mat.isTreeAnim = (f2 & kSf2TreeAnim) != 0u;
    mat.isModelSpaceNormals = (f1 & kSf1ModelSpaceNormals) != 0u;
    mat.hasGlowMap = (f2 & kSf2GlowMap) != 0u || (shaderType == kShaderTypeGlow);
    mat.externalEmittance = (f1 & kSf1ExternalEmittance) != 0u;
    mat.ownEmit = (f1 & kSf1OwnEmit) != 0u;
    mat.isDecal = (f1 & (kSf1Decal | kSf1DynamicDecal)) != 0u;
    mat.isRefraction = (f1 & (kSf1Refraction | kSf1FireRefraction)) != 0u;

    // Trailing BSLightingShaderProperty fields (BS v83 & v100, immediately after texSetRef):
    //   emissiveColor (float3, 12B), emissiveMultiple (float, 4B),
    //   textureClampMode (uint32, 4B), alpha (float, 4B), ...
    // Parsed optionally so minimal synthetic test blocks ending at texSetRef stay valid.
    if (r.Remaining() >= 16u)
    {
        float emR = 0.0f, emG = 0.0f, emB = 0.0f, emMult = 0.0f;
        if (r.Read(emR) && r.Read(emG) && r.Read(emB) && r.Read(emMult))
        {
            const auto sanitizeNonNeg = [](float v) noexcept -> float {
                return (std::isfinite(v) && v > 0.0f) ? v : 0.0f;
            };
            mat.emissiveColor = { sanitizeNonNeg(emR), sanitizeNonNeg(emG), sanitizeNonNeg(emB) };
            mat.emissiveMultiple = sanitizeNonNeg(emMult);
        }
    }
    if (r.Remaining() >= 8u)
    {
        std::uint32_t texClampMode = 0u;
        float matAlpha = 1.0f;
        if (r.Read(texClampMode) && r.Read(matAlpha))
        {
            (void)texClampMode;
            mat.alpha = std::isfinite(matAlpha) ? std::clamp(matAlpha, 0.0f, 1.0f) : 1.0f;
        }
    }

    if (texSetRef >= 0 && static_cast<std::size_t>(texSetRef) < nif.blocks.size() &&
        nif.blocks[static_cast<std::size_t>(texSetRef)].type == "BSShaderTextureSet")
    {
        NifCursor tr = nif.CursorFor(static_cast<std::size_t>(texSetRef));
        std::uint32_t texCount = 0u;
        if (tr.Read(texCount))
        {
            const std::uint32_t capped = std::min<std::uint32_t>(texCount, 16u);
            for (std::uint32_t i = 0; i < capped; ++i)
            {
                std::string rawTex;
                if (!tr.ReadSizedString(rawTex)) break;
                if (i < mat.textureSlots.size())
                {
                    if (i == 1u && IsNormalMarker(rawTex))
                    {
                        mat.textureSlots[i].clear();
                    }
                    else
                    {
                        mat.textureSlots[i] = NormalizeNifTexturePath(rawTex);
                    }
                }
            }
        }
    }

    if (mat.textureSlots[0].empty())
    {
        return std::nullopt;
    }

    ReadAlphaProperty(nif, alphaRef, mat);

    // Apply TruePBR / PBRNifPatcher catalog rules + slot6/slot2 RMAOS resolution.
    mat.pbr.twoSided = mat.doubleSided;
    mat.pbr.isFoliage = mat.alphaTestEnabled || mat.isTreeAnim;
    mat.pbr.alphaCutoff = mat.alphaTestEnabled ? mat.alphaTestThreshold : 0.5f;

    // ParallaxGen / Complex Material meshes explicitly use EnvMap (shaderType=1) with an env/mask
    // texture in slots 4/5 and kSf2TruePbr == 0. Never let unrelated PBRNifPatcher JSONs hijack
    // those non-PBR Complex Material meshes into a different mod's PBR diffuse/shading path.
    const bool isExplicitComplexMaterial =
        !mat.hasTruePbrFlag &&
        mat.shaderType == kShaderTypeEnvMap &&
        !IsPbrTexturePath(mat.textureSlots[0]) &&
        (!mat.textureSlots[4].empty() || !mat.textureSlots[5].empty());

    std::string explicitRmaos;
    if (pbrCatalog && !isExplicitComplexMaterial)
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
            explicitRmaos = rule->rmaosPath;
        }
    }

    mat.pbr.rmaosPath = ResolveRmaosTexturePath(mat, explicitRmaos);
    if (mat.hasTruePbrFlag || !mat.pbr.rmaosPath.empty())
    {
        mat.pbr.isTruePbr = true;
    }

    return mat;
}

void ComputeFallbackFaceNormals(NifSubmesh& submesh)
{
    std::vector<Vec3> accum(submesh.vertices.size(), Vec3{ 0.0f, 0.0f, 0.0f });
    for (std::size_t i = 0; i + 2u < submesh.indices.size(); i += 3u)
    {
        const std::uint32_t i0 = submesh.indices[i + 0u];
        const std::uint32_t i1 = submesh.indices[i + 1u];
        const std::uint32_t i2 = submesh.indices[i + 2u];
        const Vec3 fn = Cross(
            submesh.vertices[i1].position - submesh.vertices[i0].position,
            submesh.vertices[i2].position - submesh.vertices[i0].position);
        accum[i0] = accum[i0] + fn;
        accum[i1] = accum[i1] + fn;
        accum[i2] = accum[i2] + fn;
    }
    for (std::size_t i = 0; i < submesh.vertices.size(); ++i)
    {
        submesh.vertices[i].normal = Normalize(accum[i], { 0.0f, 0.0f, 1.0f });
    }
}

void FinalizeSubmeshTransformAndBounds(
    NifSubmesh& submesh,
    const AffineTransform& worldTransform,
    bool recomputeNormals)
{
    if (recomputeNormals)
    {
        ComputeFallbackFaceNormals(submesh);
    }

    submesh.bounds = {};
    for (NifVertex& v : submesh.vertices)
    {
        v.position = worldTransform.TransformPoint(v.position);
        v.normal = worldTransform.TransformDirection(v.normal);
        v.uv.x = v.uv.x * submesh.material.uvScale[0] + submesh.material.uvOffset[0];
        v.uv.y = v.uv.y * submesh.material.uvScale[1] + submesh.material.uvOffset[1];
        submesh.bounds.Expand(v.position);
    }
}

void ReadSseShape(
    const ParsedNifArchive& nif,
    std::size_t blockIdx,
    const AffineTransform& parentTransform,
    const SpinAnimationInfo& activeSpin,
    bool insideBillboard,
    const TruePbrCatalog* pbrCatalog,
    std::vector<NifSubmesh>& outSubmeshes)
{
    NifCursor r = nif.CursorFor(blockIdx);
    AvObjectHeader av{};
    if (!ReadAvObject(nif, r, av) || (av.flags & 1u) != 0u || av.zeroScale || IsSkippedHelperShapeName(av.name))
    {
        return;
    }

    if (!r.Skip(16u)) return; // bounding sphere
    std::int32_t skinRef = -1;
    std::int32_t shaderRef = -1;
    std::int32_t alphaRef = -1;
    std::uint64_t desc = 0ull;
    std::uint16_t numTris = 0u;
    std::uint16_t numVerts = 0u;
    std::uint32_t dataSize = 0u;
    if (!r.Read(skinRef) || !r.Read(shaderRef) || !r.Read(alphaRef) ||
        !r.Read(desc) || !r.Read(numTris) || !r.Read(numVerts) || !r.Read(dataSize))
    {
        return;
    }
    (void)skinRef;

    if (numVerts == 0u || numTris == 0u || dataSize == 0u)
    {
        return;
    }

    const auto matOpt = ReadMaterial(nif, shaderRef, alphaRef, pbrCatalog);
    if (!matOpt)
    {
        return;
    }

    const std::uint32_t attrs = static_cast<std::uint32_t>(desc >> 44u);
    const std::size_t vertexSize = static_cast<std::size_t>(desc & 0xFu) * 4u;
    const bool hasPos = (attrs & 0x1u) != 0u;
    const bool hasUV = (attrs & 0x2u) != 0u;
    const bool hasNormal = (attrs & 0x8u) != 0u;
    const bool hasTangent = (attrs & 0x18u) == 0x18u;
    const bool hasColor = (attrs & 0x20u) != 0u;
    const bool hasSkin = (attrs & 0x40u) != 0u;
    const bool hasEye = (attrs & 0x100u) != 0u;

    const bool isDynamic = nif.blocks[blockIdx].type == "BSDynamicTriShape";
    if ((!hasPos && !isDynamic) || vertexSize == 0u)
    {
        return;
    }

    const std::size_t expectedDataSize =
        vertexSize * static_cast<std::size_t>(numVerts) + static_cast<std::size_t>(numTris) * 6u;
    if (dataSize < expectedDataSize || r.Remaining() < dataSize)
    {
        return;
    }

    const std::size_t dataStart = r.Pos();
    NifSubmesh submesh{};
    submesh.name = av.name;
    submesh.material = *matOpt;
    submesh.material.isBillboard = insideBillboard;
    submesh.vertices.resize(numVerts);
    submesh.indices.resize(static_cast<std::size_t>(numTris) * 3u);

    for (std::uint16_t i = 0u; i < numVerts; ++i)
    {
        const std::size_t vStart = r.Pos();
        NifVertex& v = submesh.vertices[i];

        if (hasPos)
        {
            if (!r.Read(v.position.x) || !r.Read(v.position.y) || !r.Read(v.position.z) || !r.Skip(4u))
            {
                return;
            }
        }
        if (hasUV)
        {
            std::uint16_t hu = 0u, hv = 0u;
            if (!r.Read(hu) || !r.Read(hv)) return;
            v.uv = { HalfToFloat(hu), HalfToFloat(hv) };
        }
        if (hasNormal)
        {
            std::uint8_t nb[4]{};
            if (!r.Read(nb)) return;
            v.normal = Normalize({ DecodeSignedByte(nb[0]), DecodeSignedByte(nb[1]), DecodeSignedByte(nb[2]) });
        }
        if (hasTangent)
        {
            if (!r.Skip(4u)) return;
        }
        if (hasColor)
        {
            std::uint8_t cb[4]{};
            if (!r.Read(cb)) return;
            v.color = {
                static_cast<float>(cb[0]) / 255.0f,
                static_cast<float>(cb[1]) / 255.0f,
                static_cast<float>(cb[2]) / 255.0f,
                static_cast<float>(cb[3]) / 255.0f
            };
        }
        if (hasSkin && !r.Skip(12u)) return;
        if (hasEye && !r.Skip(4u)) return;

        if (!r.Seek(vStart + vertexSize)) return;
    }

    for (std::size_t i = 0; i < submesh.indices.size(); ++i)
    {
        std::uint16_t idx = 0u;
        if (!r.Read(idx) || idx >= numVerts) return;
        submesh.indices[i] = idx;
    }

    if (isDynamic)
    {
        if (!r.Seek(dataStart + dataSize)) return;
        std::uint32_t particleDataSize = 0u;
        if (!r.Read(particleDataSize)) return;
        if (particleDataSize != 0u)
        {
            if (!r.Skip(static_cast<std::size_t>(numVerts) * 12u + static_cast<std::size_t>(numTris) * 6u))
            {
                return;
            }
        }
        std::uint32_t dynBytes = 0u;
        if (!r.Read(dynBytes) || dynBytes != static_cast<std::uint32_t>(numVerts) * 16u) return;
        for (std::uint16_t i = 0u; i < numVerts; ++i)
        {
            Vec3 p{};
            float pad = 0.0f;
            if (!r.Read(p.x) || !r.Read(p.y) || !r.Read(p.z) || !r.Read(pad)) return;
            submesh.vertices[i].position = p;
        }
    }

    const AffineTransform world = AffineTransform::Compose(parentTransform, av.local);
    FinalizeSubmeshTransformAndBounds(submesh, world, !hasNormal);
    submesh.spinAnim = activeSpin;
    if (submesh.bounds.IsValid())
    {
        outSubmeshes.push_back(std::move(submesh));
    }
}

void ReadLeShape(
    const ParsedNifArchive& nif,
    std::size_t blockIdx,
    const AffineTransform& parentTransform,
    const SpinAnimationInfo& activeSpin,
    bool insideBillboard,
    const TruePbrCatalog* pbrCatalog,
    std::vector<NifSubmesh>& outSubmeshes)
{
    NifCursor r = nif.CursorFor(blockIdx);
    AvObjectHeader av{};
    if (!ReadAvObject(nif, r, av) || (av.flags & 1u) != 0u || av.zeroScale || IsSkippedHelperShapeName(av.name))
    {
        return;
    }

    std::int32_t dataRef = -1;
    std::int32_t skinRef = -1;
    std::uint32_t numMaterials = 0u;
    std::int32_t activeMat = -1;
    std::uint8_t matNeedsUpdate = 0u;
    std::int32_t shaderRef = -1;
    std::int32_t alphaRef = -1;

    if (!r.Read(dataRef) || !r.Read(skinRef) || !r.Read(numMaterials)) return;
    if (numMaterials > 4096u || !r.Skip(static_cast<std::size_t>(numMaterials) * 8u)) return;
    if (!r.Read(activeMat) || !r.Read(matNeedsUpdate) || !r.Read(shaderRef) || !r.Read(alphaRef)) return;
    (void)skinRef;
    (void)activeMat;
    (void)matNeedsUpdate;

    const bool isStrips = nif.blocks[blockIdx].type == "NiTriStrips";
    if (dataRef < 0 || static_cast<std::size_t>(dataRef) >= nif.blocks.size())
    {
        return;
    }
    const std::string_view expectedDataType = isStrips ? "NiTriStripsData" : "NiTriShapeData";
    if (nif.blocks[static_cast<std::size_t>(dataRef)].type != expectedDataType)
    {
        return;
    }

    const auto matOpt = ReadMaterial(nif, shaderRef, alphaRef, pbrCatalog);
    if (!matOpt)
    {
        return;
    }

    NifCursor d = nif.CursorFor(static_cast<std::size_t>(dataRef));
    std::int32_t groupId = 0;
    std::uint16_t numVerts = 0u;
    std::uint8_t keepFlags = 0u, compressFlags = 0u, hasVerts = 0u;
    if (!d.Read(groupId) || !d.Read(numVerts) || !d.Read(keepFlags) ||
        !d.Read(compressFlags) || !d.Read(hasVerts) || numVerts == 0u || hasVerts == 0u)
    {
        return;
    }

    NifSubmesh submesh{};
    submesh.name = av.name;
    submesh.material = *matOpt;
    submesh.material.isBillboard = insideBillboard;
    submesh.vertices.resize(numVerts);

    for (std::uint16_t i = 0u; i < numVerts; ++i)
    {
        if (!d.Read(submesh.vertices[i].position.x) ||
            !d.Read(submesh.vertices[i].position.y) ||
            !d.Read(submesh.vertices[i].position.z))
        {
            return;
        }
    }

    std::uint16_t vectorFlags = 0u;
    std::uint32_t materialCrc = 0u;
    std::uint8_t hasNormals = 0u;
    if (!d.Read(vectorFlags) || !d.Read(materialCrc) || !d.Read(hasNormals)) return;
    (void)materialCrc;

    if (hasNormals != 0u)
    {
        for (std::uint16_t i = 0u; i < numVerts; ++i)
        {
            Vec3 n{};
            if (!d.Read(n.x) || !d.Read(n.y) || !d.Read(n.z)) return;
            submesh.vertices[i].normal = Normalize(n);
        }
        if ((vectorFlags & 0x1000u) != 0u)
        {
            // Skip tangents + bitangents (2 * numVerts * 12 bytes)
            if (!d.Skip(static_cast<std::size_t>(numVerts) * 24u)) return;
        }
    }

    if (!d.Skip(16u)) return; // bounding sphere

    std::uint8_t hasColors = 0u;
    if (!d.Read(hasColors)) return;
    if (hasColors != 0u)
    {
        const auto sanitizeColor = [](float c) noexcept -> float {
            return std::isfinite(c) ? std::clamp(c, 0.0f, 1.0f) : 1.0f;
        };
        for (std::uint16_t i = 0u; i < numVerts; ++i)
        {
            float cr = 1.0f, cg = 1.0f, cb = 1.0f, ca = 1.0f;
            if (!d.Read(cr) || !d.Read(cg) || !d.Read(cb) || !d.Read(ca))
            {
                return;
            }
            submesh.vertices[i].color = {
                sanitizeColor(cr),
                sanitizeColor(cg),
                sanitizeColor(cb),
                sanitizeColor(ca)
            };
        }
    }

    const int numUvSets = vectorFlags & 1;
    for (int set = 0; set < numUvSets; ++set)
    {
        for (std::uint16_t i = 0u; i < numVerts; ++i)
        {
            Vec2 uv{};
            if (!d.Read(uv.x) || !d.Read(uv.y)) return;
            if (set == 0)
            {
                submesh.vertices[i].uv = uv;
            }
        }
    }

    if (!d.Skip(6u)) return; // consistency flags (u16) + additional data (i32)

    std::uint16_t numTris = 0u;
    if (!d.Read(numTris) || numTris == 0u) return;

    if (isStrips)
    {
        std::uint16_t numStrips = 0u;
        if (!d.Read(numStrips)) return;
        std::vector<std::uint16_t> stripLens(numStrips);
        for (std::uint16_t s = 0u; s < numStrips; ++s)
        {
            if (!d.Read(stripLens[s])) return;
        }
        std::uint8_t hasPoints = 0u;
        if (!d.Read(hasPoints) || hasPoints == 0u) return;
        for (const std::uint16_t len : stripLens)
        {
            std::vector<std::uint16_t> strip(len);
            for (std::uint16_t k = 0u; k < len; ++k)
            {
                if (!d.Read(strip[k]) || strip[k] >= numVerts) return;
            }
            for (std::uint16_t k = 2u; k < len; ++k)
            {
                const std::uint16_t a = strip[k - 2u];
                const std::uint16_t b = (k & 1u) != 0u ? strip[k] : strip[k - 1u];
                const std::uint16_t c = (k & 1u) != 0u ? strip[k - 1u] : strip[k];
                if (a != b && b != c && a != c)
                {
                    submesh.indices.push_back(a);
                    submesh.indices.push_back(b);
                    submesh.indices.push_back(c);
                }
            }
        }
    }
    else
    {
        std::uint32_t numTriPoints = 0u;
        std::uint8_t hasTris = 0u;
        if (!d.Read(numTriPoints) || !d.Read(hasTris) || hasTris == 0u ||
            numTriPoints != static_cast<std::uint32_t>(numTris) * 3u)
        {
            return;
        }
        submesh.indices.resize(numTriPoints);
        for (std::uint32_t i = 0u; i < numTriPoints; ++i)
        {
            std::uint16_t idx = 0u;
            if (!d.Read(idx) || idx >= numVerts) return;
            submesh.indices[i] = idx;
        }
    }

    if (submesh.indices.empty())
    {
        return;
    }

    const AffineTransform world = AffineTransform::Compose(parentTransform, av.local);
    FinalizeSubmeshTransformAndBounds(submesh, world, hasNormals == 0u);
    submesh.spinAnim = activeSpin;
    if (submesh.bounds.IsValid())
    {
        outSubmeshes.push_back(std::move(submesh));
    }
}

// Gamebryo's NiStream::LinkObject links blocks in ascending block-index order and calls
// NiNode::AttachChild(child). Because NiAVObject has only a single `parent` pointer, any block
// accidentally referenced by two parents (e.g. NifSkope-edited giantcampfire01burning.nif where
// Wood:2 sits under both an offset NiNode 'Wood' and a later BSOrderedNode 'OrderedRenderingNode')
// is detached from the earlier parent and owned exclusively by the LAST parent in block-index order.
[[nodiscard]] std::vector<std::int32_t> ResolveGamebryoCanonicalParents(const ParsedNifArchive& nif)
{
    const std::size_t n = nif.blocks.size();
    std::vector<std::int32_t> canonicalParent(n, -1);
    std::vector<std::uint8_t> reachable(n, 0u);
    std::vector<std::int32_t> stack;
    stack.reserve(std::min<std::size_t>(n, 64u));

    for (const std::int32_t root : nif.roots)
    {
        if (root >= 0 && static_cast<std::size_t>(root) < n && !reachable[static_cast<std::size_t>(root)])
        {
            reachable[static_cast<std::size_t>(root)] = 1u;
            stack.push_back(root);
        }
    }

    auto readNodeChildren = [&](std::size_t bi, std::vector<std::int32_t>& outChildren) -> bool {
        outChildren.clear();
        if (!IsNodeBlockType(nif.blocks[bi].type))
        {
            return false;
        }
        NifCursor r = nif.CursorFor(bi);
        AvObjectHeader av{};
        std::uint32_t childCount = 0u;
        if (!ReadAvObject(nif, r, av) || !r.Read(childCount) || childCount > 4096u)
        {
            return false;
        }
        outChildren.resize(childCount);
        for (std::uint32_t i = 0u; i < childCount; ++i)
        {
            if (!r.Read(outChildren[i]))
            {
                outChildren.clear();
                return false;
            }
        }
        return true;
    };

    std::vector<std::int32_t> children;
    while (!stack.empty())
    {
        const std::size_t cur = static_cast<std::size_t>(stack.back());
        stack.pop_back();
        if (!readNodeChildren(cur, children))
        {
            continue;
        }
        for (const std::int32_t child : children)
        {
            if (child >= 0 && static_cast<std::size_t>(child) < n && !reachable[static_cast<std::size_t>(child)])
            {
                reachable[static_cast<std::size_t>(child)] = 1u;
                stack.push_back(child);
            }
        }
    }

    for (std::size_t bi = 0u; bi < n; ++bi)
    {
        if (!reachable[bi] || !readNodeChildren(bi, children))
        {
            continue;
        }
        for (const std::int32_t child : children)
        {
            if (child >= 0 && static_cast<std::size_t>(child) < n && static_cast<std::size_t>(child) != bi)
            {
                canonicalParent[static_cast<std::size_t>(child)] = static_cast<std::int32_t>(bi);
            }
        }
    }

    return canonicalParent;
}

void WalkNifGraph(
    const ParsedNifArchive& nif,
    std::int32_t blockIdx,
    const AffineTransform& parentTransform,
    const SpinAnimationInfo& inheritedSpin,
    bool insideBillboard,
    const std::vector<std::int32_t>& canonicalParent,
    const std::unordered_map<std::string, ParentSpaceSpin>& seqSpins,
    const TruePbrCatalog* pbrCatalog,
    std::vector<NifSubmesh>& outSubmeshes,
    std::vector<std::uint8_t>& visitedBlocks,
    std::unordered_set<std::int32_t>& activePath,
    std::uint32_t& totalVisits,
    int depth)
{
    if (blockIdx < 0 || static_cast<std::size_t>(blockIdx) >= nif.blocks.size()) return;
    const std::size_t uIdx = static_cast<std::size_t>(blockIdx);
    if (depth > 128 || ++totalVisits > 32768u || visitedBlocks[uIdx] != 0u || !activePath.insert(blockIdx).second) return;
    visitedBlocks[uIdx] = 1u;

    const std::string_view type = nif.blocks[uIdx].type;
    if (IsNodeBlockType(type))
    {
        NifCursor r = nif.CursorFor(uIdx);
        AvObjectHeader av{};
        std::uint32_t childCount = 0u;
        if (ReadAvObject(nif, r, av) && (av.flags & 1u) == 0u && !av.zeroScale && !IsSkippedHelperShapeName(av.name) &&
            r.Read(childCount) && childCount <= 4096u)
        {
            std::vector<std::int32_t> children(childCount);
            bool ok = true;
            for (std::uint32_t i = 0u; i < childCount; ++i)
            {
                if (!r.Read(children[i]))
                {
                    ok = false;
                    break;
                }
            }

            bool isSwitchNode = false;
            std::int32_t switchActiveIdx = -1;
            if (ok && (type == "NiSwitchNode" || type == "NiLODNode"))
            {
                std::uint32_t effectCount = 0u;
                std::uint16_t switchFlags = 0u;
                std::int32_t activeIdx = -1;
                if (r.Read(effectCount) && effectCount <= 1024u &&
                    r.Skip(static_cast<std::size_t>(effectCount) * 4u) &&
                    r.Read(switchFlags) && r.Read(activeIdx))
                {
                    isSwitchNode = true;
                    switchActiveIdx = activeIdx;
                }
            }

            if (ok)
            {
                const AffineTransform world = AffineTransform::Compose(parentTransform, av.local);
                const bool childBillboard = insideBillboard || (type == "NiBillboardNode");

                // Resolve spin animation on this NiNode (direct NiTransformController or NiControllerSequence target).
                SpinAnimationInfo nodeSpin = inheritedSpin;
                if (!nodeSpin.active)
                {
                    ParentSpaceSpin ps = ExtractDirectNodeSpin(nif, av.controllerRef);
                    if (!ps.active && !av.name.empty() && !seqSpins.empty())
                    {
                        if (const auto sIt = seqSpins.find(LowerAsciiNif(av.name)); sIt != seqSpins.end())
                        {
                            ps = sIt->second;
                        }
                    }
                    if (ps.active)
                    {
                        nodeSpin.active = true;
                        nodeSpin.pivot = world.t;
                        nodeSpin.axis = Normalize(parentTransform.TransformDirection(ps.axis), { 0.0f, 0.0f, 1.0f });
                        nodeSpin.angularSpeedRadPerSec = ps.angularSpeedRadPerSec;
                    }
                }

                auto canVisitChild = [&](std::int32_t child) noexcept -> bool {
                    if (child < 0 || static_cast<std::size_t>(child) >= canonicalParent.size())
                    {
                        return false;
                    }
                    return canonicalParent[static_cast<std::size_t>(child)] == blockIdx;
                };

                if (isSwitchNode)
                {
                    const std::size_t beforeCount = outSubmeshes.size();
                    if (switchActiveIdx >= 0 && static_cast<std::uint32_t>(switchActiveIdx) < childCount)
                    {
                        const std::int32_t activeChild = children[static_cast<std::size_t>(switchActiveIdx)];
                        if (canVisitChild(activeChild))
                        {
                            WalkNifGraph(
                                nif,
                                activeChild,
                                world,
                                nodeSpin,
                                childBillboard,
                                canonicalParent,
                                seqSpins,
                                pbrCatalog,
                                outSubmeshes,
                                visitedBlocks,
                                activePath,
                                totalVisits,
                                depth + 1);
                        }
                    }
                    if (outSubmeshes.size() == beforeCount)
                    {
                        for (std::uint32_t i = 0u; i < childCount; ++i)
                        {
                            if (static_cast<std::int32_t>(i) == switchActiveIdx || !canVisitChild(children[i]))
                            {
                                continue;
                            }
                            WalkNifGraph(
                                nif,
                                children[i],
                                world,
                                nodeSpin,
                                childBillboard,
                                canonicalParent,
                                seqSpins,
                                pbrCatalog,
                                outSubmeshes,
                                visitedBlocks,
                                activePath,
                                totalVisits,
                                depth + 1);
                            if (outSubmeshes.size() > beforeCount)
                            {
                                break;
                            }
                        }
                    }
                }
                else
                {
                    for (const std::int32_t child : children)
                    {
                        if (!canVisitChild(child))
                        {
                            continue;
                        }
                        WalkNifGraph(nif, child, world, nodeSpin, childBillboard, canonicalParent, seqSpins, pbrCatalog, outSubmeshes, visitedBlocks, activePath, totalVisits, depth + 1);
                    }
                }
            }
        }
    }
    else if (IsSseShapeBlockType(type))
    {
        ReadSseShape(nif, uIdx, parentTransform, inheritedSpin, insideBillboard, pbrCatalog, outSubmeshes);
    }
    else if (IsLeShapeBlockType(type))
    {
        ReadLeShape(nif, uIdx, parentTransform, inheritedSpin, insideBillboard, pbrCatalog, outSubmeshes);
    }

    activePath.erase(blockIdx);
}
} // namespace

std::string ResolveRmaosTexturePath(
    const NifMaterial& material,
    std::string_view explicitPbrRmaos)
{
    if (!explicitPbrRmaos.empty())
    {
        return NormalizeVfsPath(explicitPbrRmaos);
    }

    // PenguLOD lesson #2: PBR-patched NIFs place RMAOS in either slot 6 (backlight/PBR)
    // or slot 2 (glow/emissive slot repurposed for RMAOS).
    const std::string slot6 = NormalizeVfsPath(material.textureSlots[6]);
    if (!slot6.empty() && EndsWith(slot6, "_rmaos.dds"))
    {
        return slot6;
    }

    const std::string slot2 = NormalizeVfsPath(material.textureSlots[2]);
    if (!slot2.empty() && EndsWith(slot2, "_rmaos.dds"))
    {
        return slot2;
    }

    if (material.pbr.isTruePbr && !slot6.empty())
    {
        return slot6;
    }
    return {};
}

std::optional<NifModel> NifLoader::LoadFromMemory(
    std::span<const std::uint8_t> bytes,
    std::string_view sourcePath,
    const TruePbrCatalog* pbrCatalog) const
{
    if (bytes.size() < 48u)
    {
        return std::nullopt;
    }

    // 1. Parse header line ending in '\n'
    std::size_t nl = 0u;
    const std::size_t maxHeaderLine = std::min<std::size_t>(bytes.size(), 64u);
    while (nl < maxHeaderLine && bytes[nl] != '\n')
    {
        ++nl;
    }
    if (nl >= maxHeaderLine)
    {
        return std::nullopt;
    }
    const std::string_view headerLine(reinterpret_cast<const char*>(bytes.data()), nl);
    if (headerLine.substr(0, 20) != "Gamebryo File Format")
    {
        return std::nullopt;
    }

    NifCursor r(bytes, 0u, bytes.size());
    if (!r.Seek(nl + 1u)) return std::nullopt;

    std::uint32_t version = 0u;
    std::uint8_t endian = 0u;
    std::uint32_t userVersion = 0u;
    std::uint32_t numBlocks = 0u;
    std::uint32_t bsVersion = 0u;
    if (!r.Read(version) || !r.Read(endian) || !r.Read(userVersion) ||
        !r.Read(numBlocks) || !r.Read(bsVersion))
    {
        return std::nullopt;
    }
    if (version != kNifVersion20207 || endian != 1u || userVersion != kNifUserVersion ||
        (bsVersion != kNifBsVersionSse && bsVersion != kNifBsVersionLe) || numBlocks > 100000u)
    {
        return std::nullopt;
    }

    // Export strings (author, process script, export script)
    if (!r.SkipExportString() || !r.SkipExportString() || !r.SkipExportString())
    {
        return std::nullopt;
    }

    std::uint16_t numTypes = 0u;
    if (!r.Read(numTypes) || numTypes == 0u) return std::nullopt;
    std::vector<std::string> blockTypes(numTypes);
    for (std::uint16_t i = 0u; i < numTypes; ++i)
    {
        if (!r.ReadSizedString(blockTypes[i])) return std::nullopt;
    }

    std::vector<std::uint16_t> typeIndices(numBlocks);
    for (std::uint32_t i = 0u; i < numBlocks; ++i)
    {
        if (!r.Read(typeIndices[i])) return std::nullopt;
    }
    std::vector<std::uint32_t> blockSizes(numBlocks);
    for (std::uint32_t i = 0u; i < numBlocks; ++i)
    {
        if (!r.Read(blockSizes[i])) return std::nullopt;
    }

    std::uint32_t numStrings = 0u;
    std::uint32_t maxStringLen = 0u;
    if (!r.Read(numStrings) || !r.Read(maxStringLen) || numStrings > 500000u)
    {
        return std::nullopt;
    }
    (void)maxStringLen;

    ParsedNifArchive nif{};
    nif.bytes = bytes;
    nif.bsVersion = bsVersion;
    nif.strings.resize(numStrings);
    for (std::uint32_t i = 0u; i < numStrings; ++i)
    {
        if (!r.ReadSizedString(nif.strings[i])) return std::nullopt;
    }

    std::uint32_t numGroups = 0u;
    if (!r.Read(numGroups) || numGroups > 100000u || !r.Skip(static_cast<std::size_t>(numGroups) * 4u))
    {
        return std::nullopt;
    }

    nif.blocks.reserve(numBlocks);
    std::size_t blockOffset = r.Pos();
    for (std::uint32_t i = 0u; i < numBlocks; ++i)
    {
        const std::uint16_t tIdx = typeIndices[i] & 0x7FFFu;
        if (tIdx >= blockTypes.size() || blockSizes[i] > bytes.size() - blockOffset)
        {
            return std::nullopt;
        }
        nif.blocks.push_back({ blockTypes[tIdx], blockOffset, blockSizes[i] });
        blockOffset += blockSizes[i];
    }

    if (!r.Seek(blockOffset)) return std::nullopt;
    if (r.Remaining() >= 4u)
    {
        std::uint32_t numRoots = 0u;
        if (r.Read(numRoots) && numRoots <= 4096u)
        {
            nif.roots.resize(numRoots);
            for (std::uint32_t i = 0u; i < numRoots; ++i)
            {
                if (!r.Read(nif.roots[i]))
                {
                    nif.roots.resize(i);
                    break;
                }
            }
        }
    }
    if (nif.roots.empty() && !nif.blocks.empty())
    {
        nif.roots.push_back(0);
    }

    NifModel model{};
    model.sourcePath = NormalizeVfsPath(sourcePath);
    model.bsVersion = bsVersion;

    const auto canonicalParent = ResolveGamebryoCanonicalParents(nif);
    const auto seqSpins = CollectControllerManagerSpins(nif);
    const SpinAnimationInfo noSpin{};
    std::vector<std::uint8_t> visitedBlocks(nif.blocks.size(), 0u);
    std::unordered_set<std::int32_t> activePath;
    std::uint32_t totalVisits = 0u;
    for (const std::int32_t root : nif.roots)
    {
        if (root >= 0 && static_cast<std::size_t>(root) < canonicalParent.size() &&
            canonicalParent[static_cast<std::size_t>(root)] != -1)
        {
            continue;
        }
        WalkNifGraph(
            nif,
            root,
            AffineTransform{},
            noSpin,
            false,
            canonicalParent,
            seqSpins,
            pbrCatalog,
            model.submeshes,
            visitedBlocks,
            activePath,
            totalVisits,
            0);
    }

    for (const NifSubmesh& sm : model.submeshes)
    {
        if (sm.bounds.IsValid() && !sm.material.isRefraction && !sm.material.isBillboard)
        {
            model.bounds.Expand(sm.bounds.min);
            model.bounds.Expand(sm.bounds.max);
        }
    }
    if (!model.bounds.IsValid())
    {
        for (const NifSubmesh& sm : model.submeshes)
        {
            if (sm.bounds.IsValid() && !sm.material.isRefraction)
            {
                model.bounds.Expand(sm.bounds.min);
                model.bounds.Expand(sm.bounds.max);
            }
        }
    }

    return model;
}

std::optional<NifModel> NifLoader::LoadFromVfs(
    const VirtualFileSystem& vfs,
    std::string_view vfsPath,
    const TruePbrCatalog* pbrCatalog) const
{
    const auto bytes = vfs.ReadFile(vfsPath);
    if (!bytes)
    {
        return std::nullopt;
    }
    return LoadFromMemory(*bytes, vfsPath, pbrCatalog);
}

} // namespace streamlod
