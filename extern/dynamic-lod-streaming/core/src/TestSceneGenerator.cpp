#include "streamlod/TestSceneGenerator.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace streamlod
{
namespace
{
class Pcg32
{
public:
    explicit Pcg32(std::uint64_t seed) noexcept
        : state_(seed + 0x9E3779B97F4A7C15ull)
    {
        (void)NextU32();
    }

    std::uint32_t NextU32() noexcept
    {
        const std::uint64_t oldstate = state_;
        state_ = oldstate * 6364136223846793005ull + 1442695040888963407ull;
        const std::uint32_t xorshifted = static_cast<std::uint32_t>(((oldstate >> 18u) ^ oldstate) >> 27u);
        const std::uint32_t rot = static_cast<std::uint32_t>(oldstate >> 59u);
        return (xorshifted >> rot) | (xorshifted << ((0u - rot) & 31u));
    }

    float NextFloat01() noexcept
    {
        // 24 bits of uniform mantissa in [0, 1)
        return static_cast<float>(NextU32() >> 8u) * (1.0f / 16777216.0f);
    }

    float NextRange(float lo, float hi) noexcept { return lo + (hi - lo) * NextFloat01(); }

private:
    std::uint64_t state_ = 0ull;
};

void AppendConeSection(
    TestMeshGeometry& mesh,
    std::uint32_t sides,
    float zBottom,
    float zTop,
    float rBottom,
    float rTop,
    const Vec4& colorBottom,
    const Vec4& colorTop)
{
    const float height = zTop - zBottom;
    const float slope = (rBottom - rTop) / std::max(height, 1e-3f);
    const std::uint16_t baseVertex = static_cast<std::uint16_t>(mesh.vertices.size());

    for (std::uint32_t i = 0; i <= sides; ++i)
    {
        const float u = static_cast<float>(i) / static_cast<float>(sides);
        const float angle = u * 2.0f * std::numbers::pi_v<float>;
        const float ca = std::cos(angle);
        const float sa = std::sin(angle);

        const Vec3 n = Normalize({ ca, sa, slope });

        TestMeshVertex vb{};
        vb.pos[0] = rBottom * ca;
        vb.pos[1] = rBottom * sa;
        vb.pos[2] = zBottom;
        vb.normal[0] = n.x;
        vb.normal[1] = n.y;
        vb.normal[2] = n.z;
        vb.uv[0] = u;
        vb.uv[1] = 1.0f;
        vb.color[0] = colorBottom.x;
        vb.color[1] = colorBottom.y;
        vb.color[2] = colorBottom.z;
        vb.color[3] = colorBottom.w;
        mesh.vertices.push_back(vb);

        TestMeshVertex vt{};
        vt.pos[0] = rTop * ca;
        vt.pos[1] = rTop * sa;
        vt.pos[2] = zTop;
        vt.normal[0] = n.x;
        vt.normal[1] = n.y;
        vt.normal[2] = n.z;
        vt.uv[0] = u;
        vt.uv[1] = 0.0f;
        vt.color[0] = colorTop.x;
        vt.color[1] = colorTop.y;
        vt.color[2] = colorTop.z;
        vt.color[3] = colorTop.w;
        mesh.vertices.push_back(vt);
    }

    for (std::uint32_t i = 0; i < sides; ++i)
    {
        const std::uint16_t i0 = static_cast<std::uint16_t>(baseVertex + i * 2u);
        const std::uint16_t i1 = static_cast<std::uint16_t>(i0 + 1u);
        const std::uint16_t i2 = static_cast<std::uint16_t>(i0 + 2u);
        const std::uint16_t i3 = static_cast<std::uint16_t>(i0 + 3u);

        // Counter-clockwise outward winding in right-handed Z-up coordinates.
        mesh.indices.push_back(i0);
        mesh.indices.push_back(i2);
        mesh.indices.push_back(i1);

        mesh.indices.push_back(i1);
        mesh.indices.push_back(i2);
        mesh.indices.push_back(i3);
    }
}
} // namespace

TestMeshGeometry GenerateStylizedPineTestMesh()
{
    TestMeshGeometry mesh{};
    constexpr std::uint32_t kSides = 6u;

    // Trunk: z = 0 .. 140, brown bark tint
    AppendConeSection(
        mesh,
        kSides,
        0.0f,
        140.0f,
        24.0f,
        16.0f,
        { 0.24f, 0.16f, 0.10f, 1.0f },
        { 0.30f, 0.20f, 0.12f, 1.0f });

    // Lower foliage tier: z = 110 .. 340, deep spruce green
    AppendConeSection(
        mesh,
        kSides,
        110.0f,
        340.0f,
        145.0f,
        55.0f,
        { 0.12f, 0.26f, 0.12f, 1.0f },
        { 0.16f, 0.34f, 0.15f, 1.0f });

    // Upper foliage crown: z = 270 .. 520, slightly brighter spruce tip
    AppendConeSection(
        mesh,
        kSides,
        270.0f,
        520.0f,
        105.0f,
        4.0f,
        { 0.15f, 0.32f, 0.14f, 1.0f },
        { 0.22f, 0.42f, 0.19f, 1.0f });

    float maxDistSq = 0.0f;
    for (const TestMeshVertex& v : mesh.vertices)
    {
        const Vec3 p{ v.pos[0], v.pos[1], v.pos[2] };
        mesh.bounds.Expand(p);
        maxDistSq = std::max(maxDistSq, LengthSq(p));
    }
    mesh.boundRadius = std::sqrt(maxDistSq);
    return mesh;
}

std::vector<GpuInstanceData> GenerateTestSceneInstances(const TestSceneConfig& config)
{
    std::vector<GpuInstanceData> instances;
    if (config.instanceCount == 0u)
    {
        return instances;
    }

    instances.reserve(config.instanceCount);
    const TestMeshGeometry unitMesh = GenerateStylizedPineTestMesh();
    const float baseRadius = unitMesh.boundRadius;

    Pcg32 rng(config.seed);
    const float rMin = std::max(0.0f, config.innerRadius);
    const float rMax = std::max(rMin + 256.0f, config.outerRadius);
    const float rMinSq = rMin * rMin;
    const float rMaxSq = rMax * rMax;

    // Optional ring of cell-center beacons across a 9x9 cell grid around the anchor so the
    // 5x5 active-cell handoff border is immediately unmistakable when walking across cells.
    if (config.includeCellGridBeacons && config.instanceCount >= 81u)
    {
        const CellCoord centerCell = WorldToCell(config.anchorPos);
        for (std::int32_t dy = -4; dy <= 4; ++dy)
        {
            for (std::int32_t dx = -4; dx <= 4; ++dx)
            {
                if (instances.size() >= config.instanceCount)
                {
                    break;
                }
                const std::int32_t cx = centerCell.x + dx;
                const std::int32_t cy = centerCell.y + dy;
                GpuInstanceData inst{};
                inst.posX = (static_cast<float>(cx) + 0.5f) * kCellSize;
                inst.posY = (static_cast<float>(cy) + 0.5f) * kCellSize;
                inst.posZ = config.anchorPos.z;
                inst.scale = 1.4f;
                inst.rotZ = 0.0f;
                inst.boundRadius = baseRadius;
                inst.modelIndex = 0u;
                inst.flags = InstanceFlags::Active | InstanceFlags::IsDebugMarker;
                // Distinct warm amber tint on cell-center beacons for easy 5x5 seam verification.
                inst.colorR = 1.25f;
                inst.colorG = 0.85f;
                inst.colorB = 0.45f;
                inst.fadeParam = 1.0f;
                instances.push_back(inst);
            }
        }
    }

    while (instances.size() < config.instanceCount)
    {
        // Area-uniform disk sampling between innerRadius and outerRadius.
        const float u = rng.NextFloat01();
        const float radius = std::sqrt(rMinSq + u * (rMaxSq - rMinSq));
        const float theta = rng.NextRange(0.0f, 2.0f * std::numbers::pi_v<float>);

        const float dx = radius * std::cos(theta);
        const float dy = radius * std::sin(theta);

        // Gentle rolling hills approximation around Whiterun tundra elevation.
        const float waveZ =
            160.0f * std::sin((config.anchorPos.x + dx) * 0.00011f) *
            std::cos((config.anchorPos.y + dy) * 0.00013f);
        const float dz = waveZ + rng.NextRange(-config.heightJitter, config.heightJitter);

        const float scale = rng.NextRange(config.minScale, config.maxScale);
        const float tint = rng.NextRange(0.80f, 1.15f);

        GpuInstanceData inst{};
        inst.posX = config.anchorPos.x + dx;
        inst.posY = config.anchorPos.y + dy;
        inst.posZ = config.anchorPos.z + dz;
        inst.scale = scale;
        inst.rotZ = rng.NextRange(0.0f, 2.0f * std::numbers::pi_v<float>);
        inst.boundRadius = baseRadius;
        inst.modelIndex = 0u;
        inst.flags = InstanceFlags::Active | InstanceFlags::IsStaticMesh;
        inst.colorR = tint * rng.NextRange(0.92f, 1.08f);
        inst.colorG = tint * rng.NextRange(0.95f, 1.10f);
        inst.colorB = tint * rng.NextRange(0.88f, 1.04f);
        inst.fadeParam = 1.0f;
        instances.push_back(inst);
    }

    return instances;
}

} // namespace streamlod
