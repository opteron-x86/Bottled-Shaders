#include "streamlod/GrassCacheReader.h"

#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>

#include "streamlod/BsaArchive.h"

namespace streamlod
{
namespace
{
class CgidReader
{
public:
    explicit CgidReader(std::span<const std::uint8_t> data) noexcept
        : data_(data)
    {
    }

    template <typename T>
    [[nodiscard]] bool ReadPod(T& out) noexcept
    {
        static_assert(std::is_trivially_copyable_v<T>);
        if (sizeof(T) > Remaining())
        {
            return false;
        }
        std::memcpy(&out, data_.data() + offset_, sizeof(T));
        offset_ += sizeof(T);
        return true;
    }

    [[nodiscard]] bool ReadBytes(void* dst, std::size_t len) noexcept
    {
        if (len > Remaining())
        {
            return false;
        }
        if (len > 0u)
        {
            std::memcpy(dst, data_.data() + offset_, len);
            offset_ += len;
        }
        return true;
    }

    [[nodiscard]] bool Skip(std::size_t len) noexcept
    {
        if (len > Remaining())
        {
            return false;
        }
        offset_ += len;
        return true;
    }

    [[nodiscard]] std::size_t Remaining() const noexcept { return data_.size() - offset_; }
    [[nodiscard]] bool AtEnd() const noexcept { return offset_ == data_.size(); }

private:
    std::span<const std::uint8_t> data_;
    std::size_t offset_ = 0u;
};

template <typename T>
void AppendPod(std::vector<std::uint8_t>& out, const T& v)
{
    static_assert(std::is_trivially_copyable_v<T>);
    const auto* b = reinterpret_cast<const std::uint8_t*>(&v);
    out.insert(out.end(), b, b + sizeof(T));
}

[[nodiscard]] std::string NormalizeGrassModelPath(std::string_view rawPath)
{
    std::string norm = NormalizeVfsPath(rawPath);
    if (norm.empty())
    {
        return norm;
    }
    constexpr std::string_view kMeshesPrefix = "meshes\\";
    if (!norm.starts_with(kMeshesPrefix))
    {
        norm.insert(0u, kMeshesPrefix);
    }
    return norm;
}

[[nodiscard]] std::string FormatCellCoord4(std::int32_t coord)
{
    char buf[32]{};
    const int n = std::snprintf(buf, sizeof(buf), "%04d", coord);
    if (n <= 0)
    {
        return "0000";
    }
    return std::string(buf, static_cast<std::size_t>(n));
}
} // namespace

float HalfToFloat(std::uint16_t halfBits) noexcept
{
    const std::uint32_t sign = static_cast<std::uint32_t>(halfBits & 0x8000u) << 16u;
    const std::uint32_t exp = (static_cast<std::uint32_t>(halfBits) >> 10u) & 0x1Fu;
    const std::uint32_t mant = static_cast<std::uint32_t>(halfBits) & 0x03FFu;

    std::uint32_t bits = 0u;
    if (exp == 0u)
    {
        if (mant == 0u)
        {
            bits = sign;
        }
        else
        {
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
    return std::bit_cast<float>(bits);
}

std::uint16_t FloatToHalf(float value) noexcept
{
    const std::uint32_t bits = std::bit_cast<std::uint32_t>(value);
    const std::uint16_t sign = static_cast<std::uint16_t>((bits >> 16u) & 0x8000u);
    const std::uint32_t absBits = bits & 0x7FFFFFFFu;

    // NaN or Inf
    if (absBits >= 0x7F800000u)
    {
        if (absBits > 0x7F800000u)
        {
            const std::uint16_t payload = static_cast<std::uint16_t>((bits & 0x007FFFFFu) >> 13u);
            return static_cast<std::uint16_t>(sign | 0x7C00u | (payload != 0u ? payload : 0x0200u));
        }
        return static_cast<std::uint16_t>(sign | 0x7C00u);
    }

    // Overflow -> Inf (largest finite half is 65504.0 = 0x477FE000)
    if (absBits > 0x477FEFFFu)
    {
        return static_cast<std::uint16_t>(sign | 0x7C00u);
    }

    const int exp = static_cast<int>((absBits >> 23u) & 0xFFu) - 127;
    const std::uint32_t mant = absBits & 0x007FFFFFu;

    // Subnormal or underflow
    if (exp < -14)
    {
        if (exp < -24)
        {
            return sign;
        }
        const std::uint32_t fullMant = 0x00800000u | mant;
        const std::uint32_t shift = static_cast<std::uint32_t>(-14 - exp) + 13u;
        const std::uint32_t halfBit = 1u << (shift - 1u);
        const std::uint32_t rounded = fullMant + halfBit - 1u + ((fullMant >> shift) & 1u);
        return static_cast<std::uint16_t>(sign | static_cast<std::uint16_t>(rounded >> shift));
    }

    // Normal binary16 with round-to-nearest-even
    const std::uint32_t roundedMant = mant + 0x00000FFFu + ((mant >> 13u) & 1u);
    std::uint32_t hExp = static_cast<std::uint32_t>(exp + 15);
    std::uint32_t hMant = roundedMant >> 13u;
    if ((hMant & 0x0400u) != 0u)
    {
        hMant = 0u;
        ++hExp;
        if (hExp >= 31u)
        {
            return static_cast<std::uint16_t>(sign | 0x7C00u);
        }
    }
    return static_cast<std::uint16_t>(sign | static_cast<std::uint16_t>(hExp << 10u) | static_cast<std::uint16_t>(hMant));
}

std::string GrassCacheReader::BuildCgidFilename(
    std::string_view worldspaceEdid,
    std::int32_t cellX,
    std::int32_t cellY,
    Season season)
{
    std::string out;
    out.reserve(worldspaceEdid.size() + 24u);
    out.append(worldspaceEdid);
    out.push_back('x');
    out.append(FormatCellCoord4(cellX));
    out.push_back('y');
    out.append(FormatCellCoord4(cellY));
    out.append(SeasonFileSuffix(season));
    out.append(".cgid");
    return out;
}

std::string GrassCacheReader::BuildCgidVfsPath(
    std::string_view worldspaceEdid,
    std::int32_t cellX,
    std::int32_t cellY,
    Season season)
{
    std::string path = "grass\\";
    path.append(BuildCgidFilename(worldspaceEdid, cellX, cellY, season));
    return path;
}

std::optional<CachedCellGrass> GrassCacheReader::ParseCgidBytes(
    std::span<const std::uint8_t> bytes)
{
    CgidReader reader(bytes);
    std::uint32_t shapeCount = 0u;
    if (!reader.ReadPod(shapeCount) || shapeCount > 100000u)
    {
        return std::nullopt;
    }

    CachedCellGrass cell{};
    cell.shapes.resize(shapeCount);

    for (std::uint32_t s = 0u; s < shapeCount; ++s)
    {
        CachedGrassShape& shape = cell.shapes[s];
        std::uint32_t nifPathLen = 0u;
        if (!reader.ReadPod(nifPathLen) || nifPathLen > 4096u || nifPathLen > reader.Remaining())
        {
            return std::nullopt;
        }
        std::string rawPath(nifPathLen, '\0');
        if (nifPathLen > 0u && !reader.ReadBytes(rawPath.data(), nifPathLen))
        {
            return std::nullopt;
        }
        while (!rawPath.empty() && rawPath.back() == '\0')
        {
            rawPath.pop_back();
        }
        shape.rawNifPath = std::move(rawPath);
        shape.nifPath = NormalizeGrassModelPath(shape.rawNifPath);

        std::uint32_t groupCount = 0u;
        if (!reader.ReadPod(shape.maxDistance) ||
            !reader.ReadPod(shape.grassFormId) ||
            !reader.ReadBytes(shape.flags.data(), shape.flags.size()) ||
            !reader.ReadPod(groupCount) ||
            groupCount > 100000u)
        {
            return std::nullopt;
        }

        shape.groups.resize(groupCount);
        for (std::uint32_t g = 0u; g < groupCount; ++g)
        {
            CachedGrassGroup& grp = shape.groups[g];
            std::uint32_t instanceCount = 0u;
            std::uint32_t halfCount = 0u;
            if (!reader.ReadPod(grp.center) ||
                !reader.ReadPod(grp.halfExtent) ||
                !reader.ReadPod(grp.quadOrFlags) ||
                !reader.ReadPod(instanceCount) ||
                !reader.ReadPod(halfCount))
            {
                return std::nullopt;
            }

            if (halfCount < 14u || halfCount > 64u)
            {
                return std::nullopt;
            }
            const std::uint64_t totalBytes =
                static_cast<std::uint64_t>(instanceCount) * static_cast<std::uint64_t>(halfCount) * sizeof(std::uint16_t);
            if (totalBytes > reader.Remaining())
            {
                return std::nullopt;
            }

            grp.instances.resize(instanceCount);
            std::uint16_t halves[64]{};
            const std::size_t rowBytes = static_cast<std::size_t>(halfCount) * sizeof(std::uint16_t);

            for (std::uint32_t i = 0u; i < instanceCount; ++i)
            {
                if (!reader.ReadBytes(halves, rowBytes))
                {
                    return std::nullopt;
                }
                CachedGrassInstance& inst = grp.instances[i];
                inst.position = { HalfToFloat(halves[0]), HalfToFloat(halves[1]), HalfToFloat(halves[2]) };
                inst.scale = HalfToFloat(halves[3]);
                inst.basisX = { HalfToFloat(halves[4]), HalfToFloat(halves[5]), HalfToFloat(halves[6]) };
                inst.basisY = { HalfToFloat(halves[8]), HalfToFloat(halves[9]), HalfToFloat(halves[10]) };
                inst.normal = { HalfToFloat(halves[12]), HalfToFloat(halves[7]), HalfToFloat(halves[11]) };
                inst.yawRad = std::atan2(inst.basisX.y, inst.basisX.x);
                inst.brightness = HalfToFloat(halves[13]);
            }
        }
    }

    if (!reader.AtEnd())
    {
        return std::nullopt;
    }
    return cell;
}

std::vector<std::uint8_t> GrassCacheReader::SerializeCgidBytes(const CachedCellGrass& cell)
{
    std::vector<std::uint8_t> out;
    AppendPod<std::uint32_t>(out, static_cast<std::uint32_t>(cell.shapes.size()));

    for (const CachedGrassShape& shape : cell.shapes)
    {
        const std::string& path = !shape.rawNifPath.empty() ? shape.rawNifPath : shape.nifPath;
        const std::uint32_t lenWithNul = static_cast<std::uint32_t>(path.size() + 1u);
        AppendPod(out, lenWithNul);
        out.insert(out.end(), path.begin(), path.end());
        out.push_back(0u);

        AppendPod(out, shape.maxDistance);
        AppendPod(out, shape.grassFormId);
        out.insert(out.end(), shape.flags.begin(), shape.flags.end());
        AppendPod<std::uint32_t>(out, static_cast<std::uint32_t>(shape.groups.size()));

        for (const CachedGrassGroup& grp : shape.groups)
        {
            AppendPod(out, grp.center);
            AppendPod(out, grp.halfExtent);
            AppendPod(out, grp.quadOrFlags);
            AppendPod<std::uint32_t>(out, static_cast<std::uint32_t>(grp.instances.size()));
            AppendPod<std::uint32_t>(out, 16u);

            for (const CachedGrassInstance& inst : grp.instances)
            {
                std::uint16_t h[16]{};
                h[0] = FloatToHalf(inst.position.x);
                h[1] = FloatToHalf(inst.position.y);
                h[2] = FloatToHalf(inst.position.z);
                h[3] = FloatToHalf(inst.scale);
                h[4] = FloatToHalf(inst.basisX.x);
                h[5] = FloatToHalf(inst.basisX.y);
                h[6] = FloatToHalf(inst.basisX.z);
                h[7] = FloatToHalf(inst.normal.y);
                h[8] = FloatToHalf(inst.basisY.x);
                h[9] = FloatToHalf(inst.basisY.y);
                h[10] = FloatToHalf(inst.basisY.z);
                h[11] = FloatToHalf(inst.normal.z);
                h[12] = FloatToHalf(inst.normal.x);
                h[13] = FloatToHalf(inst.brightness);
                h[14] = 0u;
                h[15] = 0u;
                const auto* p = reinterpret_cast<const std::uint8_t*>(h);
                out.insert(out.end(), p, p + sizeof(h));
            }
        }
    }

    return out;
}

std::optional<CachedCellGrass> GrassCacheReader::LoadCellFromVfs(
    const VirtualFileSystem& vfs,
    std::string_view worldspaceEdid,
    std::int32_t cellX,
    std::int32_t cellY,
    Season season)
{
    if (season != Season::Default)
    {
        const std::string seasonalPath = BuildCgidVfsPath(worldspaceEdid, cellX, cellY, season);
        if (const auto bytes = vfs.ReadFile(seasonalPath))
        {
            if (auto parsed = ParseCgidBytes(*bytes))
            {
                return parsed;
            }
        }
    }

    const std::string defaultPath = BuildCgidVfsPath(worldspaceEdid, cellX, cellY, Season::Default);
    const auto bytes = vfs.ReadFile(defaultPath);
    if (!bytes)
    {
        return std::nullopt;
    }
    return ParseCgidBytes(*bytes);
}

std::optional<CachedCellGrass> GrassCacheReader::LoadCellFromFile(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in)
    {
        return std::nullopt;
    }
    const auto sz = in.tellg();
    if (sz < 4)
    {
        return std::nullopt;
    }
    in.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(sz));
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!in.good())
    {
        return std::nullopt;
    }
    return ParseCgidBytes(bytes);
}

} // namespace streamlod
