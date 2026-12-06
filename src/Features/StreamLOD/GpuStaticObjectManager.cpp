#include "GpuStaticObjectManager.h"

#include <DirectXTex.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <functional>
#include <numbers>

#include "streamlod/OctahedralMath.h"
#include "streamlod/PathUtf8.h"

namespace streamlod::adapter
{
namespace
{
constexpr std::uint32_t kStaticDdcFormatVersion = 10u;
constexpr std::uint32_t kCullGroupSize = 64u;
constexpr std::uint32_t kFinalizeGroupSize = 64u;
constexpr std::uint32_t kMaxSubmeshesPerStaticModel = 128u;
constexpr std::uint32_t kMaxMergedSubmeshTriangles = 131072u;
constexpr std::uint32_t kMaxMergedSubmeshVertices = 500000u;
constexpr std::size_t kEnableParentChunkSize = 256u;
constexpr std::uint64_t kSpatialScanIntervalFrames = 30u;
constexpr std::size_t kMaxPrepareQueueDepth = 256u;
constexpr std::size_t kPrepareRefillThreshold = 32u;
constexpr std::size_t kMaxUploadQueueDepth = 8u;
constexpr double kEvictHysteresisFactor = 1.15;
constexpr std::size_t kMaxMissingDiffuseLogs = 16u;

constexpr std::uint32_t kStaticCullFlagFrustum = 1u << 0;
constexpr std::uint32_t kStaticCullFlagReverseZ = 1u << 1;
constexpr std::uint32_t kStaticCullFlagCheckVisibilityBits = 1u << 2;
constexpr std::uint32_t kStaticCullFlagForceFarLod = 1u << 3;

constexpr std::uint32_t kStaticBucketHasMid = 1u << 24;
constexpr std::uint32_t kStaticBucketHasUltra = 1u << 25;
constexpr std::uint32_t kStaticBucketIsLandmark = 1u << 26;

// Exact Skyrim NiMatrix3::SetEulerAnglesXYZ(rx, ry, rz) -> unit quaternion (x, y, z, w).
// Precomputed once per instance on CPU at worldspace load so GPU CullStatics & VS execute
// 6-FMA quaternion rotation with ZERO per-vertex sincos() calls (verified max error < 1e-11).
[[nodiscard]] std::array<float, 4> EulerXyzToQuat(float rx, float ry, float rz) noexcept
{
	const float sx = std::sin(rx), cx = std::cos(rx);
	const float sy = std::sin(ry), cy = std::cos(ry);
	const float sz = std::sin(rz), cz = std::cos(rz);

	const float m00 = cy * cz;
	const float m01 = cy * sz;
	const float m02 = -sy;
	const float m10 = sx * sy * cz - cx * sz;
	const float m11 = sx * sy * sz + cx * cz;
	const float m12 = sx * cy;
	const float m20 = cx * sy * cz + sx * sz;
	const float m21 = cx * sy * sz - sx * cz;
	const float m22 = cx * cy;

	float qx = 0.0f, qy = 0.0f, qz = 0.0f, qw = 1.0f;
	const float tr = m00 + m11 + m22;
	if (tr > 0.0f) {
		const float s = 2.0f * std::sqrt(std::max(tr + 1.0f, 1e-12f));
		qw = 0.25f * s;
		qx = (m21 - m12) / s;
		qy = (m02 - m20) / s;
		qz = (m10 - m01) / s;
	} else if (m00 > m11 && m00 > m22) {
		const float s = 2.0f * std::sqrt(std::max(1.0f + m00 - m11 - m22, 1e-12f));
		qw = (m21 - m12) / s;
		qx = 0.25f * s;
		qy = (m01 + m10) / s;
		qz = (m02 + m20) / s;
	} else if (m11 > m22) {
		const float s = 2.0f * std::sqrt(std::max(1.0f + m11 - m00 - m22, 1e-12f));
		qw = (m02 - m20) / s;
		qx = (m01 + m10) / s;
		qy = 0.25f * s;
		qz = (m12 + m21) / s;
	} else {
		const float s = 2.0f * std::sqrt(std::max(1.0f + m22 - m00 - m11, 1e-12f));
		qw = (m10 - m01) / s;
		qx = (m02 + m20) / s;
		qy = (m12 + m21) / s;
		qz = 0.25f * s;
	}

	const float lenSq = qx * qx + qy * qy + qz * qz + qw * qw;
	if (lenSq > 1e-12f) {
		const float invLen = 1.0f / std::sqrt(lenSq);
		return { qx * invLen, qy * invLen, qz * invLen, qw * invLen };
	}
	return { 0.0f, 0.0f, 0.0f, 1.0f };
}

constexpr std::uint8_t kMinZeroStreakToSkip = 3u;
constexpr std::uint64_t kUploadZeroSkipGraceFrames = 6u;
constexpr float kCoherentCameraPosDeltaSq = 48.0f * 48.0f; // <= 48u (~0.68m) over 2-frame readback window
constexpr float kCoherentCameraPlaneMinDot = 0.9995f;      // <= ~1.8 deg rotation over 2-frame readback window

struct StaticMeshBlobHeader
{
	std::uint32_t magic = StaticMeshAssetBlob::kMagic;
	std::uint32_t version = StaticMeshAssetBlob::kVersion;
	std::uint32_t flags = 0u; // bit 0 = isTruePbr, bit 1 = usedAuthoredLod, bit 2 = isDirectionalSnow
	std::uint32_t submeshCount = 0u;
	float sphereCenterX = 0.0f;
	float sphereCenterY = 0.0f;
	float sphereCenterZ = 0.0f;
	float sphereRadius = 0.0f;
};
static_assert(sizeof(StaticMeshBlobHeader) == 32);

struct SerializedStaticSubmeshHeader
{
	std::uint32_t diffuseLen = 0u;
	std::uint32_t normalLen = 0u;
	std::uint32_t rmaosLen = 0u;
	std::uint32_t glowLen = 0u;

	std::uint32_t vertexCount = 0u;
	std::uint32_t indexCount = 0u;
	std::uint32_t midIndexCount = 0u;
	std::uint32_t ultraFarIndexCount = 0u;

	std::uint32_t materialFlags = 0u;
	float alphaTestThreshold = 0.5f;
	float uvMin[2]{ 0.0f, 0.0f };

	float uvRange[2]{ 1.0f, 1.0f };
	float specularLevel = 0.04f;
	float snowCosThreshold = 0.5f;

	float colorScale[3]{ 1.0f, 1.0f, 1.0f };
	float roughnessScale = 1.0f;

	float emissiveColor[3]{ 0.0f, 0.0f, 0.0f };
	float roughnessOffset = 0.0f;

	float emissiveMultiple = 0.0f;
	float animPivot[3]{ 0.0f, 0.0f, 0.0f };

	float animAxis[3]{ 0.0f, 0.0f, 1.0f };
	float animAngularSpeed = 0.0f;

	std::uint32_t reserved[4]{};
};
static_assert(sizeof(SerializedStaticSubmeshHeader) == 144);

[[nodiscard]] std::uint32_t EncodeOctNormalSnorm16x2(const Vec3& rawN) noexcept
{
	float nx = std::isfinite(rawN.x) ? rawN.x : 0.0f;
	float ny = std::isfinite(rawN.y) ? rawN.y : 0.0f;
	float nz = std::isfinite(rawN.z) ? rawN.z : 1.0f;
	const float lenSq = nx * nx + ny * ny + nz * nz;
	if (lenSq > 1e-12f) {
		const float invLen = 1.0f / std::sqrt(lenSq);
		nx *= invLen;
		ny *= invLen;
		nz *= invLen;
	} else {
		nx = 0.0f;
		ny = 0.0f;
		nz = 1.0f;
	}

	const float invL1 = 1.0f / std::max(std::abs(nx) + std::abs(ny) + std::abs(nz), 1e-12f);
	float ox = nx * invL1;
	float oy = ny * invL1;
	if (nz < 0.0f) {
		const float fx = (1.0f - std::abs(oy)) * ((ox >= 0.0f) ? 1.0f : -1.0f);
		const float fy = (1.0f - std::abs(ox)) * ((oy >= 0.0f) ? 1.0f : -1.0f);
		ox = fx;
		oy = fy;
	}

	const std::int32_t ix = std::clamp(
		static_cast<std::int32_t>(std::lround(std::clamp(ox, -1.0f, 1.0f) * 32767.0f)),
		-32767,
		32767);
	const std::int32_t iy = std::clamp(
		static_cast<std::int32_t>(std::lround(std::clamp(oy, -1.0f, 1.0f) * 32767.0f)),
		-32767,
		32767);
	const auto ux = static_cast<std::uint16_t>(static_cast<std::int16_t>(ix));
	const auto uy = static_cast<std::uint16_t>(static_cast<std::int16_t>(iy));
	return static_cast<std::uint32_t>(ux) | (static_cast<std::uint32_t>(uy) << 16u);
}

[[nodiscard]] std::uint32_t PackRgba8(const Vec4& c) noexcept
{
	const auto q = [](float v) noexcept -> std::uint32_t {
		const float fv = std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 1.0f;
		return static_cast<std::uint32_t>(std::clamp(static_cast<int>(std::lround(fv * 255.0f)), 0, 255));
	};
	return q(c.x) | (q(c.y) << 8u) | (q(c.z) << 16u) | (q(c.w) << 24u);
}

void PackStaticVertices(
	std::span<const NifVertex> src,
	std::vector<PackedStaticVertex>& outPacked,
	std::array<float, 2>& outUvMin,
	std::array<float, 2>& outUvRange)
{
	outPacked.clear();
	outUvMin = { 0.0f, 0.0f };
	outUvRange = { 1.0f, 1.0f };
	if (src.empty()) {
		return;
	}

	float minU = 1e30f;
	float maxU = -1e30f;
	float minV = 1e30f;
	float maxV = -1e30f;
	for (const NifVertex& v : src) {
		const float u = std::isfinite(v.uv.x) ? v.uv.x : 0.0f;
		const float tv = std::isfinite(v.uv.y) ? v.uv.y : 0.0f;
		if (u < minU) minU = u;
		if (u > maxU) maxU = u;
		if (tv < minV) minV = tv;
		if (tv > maxV) maxV = tv;
	}
	if (minU > maxU) {
		minU = 0.0f;
		maxU = 0.0f;
	}
	if (minV > maxV) {
		minV = 0.0f;
		maxV = 0.0f;
	}

	const float rangeU = (maxU - minU > 1e-6f) ? (maxU - minU) : 0.0f;
	const float rangeV = (maxV - minV > 1e-6f) ? (maxV - minV) : 0.0f;
	const float invRangeU = (rangeU > 0.0f) ? (1.0f / rangeU) : 0.0f;
	const float invRangeV = (rangeV > 0.0f) ? (1.0f / rangeV) : 0.0f;
	outUvMin = { minU, minV };
	outUvRange = { rangeU, rangeV };

	outPacked.resize(src.size());
	for (std::size_t i = 0u; i < src.size(); ++i) {
		const NifVertex& v = src[i];
		PackedStaticVertex& dst = outPacked[i];
		dst.posX = std::isfinite(v.position.x) ? v.position.x : 0.0f;
		dst.posY = std::isfinite(v.position.y) ? v.position.y : 0.0f;
		dst.posZ = std::isfinite(v.position.z) ? v.position.z : 0.0f;
		dst.packedNormal = EncodeOctNormalSnorm16x2(v.normal);

		const float u = std::isfinite(v.uv.x) ? v.uv.x : 0.0f;
		const float tv = std::isfinite(v.uv.y) ? v.uv.y : 0.0f;
		const float nu = (rangeU > 0.0f) ? std::clamp((u - minU) * invRangeU, 0.0f, 1.0f) : 0.0f;
		const float nv = (rangeV > 0.0f) ? std::clamp((tv - minV) * invRangeV, 0.0f, 1.0f) : 0.0f;
		const auto qu = static_cast<std::uint32_t>(std::clamp(static_cast<int>(std::lround(nu * 65535.0f)), 0, 65535));
		const auto qv = static_cast<std::uint32_t>(std::clamp(static_cast<int>(std::lround(nv * 65535.0f)), 0, 65535));
		dst.packedUv = qu | (qv << 16u);

		dst.packedColor = PackRgba8(v.color);
	}
}

[[nodiscard]] std::int32_t QuantizeFloat1e4(float v) noexcept
{
	return std::isfinite(v) ? static_cast<std::int32_t>(std::lround(v * 10000.0f)) : 0;
}

struct StaticMaterialMergeKey
{
	std::string diffusePath;
	std::string normalPath;
	std::string rmaosPath;
	std::string glowPath;
	std::uint32_t materialFlags = 0u;
	std::int32_t alphaTestThresholdQ = 0;
	std::array<std::int32_t, 3> colorScaleQ{};
	std::int32_t specularLevelQ = 0;
	std::int32_t roughnessScaleQ = 0;
	std::int32_t roughnessOffsetQ = 0;
	std::int32_t snowCosThresholdQ = 0;
	std::array<std::int32_t, 3> emissiveColorQ{};
	std::int32_t emissiveMultipleQ = 0;
	std::array<std::int32_t, 3> animPivotQ{};
	std::array<std::int32_t, 3> animAxisQ{};
	std::int32_t animSpeedQ = 0;

	[[nodiscard]] bool operator==(const StaticMaterialMergeKey&) const noexcept = default;
};

struct StaticMaterialMergeKeyHash
{
	[[nodiscard]] std::size_t operator()(const StaticMaterialMergeKey& k) const noexcept
	{
		std::size_t h = 14695981039346656037ull;
		const auto mix = [&h](std::size_t v) noexcept {
			h ^= v + 0x9e3779b97f4a7c15ull + (h << 6u) + (h >> 2u);
		};
		mix(std::hash<std::string>{}(k.diffusePath));
		mix(std::hash<std::string>{}(k.normalPath));
		mix(std::hash<std::string>{}(k.rmaosPath));
		mix(std::hash<std::string>{}(k.glowPath));
		mix(k.materialFlags);
		mix(static_cast<std::uint32_t>(k.alphaTestThresholdQ));
		mix(static_cast<std::uint32_t>(k.colorScaleQ[0]));
		mix(static_cast<std::uint32_t>(k.colorScaleQ[1]));
		mix(static_cast<std::uint32_t>(k.colorScaleQ[2]));
		mix(static_cast<std::uint32_t>(k.specularLevelQ));
		mix(static_cast<std::uint32_t>(k.roughnessScaleQ));
		mix(static_cast<std::uint32_t>(k.roughnessOffsetQ));
		mix(static_cast<std::uint32_t>(k.snowCosThresholdQ));
		mix(static_cast<std::uint32_t>(k.emissiveColorQ[0]));
		mix(static_cast<std::uint32_t>(k.emissiveColorQ[1]));
		mix(static_cast<std::uint32_t>(k.emissiveColorQ[2]));
		mix(static_cast<std::uint32_t>(k.emissiveMultipleQ));
		mix(static_cast<std::uint32_t>(k.animPivotQ[0]));
		mix(static_cast<std::uint32_t>(k.animPivotQ[1]));
		mix(static_cast<std::uint32_t>(k.animPivotQ[2]));
		mix(static_cast<std::uint32_t>(k.animAxisQ[0]));
		mix(static_cast<std::uint32_t>(k.animAxisQ[1]));
		mix(static_cast<std::uint32_t>(k.animAxisQ[2]));
		mix(static_cast<std::uint32_t>(k.animSpeedQ));
		return h;
	}
};

[[nodiscard]] StaticDrawParamsSlot BuildStaticDrawParamsSlot(
	const ResidentStaticSubmesh& rs,
	std::uint32_t tier) noexcept
{
	const std::uint32_t clampedTier = std::min(tier, kStaticLodTierCount - 1u);
	StaticDrawParamsSlot slot{};
	auto& p = slot.params;
	p.instanceOffset = rs.instanceOffset + clampedTier * rs.instanceCapacity;
	p.materialFlags = rs.materialFlags;
	p.readyTime = rs.readyTime;
	p.alphaTestThreshold = rs.alphaTestThreshold;
	p.colorScale[0] = rs.colorScale[0];
	p.colorScale[1] = rs.colorScale[1];
	p.colorScale[2] = rs.colorScale[2];
	p.colorScale[3] = rs.specularLevel;
	p.roughnessParams[0] = rs.roughnessScale;
	p.roughnessParams[1] = rs.roughnessOffset;
	p.roughnessParams[2] = rs.rmaosSRV ? 1.0f : 0.0f;
	p.roughnessParams[3] = rs.snowCosThreshold;
	p.emissiveColorAndMult[0] = rs.emissiveColor[0];
	p.emissiveColorAndMult[1] = rs.emissiveColor[1];
	p.emissiveColorAndMult[2] = rs.emissiveColor[2];
	p.emissiveColorAndMult[3] = rs.emissiveMultiple;
	p.uvMinAndRange[0] = rs.uvMin[0];
	p.uvMinAndRange[1] = rs.uvMin[1];
	p.uvMinAndRange[2] = rs.uvRange[0];
	p.uvMinAndRange[3] = rs.uvRange[1];
	p.baseVertex = rs.baseVertex;
	p.tierIndex = clampedTier;
	p.boundRadius = rs.boundRadius;
	p.tierAvailFlags = rs.tierAvailFlags;
	p.animPivotAndSpeed[0] = rs.animPivot[0];
	p.animPivotAndSpeed[1] = rs.animPivot[1];
	p.animPivotAndSpeed[2] = rs.animPivot[2];
	p.animPivotAndSpeed[3] = rs.animAngularSpeed;
	p.animAxisAndPad[0] = rs.animAxis[0];
	p.animAxisAndPad[1] = rs.animAxis[1];
	p.animAxisAndPad[2] = rs.animAxis[2];
	p.animAxisAndPad[3] = 0.0f;
	return slot;
}

[[nodiscard]] bool EndsWithIgnoreCaseAscii(std::string_view s, std::string_view suffix) noexcept
{
	if (s.size() < suffix.size()) {
		return false;
	}
	const std::size_t off = s.size() - suffix.size();
	for (std::size_t i = 0u; i < suffix.size(); ++i) {
		if (std::tolower(static_cast<unsigned char>(s[off + i])) !=
			std::tolower(static_cast<unsigned char>(suffix[i]))) {
			return false;
		}
	}
	return true;
}

[[nodiscard]] std::uint64_t PackCellKey(std::int32_t cellX, std::int32_t cellY) noexcept
{
	const std::uint32_t ux = static_cast<std::uint32_t>(cellX) ^ 0x80000000u;
	const std::uint32_t uy = static_cast<std::uint32_t>(cellY) ^ 0x80000000u;
	return (static_cast<std::uint64_t>(uy) << 32u) | static_cast<std::uint64_t>(ux);
}

[[nodiscard]] std::int32_t UnpackCellX(std::uint64_t key) noexcept
{
	return static_cast<std::int32_t>(static_cast<std::uint32_t>(key & 0xFFFFFFFFull) ^ 0x80000000u);
}

[[nodiscard]] std::int32_t UnpackCellY(std::uint64_t key) noexcept
{
	return static_cast<std::int32_t>(static_cast<std::uint32_t>(key >> 32u) ^ 0x80000000u);
}

[[nodiscard]] std::int32_t FloorDiv2(std::int32_t v) noexcept
{
	return (v >= 0) ? (v / 2) : ((v - 1) / 2);
}

[[nodiscard]] std::uint64_t PackVariantTileKey(std::uint32_t varId, std::int32_t tileX, std::int32_t tileY) noexcept
{
	const std::uint32_t ux = static_cast<std::uint32_t>(std::clamp(tileX, -32768, 32767) + 32768) & 0xFFFFu;
	const std::uint32_t uy = static_cast<std::uint32_t>(std::clamp(tileY, -32768, 32767) + 32768) & 0xFFFFu;
	return (static_cast<std::uint64_t>(varId) << 32u) | (static_cast<std::uint64_t>(uy) << 16u) | ux;
}

[[nodiscard]] bool ActiveCellsEqual(const ActiveCellGrid& a, const ActiveCellGrid& b) noexcept
{
	if (!a.valid && !b.valid) {
		return true;
	}
	return a.valid == b.valid &&
	       a.originCellX == b.originCellX &&
	       a.originCellY == b.originCellY &&
	       a.gridLength == b.gridLength &&
	       a.attachedMask == b.attachedMask;
}

[[nodiscard]] bool AreCameraPosesCoherent(
	const Vec3& posA,
	const FrustumPlanes& frustumA,
	const Vec3& posB,
	const FrustumPlanes& frustumB,
	float maxPosDeltaSq,
	float minPlaneDot) noexcept
{
	const float dx = posA.x - posB.x;
	const float dy = posA.y - posB.y;
	const float dz = posA.z - posB.z;
	if ((dx * dx + dy * dy + dz * dz) > maxPosDeltaSq) {
		return false;
	}
	// Check Left, Right, Bottom, Top, and Near inward unit normals (catches yaw, pitch, roll, and FOV edits).
	for (std::size_t i = 0u; i < 5u; ++i) {
		const Vec4& pa = frustumA.planes[i];
		const Vec4& pb = frustumB.planes[i];
		const float d = pa.x * pb.x + pa.y * pb.y + pa.z * pb.z;
		if (d < minPlaneDot) {
			return false;
		}
	}
	return true;
}

[[nodiscard]] std::uint64_t HashStaticCullConfig(
	const StaticCullDispatchInput& input,
	std::uint64_t enableParentRevision) noexcept
{
	std::uint64_t h = 14695981039346656037ull;
	const auto mixU64 = [&h](std::uint64_t v) noexcept {
		h ^= v;
		h *= 1099511628211ull;
	};
	const auto mixFloat = [&mixU64](float f) noexcept {
		std::uint32_t bits = 0u;
		std::memcpy(&bits, &f, sizeof(bits));
		mixU64(bits);
	};

	const std::uint64_t flags =
		(input.hiZ.valid ? 1ull : 0ull) |
		(input.enableFrustumCull ? 2ull : 0ull) |
		(input.enableActiveCellCull ? 4ull : 0ull) |
		(input.forceFarLod ? 8ull : 0ull) |
		(input.reverseZ ? 16ull : 0ull);
	mixU64(flags);
	mixFloat(std::max(1.0f, input.maxRenderDistance));
	mixFloat(std::max(0.0f, input.minRenderDistance));
	mixFloat(std::max(0.0f, input.farLodDistance));
	mixFloat(std::max(0.0f, input.ultraFarLodDistance));
	mixFloat(input.landmarkMaxRenderDistance);
	mixFloat(input.landmarkMinPixelSize);
	mixFloat(input.landmarkFarLodDistance);
	mixFloat(input.landmarkUltraFarLodDistance);
	mixFloat(std::max(1.0f, input.projScale));
	mixFloat(std::max(0.0f, input.minPixelSize));
	mixFloat(std::max(0.0f, input.occlusionBias));
	mixU64(enableParentRevision);
	return h;
}

template <typename T>
void AppendPod(std::vector<std::uint8_t>& out, const T& val)
{
	const auto* raw = reinterpret_cast<const std::uint8_t*>(&val);
	out.insert(out.end(), raw, raw + sizeof(T));
}

template <typename T>
bool ReadPod(std::span<const std::uint8_t> bytes, std::size_t& offset, T& out) noexcept
{
	if (offset + sizeof(T) > bytes.size()) {
		return false;
	}
	std::memcpy(&out, bytes.data() + offset, sizeof(T));
	offset += sizeof(T);
	return true;
}

[[nodiscard]] BoundingSphere ComputeTightModelSphere(const NifModel& model) noexcept
{
	if (!model.bounds.IsValid()) {
		return {};
	}
	const Vec3 center = model.bounds.Center();
	float maxDistSq = 0.0f;
	for (const NifSubmesh& sm : model.submeshes) {
		for (const NifVertex& v : sm.vertices) {
			const Vec3 d = v.position - center;
			maxDistSq = std::max(maxDistSq, d.x * d.x + d.y * d.y + d.z * d.z);
		}
	}
	const float radius = maxDistSq > 1e-4f
		? (std::sqrt(maxDistSq) * 1.02f)
		: ComputeFramingSphere(model.bounds).radius;
	return { center, std::max(radius, 1.0f) };
}

[[nodiscard]] float ComputeSnowCosThreshold(const StaticModelExtra& extra) noexcept
{
	// Clamp directional snow max angle to [22, 54.5] deg so cos(angle) stays in [0.58, 0.93]:
	// Skyrim STAT records like WinterholdExtRing01 / whcitywall02 author DNAM maxAngle = 80..120 deg
	// relying on MATO falloffBias ~ 0.70, so vertical walls (normalWS.z ~ 0) must NEVER get painted white!
	const float rawDeg = (extra.directionalMaxAngle > 1.0f && extra.directionalMaxAngle < 179.0f)
		? extra.directionalMaxAngle
		: 52.0f;
	const float angleDeg = std::clamp(rawDeg, 22.0f, 54.5f);
	const float rad = angleDeg * (std::numbers::pi_v<float> / 180.0f);
	return std::clamp(std::cos(rad), 0.58f, 0.93f);
}

[[nodiscard]] std::string BuildStaticVariantKey(
	const std::string& modelPath,
	const StaticModelExtra& extra,
	bool preferAuthoredLod)
{
	std::string key;
	key.reserve(modelPath.size() + extra.lodMeshPath.size() + extra.alternateTextures.size() * 24u + 32u);
	key.append(modelPath);
	if (preferAuthoredLod && !extra.lodMeshPath.empty()) {
		key.append("|lod:");
		key.append(extra.lodMeshPath);
	}
	if (extra.isDirectionalSnow) {
		key.append("|sn:");
		key.append(std::to_string(static_cast<int>(std::lround(extra.directionalMaxAngle))));
	}
	if (!extra.alternateTextures.empty()) {
		std::vector<const AlternateTextureSlot*> sortedAlts;
		sortedAlts.reserve(extra.alternateTextures.size());
		for (const auto& a : extra.alternateTextures) {
			sortedAlts.push_back(&a);
		}
		std::sort(sortedAlts.begin(), sortedAlts.end(), [](const AlternateTextureSlot* a, const AlternateTextureSlot* b) {
			if (a->shapeIndex != b->shapeIndex) return a->shapeIndex < b->shapeIndex;
			if (a->shapeName != b->shapeName) return a->shapeName < b->shapeName;
			return a->textureSetFormId < b->textureSetFormId;
		});
		for (const AlternateTextureSlot* a : sortedAlts) {
			key.append("|m:");
			key.append(std::to_string(a->shapeIndex));
			key.push_back(':');
			key.append(a->shapeName);
			key.push_back(':');
			key.append(std::to_string(a->textureSetFormId));
		}
	}
	return key;
}

[[nodiscard]] winrt::com_ptr<ID3D11ShaderResourceView> CreateClampedSrvFromDdsBytes(
	ID3D11Device* device,
	std::span<const std::uint8_t> ddsBytes,
	std::uint32_t maxDim)
{
	if (!device || ddsBytes.empty()) {
		return nullptr;
	}

	DirectX::TexMetadata meta{};
	DirectX::ScratchImage img;
	if (FAILED(DirectX::LoadFromDDSMemory(
			ddsBytes.data(),
			ddsBytes.size(),
			DirectX::DDS_FLAGS_NONE,
			&meta,
			img))) {
		return nullptr;
	}

	// Zero-recompression mip clamp for 2D single-slice DDS textures: skip top high-res mips
	// down to <= maxDim (e.g. 512px) to save 4x-16x VRAM with zero CPU decompression cost!
	const DirectX::Image* uploadImages = img.GetImages();
	std::size_t uploadCount = img.GetImageCount();
	DirectX::TexMetadata uploadMeta = meta;

	if (maxDim >= 64u &&
		meta.dimension == DirectX::TEX_DIMENSION_TEXTURE2D &&
		meta.arraySize == 1u &&
		meta.mipLevels > 1u &&
		uploadCount == meta.mipLevels) {
		std::size_t skip = 0u;
		while (skip + 1u < meta.mipLevels &&
			   (uploadImages[skip].width > maxDim || uploadImages[skip].height > maxDim) &&
			   uploadImages[skip + 1u].width >= 4u &&
			   uploadImages[skip + 1u].height >= 4u) {
			++skip;
		}
		if (skip > 0u) {
			uploadImages += skip;
			uploadCount -= skip;
			uploadMeta.width = uploadImages[0].width;
			uploadMeta.height = uploadImages[0].height;
			uploadMeta.mipLevels = uploadCount;
		}
	}

	// Strip _SRGB (CREATETEX_IGNORE_SRGB) so TruePBR BC7_UNORM_SRGB and vanilla BC7_UNORM
	// textures deliver consistent texel values to StaticObject3D.hlsl (which linearizes albedo once).
	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	if (FAILED(DirectX::CreateShaderResourceViewEx(
			device,
			uploadImages,
			uploadCount,
			uploadMeta,
			D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE,
			0u,
			0u,
			DirectX::CREATETEX_IGNORE_SRGB,
			srv.put()))) {
		return nullptr;
	}
	return srv;
}

[[nodiscard]] winrt::com_ptr<ID3D11ShaderResourceView> CreateSolid1x1SRV(
	ID3D11Device* device,
	const std::uint8_t rgba[4],
	const char* debugName)
{
	if (!device) {
		return nullptr;
	}
	D3D11_TEXTURE2D_DESC td{};
	td.Width = 1u;
	td.Height = 1u;
	td.MipLevels = 1u;
	td.ArraySize = 1u;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	td.SampleDesc.Count = 1u;
	td.Usage = D3D11_USAGE_IMMUTABLE;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA init{ rgba, 4u, 4u };
	winrt::com_ptr<ID3D11Texture2D> tex;
	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	if (SUCCEEDED(device->CreateTexture2D(&td, &init, tex.put()))) {
		Util::SetResourceName(tex.get(), debugName);
		if (SUCCEEDED(device->CreateShaderResourceView(tex.get(), nullptr, srv.put()))) {
			Util::SetResourceName(srv.get(), debugName);
		}
	}
	return srv;
}
} // namespace

// ============================================================================
// StaticMeshAssetBlob DDC Serialization (`StreamLOD/DDC/statics/<hh>/<hash>.s3d`)
// ============================================================================

std::vector<std::uint8_t> StaticMeshAssetBlob::Serialize() const
{
	std::size_t estSize = sizeof(StaticMeshBlobHeader);
	for (const auto& sm : submeshes) {
		estSize += sizeof(SerializedStaticSubmeshHeader) +
		           sm.diffusePath.size() + sm.normalPath.size() + sm.rmaosPath.size() + sm.glowPath.size() +
		           sm.vertices.size() * sizeof(PackedStaticVertex) +
		           sm.indices.size() * sizeof(std::uint32_t) +
		           sm.midIndices.size() * sizeof(std::uint32_t) +
		           sm.ultraFarIndices.size() * sizeof(std::uint32_t);
	}

	std::vector<std::uint8_t> out;
	out.reserve(estSize);

	StaticMeshBlobHeader hdr{};
	hdr.magic = kMagic;
	hdr.version = kVersion;
	hdr.flags = (isTruePbr ? 1u : 0u) |
	            (usedAuthoredLod ? 2u : 0u) |
	            (isDirectionalSnow ? 4u : 0u);
	hdr.submeshCount = static_cast<std::uint32_t>(submeshes.size());
	hdr.sphereCenterX = framingSphere.center.x;
	hdr.sphereCenterY = framingSphere.center.y;
	hdr.sphereCenterZ = framingSphere.center.z;
	hdr.sphereRadius = framingSphere.radius;
	AppendPod(out, hdr);

	for (const auto& sm : submeshes) {
		SerializedStaticSubmeshHeader sh{};
		sh.diffuseLen = static_cast<std::uint32_t>(sm.diffusePath.size());
		sh.normalLen = static_cast<std::uint32_t>(sm.normalPath.size());
		sh.rmaosLen = static_cast<std::uint32_t>(sm.rmaosPath.size());
		sh.glowLen = static_cast<std::uint32_t>(sm.glowPath.size());
		sh.vertexCount = static_cast<std::uint32_t>(sm.vertices.size());
		sh.indexCount = static_cast<std::uint32_t>(sm.indices.size());
		sh.midIndexCount = static_cast<std::uint32_t>(sm.midIndices.size());
		sh.ultraFarIndexCount = static_cast<std::uint32_t>(sm.ultraFarIndices.size());
		sh.materialFlags = sm.materialFlags;
		sh.alphaTestThreshold = sm.alphaTestThreshold;
		sh.uvMin[0] = sm.uvMin[0];
		sh.uvMin[1] = sm.uvMin[1];
		sh.uvRange[0] = sm.uvRange[0];
		sh.uvRange[1] = sm.uvRange[1];
		sh.colorScale[0] = sm.colorScale[0];
		sh.colorScale[1] = sm.colorScale[1];
		sh.colorScale[2] = sm.colorScale[2];
		sh.specularLevel = sm.specularLevel;
		sh.roughnessScale = sm.roughnessScale;
		sh.roughnessOffset = sm.roughnessOffset;
		sh.snowCosThreshold = sm.snowCosThreshold;
		sh.emissiveMultiple = sm.emissiveMultiple;
		sh.emissiveColor[0] = sm.emissiveColor[0];
		sh.emissiveColor[1] = sm.emissiveColor[1];
		sh.emissiveColor[2] = sm.emissiveColor[2];
		sh.animPivot[0] = sm.animPivot[0];
		sh.animPivot[1] = sm.animPivot[1];
		sh.animPivot[2] = sm.animPivot[2];
		sh.animAxis[0] = sm.animAxis[0];
		sh.animAxis[1] = sm.animAxis[1];
		sh.animAxis[2] = sm.animAxis[2];
		sh.animAngularSpeed = sm.animAngularSpeed;
		AppendPod(out, sh);

		out.insert(out.end(), sm.diffusePath.begin(), sm.diffusePath.end());
		out.insert(out.end(), sm.normalPath.begin(), sm.normalPath.end());
		out.insert(out.end(), sm.rmaosPath.begin(), sm.rmaosPath.end());
		out.insert(out.end(), sm.glowPath.begin(), sm.glowPath.end());

		if (!sm.vertices.empty()) {
			const auto* vRaw = reinterpret_cast<const std::uint8_t*>(sm.vertices.data());
			out.insert(out.end(), vRaw, vRaw + sm.vertices.size() * sizeof(PackedStaticVertex));
		}
		if (!sm.indices.empty()) {
			const auto* iRaw = reinterpret_cast<const std::uint8_t*>(sm.indices.data());
			out.insert(out.end(), iRaw, iRaw + sm.indices.size() * sizeof(std::uint32_t));
		}
		if (!sm.midIndices.empty()) {
			const auto* mRaw = reinterpret_cast<const std::uint8_t*>(sm.midIndices.data());
			out.insert(out.end(), mRaw, mRaw + sm.midIndices.size() * sizeof(std::uint32_t));
		}
		if (!sm.ultraFarIndices.empty()) {
			const auto* uRaw = reinterpret_cast<const std::uint8_t*>(sm.ultraFarIndices.data());
			out.insert(out.end(), uRaw, uRaw + sm.ultraFarIndices.size() * sizeof(std::uint32_t));
		}
	}

	return out;
}

std::optional<StaticMeshAssetBlob> StaticMeshAssetBlob::Deserialize(std::span<const std::uint8_t> bytes)
{
	std::size_t off = 0u;
	StaticMeshBlobHeader hdr{};
	if (!ReadPod(bytes, off, hdr) ||
		hdr.magic != kMagic ||
		hdr.version != kVersion ||
		hdr.submeshCount > kMaxSubmeshesPerStaticModel) {
		return std::nullopt;
	}

	StaticMeshAssetBlob blob{};
	blob.isTruePbr = (hdr.flags & 1u) != 0u;
	blob.usedAuthoredLod = (hdr.flags & 2u) != 0u;
	blob.isDirectionalSnow = (hdr.flags & 4u) != 0u;
	blob.framingSphere.center = { hdr.sphereCenterX, hdr.sphereCenterY, hdr.sphereCenterZ };
	blob.framingSphere.radius = hdr.sphereRadius;
	blob.submeshes.reserve(hdr.submeshCount);

	for (std::uint32_t s = 0u; s < hdr.submeshCount; ++s) {
		SerializedStaticSubmeshHeader sh{};
		if (!ReadPod(bytes, off, sh)) {
			return std::nullopt;
		}
		if (sh.diffuseLen > 4096u || sh.normalLen > 4096u || sh.rmaosLen > 4096u || sh.glowLen > 4096u ||
			sh.vertexCount > 600000u ||
			sh.indexCount > 1800000u || sh.midIndexCount > 1800000u || sh.ultraFarIndexCount > 1800000u ||
			(sh.indexCount % 3u) != 0u || (sh.midIndexCount % 3u) != 0u || (sh.ultraFarIndexCount % 3u) != 0u) {
			return std::nullopt;
		}

		const std::size_t vBytes = static_cast<std::size_t>(sh.vertexCount) * sizeof(PackedStaticVertex);
		const std::size_t iBytes = static_cast<std::size_t>(sh.indexCount) * sizeof(std::uint32_t);
		const std::size_t midIBytes = static_cast<std::size_t>(sh.midIndexCount) * sizeof(std::uint32_t);
		const std::size_t ultraIBytes = static_cast<std::size_t>(sh.ultraFarIndexCount) * sizeof(std::uint32_t);
		const std::size_t pathBytes =
			static_cast<std::size_t>(sh.diffuseLen) +
			static_cast<std::size_t>(sh.normalLen) +
			static_cast<std::size_t>(sh.rmaosLen) +
			static_cast<std::size_t>(sh.glowLen);
		if (off + pathBytes + vBytes + iBytes + midIBytes + ultraIBytes > bytes.size()) {
			return std::nullopt;
		}

		SimplifiedStaticSubmeshAsset sm{};
		sm.diffusePath.assign(reinterpret_cast<const char*>(bytes.data() + off), sh.diffuseLen);
		off += sh.diffuseLen;
		sm.normalPath.assign(reinterpret_cast<const char*>(bytes.data() + off), sh.normalLen);
		off += sh.normalLen;
		sm.rmaosPath.assign(reinterpret_cast<const char*>(bytes.data() + off), sh.rmaosLen);
		off += sh.rmaosLen;
		sm.glowPath.assign(reinterpret_cast<const char*>(bytes.data() + off), sh.glowLen);
		off += sh.glowLen;

		sm.colorScale = { sh.colorScale[0], sh.colorScale[1], sh.colorScale[2] };
		sm.specularLevel = sh.specularLevel;
		sm.alphaTestThreshold = sh.alphaTestThreshold;
		sm.roughnessScale = sh.roughnessScale;
		sm.roughnessOffset = sh.roughnessOffset;
		sm.snowCosThreshold = sh.snowCosThreshold;
		sm.emissiveColor = { sh.emissiveColor[0], sh.emissiveColor[1], sh.emissiveColor[2] };
		sm.emissiveMultiple = sh.emissiveMultiple;
		sm.materialFlags = sh.materialFlags;
		sm.uvMin = { sh.uvMin[0], sh.uvMin[1] };
		sm.uvRange = { sh.uvRange[0], sh.uvRange[1] };
		sm.animPivot = { sh.animPivot[0], sh.animPivot[1], sh.animPivot[2] };
		sm.animAxis = { sh.animAxis[0], sh.animAxis[1], sh.animAxis[2] };
		sm.animAngularSpeed = sh.animAngularSpeed;

		sm.vertices.resize(sh.vertexCount);
		if (vBytes > 0u) {
			std::memcpy(sm.vertices.data(), bytes.data() + off, vBytes);
			off += vBytes;
		}
		sm.indices.resize(sh.indexCount);
		if (iBytes > 0u) {
			std::memcpy(sm.indices.data(), bytes.data() + off, iBytes);
			off += iBytes;
		}
		sm.midIndices.resize(sh.midIndexCount);
		if (midIBytes > 0u) {
			std::memcpy(sm.midIndices.data(), bytes.data() + off, midIBytes);
			off += midIBytes;
		}
		sm.ultraFarIndices.resize(sh.ultraFarIndexCount);
		if (ultraIBytes > 0u) {
			std::memcpy(sm.ultraFarIndices.data(), bytes.data() + off, ultraIBytes);
			off += ultraIBytes;
		}

		for (const std::uint32_t idx : sm.indices) {
			if (idx >= sh.vertexCount) {
				return std::nullopt;
			}
		}
		for (const std::uint32_t idx : sm.midIndices) {
			if (idx >= sh.vertexCount) {
				return std::nullopt;
			}
		}
		for (const std::uint32_t idx : sm.ultraFarIndices) {
			if (idx >= sh.vertexCount) {
				return std::nullopt;
			}
		}

		blob.submeshes.push_back(std::move(sm));
	}

	return blob;
}

// ============================================================================
// GpuStaticObjectManager Lifecycle & Resource Setup
// ============================================================================

GpuStaticObjectManager::~GpuStaticObjectManager()
{
	StopWorkers();
}

void GpuStaticObjectManager::SetupResources(const StaticObjectConfig& config)
{
	config_ = config;
	effectiveMaxModels_ = (config_.maxModels == 0u) ? 4096u : std::clamp(config_.maxModels, 16u, 4096u);
	config_.maxUploadsPerFrame = std::clamp(config_.maxUploadsPerFrame, 1u, 16u);
	config_.workerThreads = std::clamp(config_.workerThreads, 1u, 8u);
	config_.targetTriangleRatio = std::clamp(config_.targetTriangleRatio, 0.10f, 1.0f);
	config_.maxSubmeshTriangles = std::clamp(config_.maxSubmeshTriangles, 256u, 65536u);
	config_.maxTextureDim = std::clamp(config_.maxTextureDim, 64u, 2048u);
	config_.farLodDistance = std::max(0.0f, config_.farLodDistance);
	config_.farLodTriangleRatio = std::clamp(config_.farLodTriangleRatio, 0.10f, 1.0f);
	config_.farLodMinTriangles = std::clamp(config_.farLodMinTriangles, 32u, 65536u);
	config_.ultraFarLodDistance = std::max(0.0f, config_.ultraFarLodDistance);
	config_.ultraFarLodTriangleRatio = std::clamp(config_.ultraFarLodTriangleRatio, 0.05f, 0.60f);
	config_.ultraFarLodMinTriangles = std::clamp(config_.ultraFarLodMinTriangles, 16u, 65536u);
	config_.occluderMinRadius = std::clamp(config_.occluderMinRadius, 64.0f, 4096.0f);
	diskCache_ = std::make_unique<DiskCache>(config_.ddcRoot, kStaticDdcFormatVersion);

	auto* device = globals::d3d::device;
	if (!device) {
		return;
	}

	D3D11_FEATURE_DATA_D3D11_OPTIONS d3d11Opts{};
	constantBufferOffsettingSupported_ =
		SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &d3d11Opts, sizeof(d3d11Opts))) &&
		(d3d11Opts.ConstantBufferOffsetting != FALSE);
	warnedDrawParamsBufFail_ = false;

	staticCullParamsCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<GpuStaticCullParamsCB>(),
		"StreamLOD::StaticCullParamsCB");
	staticDrawParamsCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<StaticDrawParamsCB>(),
		"StreamLOD::StaticDrawParamsCB");
	staticFrameParamsCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<StaticFrameParamsCB>(),
		"StreamLOD::StaticFrameParamsCB");
	finalizeParamsCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<FinalizeParamsCB>(),
		"StreamLOD::StaticFinalizeParamsCB");

	if (!fallbackDiffuseSRV_) {
		// Neutral mid-grey fallback (0x808080) so unresolved textures never appear as blinding white walls.
		static constexpr std::uint8_t kMidGrey[4]{ 0x80u, 0x80u, 0x80u, 0xFFu };
		fallbackDiffuseSRV_ = CreateSolid1x1SRV(device, kMidGrey, "StreamLOD::StaticFallbackMidGrey");
	}
	if (!fallbackFlatNormalSRV_) {
		// Flat tangent-space normal (0.5, 0.5, 1.0) + matte 0 specular alpha.
		static constexpr std::uint8_t kFlatNormal[4]{ 0x80u, 0x80u, 0xFFu, 0x00u };
		fallbackFlatNormalSRV_ = CreateSolid1x1SRV(device, kFlatNormal, "StreamLOD::StaticFallbackFlatNormal");
	}
	if (!fallbackBlackSRV_) {
		static constexpr std::uint8_t kBlack[4]{ 0x00u, 0x00u, 0x00u, 0xFFu };
		fallbackBlackSRV_ = CreateSolid1x1SRV(device, kBlack, "StreamLOD::StaticFallbackBlack");
	}

	if (!rsStateSolid_ || !rsStateDoubleSided_) {
		D3D11_RASTERIZER_DESC rs{};
		rs.FillMode = D3D11_FILL_SOLID;
		rs.CullMode = D3D11_CULL_BACK;
		rs.FrontCounterClockwise = TRUE;
		rs.DepthClipEnable = TRUE;
		(void)device->CreateRasterizerState(&rs, rsStateSolid_.put());

		rs.CullMode = D3D11_CULL_NONE;
		(void)device->CreateRasterizerState(&rs, rsStateDoubleSided_.put());
	}

	if (!linearSampler_ || !anisoWrapSampler_) {
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxAnisotropy = 1u;
		sd.MinLOD = 0.0f;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		(void)device->CreateSamplerState(&sd, linearSampler_.put());

		sd.Filter = D3D11_FILTER_ANISOTROPIC;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.MipLODBias = -0.5f;
		sd.MaxAnisotropy = 8u;
		sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
		(void)device->CreateSamplerState(&sd, anisoWrapSampler_.put());
	}

	// Create 4-byte total visible counter + 3-slot staging ring for zero-stall 2-frame async readback.
	if (!totalVisibleBuf_) {
		try {
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = sizeof(std::uint32_t);
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			totalVisibleBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::StaticTotalVisible");

			D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
			ud.Format = DXGI_FORMAT_R32_TYPELESS;
			ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			ud.Buffer.FirstElement = 0u;
			ud.Buffer.NumElements = 1u;
			ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			totalVisibleBuf_->CreateUAV(ud);
		} catch (...) {
			logger::error("[StreamLOD] Failed to create StaticTotalVisible counter buffer");
			totalVisibleBuf_.reset();
		}
	}

	for (std::uint32_t i = 0u; i < kReadbackRingSize; ++i) {
		if (!readbackStaging_[i]) {
			D3D11_BUFFER_DESC sbd{};
			sbd.ByteWidth = sizeof(std::uint32_t);
			sbd.Usage = D3D11_USAGE_STAGING;
			sbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			if (SUCCEEDED(device->CreateBuffer(&sbd, nullptr, readbackStaging_[i].put())) && readbackStaging_[i]) {
				Util::SetResourceName(readbackStaging_[i].get(), "StreamLOD::StaticVisReadbackStaging");
			}
		}
		readbackWritten_[i] = false;
	}
	readbackRingIdx_ = 0u;

	initialized_ = (staticCullParamsCB_ != nullptr &&
	                staticDrawParamsCB_ != nullptr &&
	                staticFrameParamsCB_ != nullptr &&
	                finalizeParamsCB_ != nullptr &&
	                totalVisibleBuf_ != nullptr &&
	                fallbackDiffuseSRV_ != nullptr &&
	                fallbackFlatNormalSRV_ != nullptr &&
	                fallbackBlackSRV_ != nullptr);
}

void GpuStaticObjectManager::ClearPixelShaderCache()
{
	if (staticPSDeferred_) {
		staticPSDeferred_->Release();
		staticPSDeferred_ = nullptr;
	}
	if (staticPSForward_) {
		staticPSForward_->Release();
		staticPSForward_ = nullptr;
	}
	if (staticPSDepth_) {
		staticPSDepth_->Release();
		staticPSDepth_ = nullptr;
	}
}

void GpuStaticObjectManager::ClearShaderCache()
{
	if (cullCSStandardZ_) {
		cullCSStandardZ_->Release();
		cullCSStandardZ_ = nullptr;
	}
	if (cullCSReverseZ_) {
		cullCSReverseZ_->Release();
		cullCSReverseZ_ = nullptr;
	}
	if (finalizeCS_) {
		finalizeCS_->Release();
		finalizeCS_ = nullptr;
	}
	if (staticVSForward_) {
		staticVSForward_->Release();
		staticVSForward_ = nullptr;
	}
	if (staticVSDeferred_) {
		staticVSDeferred_->Release();
		staticVSDeferred_ = nullptr;
	}
	if (staticVSDepthAlpha_) {
		staticVSDepthAlpha_->Release();
		staticVSDepthAlpha_ = nullptr;
	}
	if (staticVSDepthNull_) {
		staticVSDepthNull_->Release();
		staticVSDepthNull_ = nullptr;
	}
	ClearPixelShaderCache();
}

void GpuStaticObjectManager::StopWorkers()
{
	for (auto& w : workers_) {
		w.request_stop();
	}
	queueCv_.notify_all();
	for (auto& w : workers_) {
		if (w.joinable()) {
			w.join();
		}
	}
	workers_.clear();
}

void GpuStaticObjectManager::PauseForCacheClear()
{
	generation_.fetch_add(1u, std::memory_order_acq_rel);
	StopWorkers();
	std::scoped_lock lk(queueMutex_);
	prepareQueue_.clear();
	uploadQueue_.clear();
	failedQueue_.clear();
}

void GpuStaticObjectManager::Release()
{
	StopWorkers();
	ClearShaderCache();

	{
		std::scoped_lock lk(queueMutex_);
		prepareQueue_.clear();
		uploadQueue_.clear();
		failedQueue_.clear();
	}
	{
		std::scoped_lock lk(texSeenMutex_);
		inflightTextures_.clear();
	}
	{
		std::scoped_lock lk(texSeenMutex_);
		knownTextures_.clear();
		inflightTextures_.clear();
	}

	variants_.clear();
	variantClusters_.clear();
	spatialCells_.clear();
	cellVariantIds_.clear();
	inRangeIds_.clear();
	residentVariantIds_.clear();
	for (auto& b : drawBuckets_) {
		b.clear();
	}
	freeBuckets_.clear();
	freeVisibleSpans_.clear();
	ClearMegaPools();
	loggedMissingDiffuses_.clear();

	residentSubmeshes_.clear();
	textureCache_.clear();
	bucketsCPU_.clear();
	submeshDescsCPU_.clear();
	submeshDrawParamsCPU_.clear();
	enableParentLinks_.clear();
	visibilityBitsCPU_.clear();
	bucketZeroStreak_.clear();

	instancesBuf_.reset();
	bucketsBuf_.reset();
	visibleIndicesBuf_.reset();
	modelCountsBuf_.reset();
	totalVisibleBuf_.reset();
	submeshDescsBuf_.reset();
	indirectArgsBuf_.reset();
	submeshDrawParamsBuf_ = nullptr;
	visibilityBitsBuf_.reset();

	staticCullParamsCB_.reset();
	staticDrawParamsCB_.reset();
	staticFrameParamsCB_.reset();
	finalizeParamsCB_.reset();

	for (std::uint32_t i = 0u; i < kReadbackRingSize; ++i) {
		readbackStaging_[i] = nullptr;
		readbackWritten_[i] = false;
		bucketReadbackStaging_[i] = nullptr;
		bucketReadbackMeta_[i] = {};
	}
	readbackRingIdx_ = 0u;
	lastPrimaryCullConfigHash_ = 0u;
	lastReadbackConfigHash_ = 0u;
	bucketZeroCacheValid_ = false;
	enableParentRevision_ = 0u;
	renderFrame_ = 0u;

	rsStateSolid_ = nullptr;
	rsStateDoubleSided_ = nullptr;
	anisoWrapSampler_ = nullptr;
	linearSampler_ = nullptr;
	fallbackDiffuseSRV_ = nullptr;
	fallbackFlatNormalSRV_ = nullptr;
	fallbackBlackSRV_ = nullptr;

	vfs_.reset();
	pbrCatalog_.reset();
	textureSets_.reset();

	instanceCount_ = 0u;
	modelCount_ = 0u;
	bucketCapacity_ = 0u;
	visiblePoolCapacity_ = 0u;
	submeshArgsCapacity_ = 0u;
	submeshDrawParamsCapacity_ = 0u;
	activeSubmeshCount_ = 0u;
	tickFrame_ = 0u;
	lastSpatialScanFrame_ = 0u;
	hasScannedCamera_ = false;
	hasMoreInRangeToLoad_ = false;
	submeshDrawParamsDirty_ = false;
	activeSubmeshesDirty_ = false;
	constantBufferOffsettingSupported_ = false;
	warnedDrawParamsBufFail_ = false;
	enableParentPollCursor_ = 0u;
	enableParentNeedsInitialSync_ = false;
	lastVisibleInstances_.store(0u, std::memory_order_relaxed);
	visibleReadbackValid_.store(false, std::memory_order_relaxed);
	inRangeVariants_.store(0u, std::memory_order_relaxed);
	evictedModels_.store(0u, std::memory_order_relaxed);
	missingDiffuseTextures_.store(0u, std::memory_order_relaxed);
	lastSubmittedDraws_.store(0u, std::memory_order_relaxed);
	lastEmptyDrawsSkipped_.store(0u, std::memory_order_relaxed);
	initialized_ = false;
}

// ============================================================================
// Lazy Shader Compilation
// ============================================================================

ID3D11ComputeShader* GpuStaticObjectManager::GetCullCS(bool reverseZ)
{
	ID3D11ComputeShader*& slot = reverseZ ? cullCSReverseZ_ : cullCSStandardZ_;
	if (!slot) {
		std::vector<std::pair<const char*, const char*>> defines;
		if (reverseZ) {
			defines.push_back({ "STREAMLOD_REVERSE_Z", "1" });
		}
		slot = static_cast<ID3D11ComputeShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\CullStatics.cs.hlsl", defines, "cs_5_0"));
		if (!slot) {
			logger::error("[StreamLOD] Failed to compile CullStatics.cs.hlsl (reverseZ={})", reverseZ);
		}
	}
	return slot;
}

ID3D11ComputeShader* GpuStaticObjectManager::GetFinalizeCS()
{
	if (!finalizeCS_) {
		finalizeCS_ = static_cast<ID3D11ComputeShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\FinalizeMesh3DArgs.cs.hlsl", {}, "cs_5_0"));
		if (!finalizeCS_) {
			logger::error("[StreamLOD] Failed to compile FinalizeMesh3DArgs.cs.hlsl for M3 statics");
		}
	}
	return finalizeCS_;
}

ID3D11VertexShader* GpuStaticObjectManager::GetStaticVS(StaticVsKind kind)
{
	ID3D11VertexShader** slotPtr = &staticVSForward_;
	std::vector<std::pair<const char*, const char*>> defines;
	const char* label = "forward";
	switch (kind) {
	case StaticVsKind::Deferred:
		slotPtr = &staticVSDeferred_;
		defines.push_back({ "DEFERRED", "1" });
		label = "deferred";
		break;
	case StaticVsKind::DepthAlpha:
		slotPtr = &staticVSDepthAlpha_;
		defines.push_back({ "DEPTH_ONLY", "1" });
		label = "depth_alpha";
		break;
	case StaticVsKind::DepthNull:
		slotPtr = &staticVSDepthNull_;
		defines.push_back({ "DEPTH_NULL_VS", "1" });
		label = "depth_null";
		break;
	case StaticVsKind::Forward:
	default:
		break;
	}
	if (!*slotPtr) {
		*slotPtr = static_cast<ID3D11VertexShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\StaticObject3D.hlsl", defines, "vs_5_0"));
		if (!*slotPtr) {
			logger::error("[StreamLOD] Failed to compile StaticObject3D.hlsl ({} vs_5_0)", label);
		}
	}
	return *slotPtr;
}

ID3D11PixelShader* GpuStaticObjectManager::GetStaticPS(bool deferredPass, bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	ID3D11PixelShader*& slot = deferredPass ? staticPSDeferred_ : staticPSForward_;
	if (!slot) {
		std::vector<std::pair<const char*, const char*>> defines;
		streamlod::host::AppendHostShaderDefines(defines, deferredPass, reverseZ);
		slot = static_cast<ID3D11PixelShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\StaticObject3D.hlsl", defines, "ps_5_0"));
		if (!slot) {
			logger::error("[StreamLOD] Failed to compile StaticObject3D.hlsl (ps_5_0, deferred={}, reverseZ={})", deferredPass, reverseZ);
		}
	}
	return slot;
}

ID3D11PixelShader* GpuStaticObjectManager::GetStaticDepthPS(bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	if (!staticPSDepth_) {
		std::vector<std::pair<const char*, const char*>> defines;
		defines.push_back({ "DEPTH_ONLY", "1" });
		if (reverseZ) {
			defines.push_back({ "STREAMLOD_REVERSE_Z", "1" });
		}
		staticPSDepth_ = static_cast<ID3D11PixelShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\StaticObject3D.hlsl", defines, "ps_5_0"));
		if (!staticPSDepth_) {
			logger::error("[StreamLOD] Failed to compile StaticObject3D.hlsl (DEPTH_ONLY ps_5_0, reverseZ={})", reverseZ);
		}
	}
	return staticPSDepth_;
}

// ============================================================================
// GPU Buffer Allocation
// ============================================================================

bool GpuStaticObjectManager::AllocatePerWorldspaceBuffers(
	ID3D11Device* device,
	std::span<const GpuStaticInstanceData> instances,
	std::uint32_t modelCount,
	std::uint32_t bucketCount,
	std::uint32_t totalVisibleCapacity,
	bool allocateVisibilityBits)
{
	if (!device || instances.empty() || modelCount == 0u || bucketCount == 0u || totalVisibleCapacity == 0u) {
		return false;
	}

	const std::uint32_t instCount = static_cast<std::uint32_t>(instances.size());
	bucketsCPU_.assign(modelCount, GpuStaticModelBucket{});

	instancesBuf_.reset();
	bucketsBuf_.reset();
	visibleIndicesBuf_.reset();
	modelCountsBuf_.reset();
	visibilityBitsBuf_.reset();
	instanceCount_ = 0u;
	modelCount_ = 0u;
	bucketCapacity_ = 0u;

	try {
		// 1. Flat 64-byte static instance StructuredBuffer (IMMUTABLE/DEFAULT SRV)
		//    Convert Euler XYZ radians -> exact unit quaternion (qx, qy, qz, qw) once on CPU
		//    so GPU CullStatics & VS run 6-FMA quaternion rotation with zero per-vertex sincos().
		{
			std::vector<GpuStaticInstanceData> gpuInstances(instances.begin(), instances.end());
			for (GpuStaticInstanceData& gi : gpuInstances) {
				const auto q = EulerXyzToQuat(
					gi.rotXyzAndRadius[0],
					gi.rotXyzAndRadius[1],
					gi.rotXyzAndRadius[2]);
				gi.rotXyzAndRadius[0] = q[0];
				gi.rotXyzAndRadius[1] = q[1];
				gi.rotXyzAndRadius[2] = q[2];
				gi.rotXyzAndRadius[3] = q[3];
			}

			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = instCount * static_cast<UINT>(sizeof(GpuStaticInstanceData));
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuStaticInstanceData);
			D3D11_SUBRESOURCE_DATA initData{ gpuInstances.data(), 0u, 0u };
			instancesBuf_ = std::make_unique<Buffer>(bd, &initData, "StreamLOD::StaticInstances");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = instCount;
			instancesBuf_->CreateSRV(sd);
		}

		// 2. Per-model 32-byte bucket metadata table (DYNAMIC SRV)
		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = modelCount * static_cast<UINT>(sizeof(GpuStaticModelBucket));
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuStaticModelBucket);
			bucketsBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::StaticBuckets");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = modelCount;
			bucketsBuf_->CreateSRV(sd);
		}

		// 3. Shared compacted visible-instance index pool across all static buckets (SRV + UAV)
		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = totalVisibleCapacity * static_cast<UINT>(sizeof(std::uint32_t));
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(std::uint32_t);
			visibleIndicesBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::StaticVisibleIndices");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = totalVisibleCapacity;
			visibleIndicesBuf_->CreateSRV(sd);

			D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
			ud.Format = DXGI_FORMAT_UNKNOWN;
			ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			ud.Buffer.NumElements = totalVisibleCapacity;
			visibleIndicesBuf_->CreateUAV(ud);
		}

		// 4. Per-bucket 3-tier atomic visible instance counters (raw ByteAddressBuffer SRV + UAV):
		//    bucketIndex * 3 + 0 = Near LOD0, +1 = Mid LOD1, +2 = Ultra-Far LOD2.
		{
			const std::uint32_t counterCount = bucketCount * kStaticLodTierCount;
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = counterCount * static_cast<UINT>(sizeof(std::uint32_t));
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			modelCountsBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::StaticModelCounts");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_R32_TYPELESS;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
			sd.BufferEx.FirstElement = 0u;
			sd.BufferEx.NumElements = counterCount;
			sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
			modelCountsBuf_->CreateSRV(sd);

			D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
			ud.Format = DXGI_FORMAT_R32_TYPELESS;
			ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			ud.Buffer.FirstElement = 0u;
			ud.Buffer.NumElements = counterCount;
			ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			modelCountsBuf_->CreateUAV(ud);

			// 4b. 3-slot staging ring for zero-stall per-bucket 3-tier visibility count readback
			//     (only bucketCount * 3 * 4 bytes = ~12 KB at 1024 models) to eliminate empty indirect draws.
			D3D11_BUFFER_DESC sbd{};
			sbd.ByteWidth = counterCount * static_cast<UINT>(sizeof(std::uint32_t));
			sbd.Usage = D3D11_USAGE_STAGING;
			sbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			for (std::uint32_t i = 0u; i < kReadbackRingSize; ++i) {
				bucketReadbackStaging_[i] = nullptr;
				bucketReadbackMeta_[i] = {};
				if (SUCCEEDED(device->CreateBuffer(&sbd, nullptr, bucketReadbackStaging_[i].put())) && bucketReadbackStaging_[i]) {
					Util::SetResourceName(bucketReadbackStaging_[i].get(), "StreamLOD::StaticBucketReadbackStaging");
				}
			}
			bucketZeroStreak_.assign(counterCount, 0u);
			bucketZeroCacheValid_ = false;
		}

		// 5. Optional runtime EnableParent visibility bitset (1 bit per static instance, default all 1)
		if (allocateVisibilityBits) {
			const std::uint32_t wordCount = (instCount + 31u) / 32u;
			visibilityBitsCPU_.assign(wordCount, 0xFFFFFFFFu);

			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = wordCount * static_cast<UINT>(sizeof(std::uint32_t));
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(std::uint32_t);
			D3D11_SUBRESOURCE_DATA initData{ visibilityBitsCPU_.data(), 0u, 0u };
			visibilityBitsBuf_ = std::make_unique<Buffer>(bd, &initData, "StreamLOD::StaticEnableVisibilityBits");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = wordCount;
			visibilityBitsBuf_->CreateSRV(sd);
		} else {
			visibilityBitsCPU_.clear();
		}
	} catch (...) {
		logger::error("[StreamLOD] Failed to allocate Milestone 3 static object GPU buffers ({} instances)", instCount);
		instancesBuf_.reset();
		bucketsBuf_.reset();
		visibleIndicesBuf_.reset();
		modelCountsBuf_.reset();
		visibilityBitsBuf_.reset();
		return false;
	}

	instanceCount_ = instCount;
	modelCount_ = modelCount;
	bucketCapacity_ = bucketCount;
	visiblePoolCapacity_ = totalVisibleCapacity;
	bucketsDirty_ = true;
	return true;
}

bool GpuStaticObjectManager::GrowVisibleIndicesBuffer(ID3D11Device* device, std::uint32_t newCapacity)
{
	if (!device || newCapacity <= visiblePoolCapacity_) {
		return visibleIndicesBuf_ != nullptr;
	}

	const std::uint32_t alignedCap = std::min<std::uint32_t>(
		16u * 1024u * 1024u,
		std::max<std::uint32_t>(newCapacity, visiblePoolCapacity_ + visiblePoolCapacity_ / 2u));
	if (alignedCap <= visiblePoolCapacity_) {
		return false;
	}

	try {
		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = alignedCap * static_cast<UINT>(sizeof(std::uint32_t));
		bd.Usage = D3D11_USAGE_DEFAULT;
		bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		bd.StructureByteStride = sizeof(std::uint32_t);
		auto grown = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::StaticVisibleIndices");

		D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
		sd.Format = DXGI_FORMAT_UNKNOWN;
		sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		sd.Buffer.NumElements = alignedCap;
		grown->CreateSRV(sd);

		D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
		ud.Format = DXGI_FORMAT_UNKNOWN;
		ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		ud.Buffer.NumElements = alignedCap;
		grown->CreateUAV(ud);

		const std::uint32_t oldCap = visiblePoolCapacity_;
		visibleIndicesBuf_ = std::move(grown);
		visiblePoolCapacity_ = alignedCap;
		FreeVisibleRange(oldCap, alignedCap - oldCap);
		return true;
	} catch (...) {
		logger::error("[StreamLOD] Failed to grow StaticVisibleIndices pool to {} slots", alignedCap);
		return false;
	}
}

bool GpuStaticObjectManager::EnsureSubmeshArgsBuffers(ID3D11Device* device, std::uint32_t neededDrawSlots)
{
	if (!device || neededDrawSlots == 0u) {
		return false;
	}
	if (neededDrawSlots <= submeshArgsCapacity_ && submeshDescsBuf_ && indirectArgsBuf_) {
		return true;
	}

	const std::uint32_t minCap = ((neededDrawSlots + 63u) / 64u) * 64u;
	const std::uint32_t grownCap = (submeshArgsCapacity_ > 0u)
		? (((submeshArgsCapacity_ + submeshArgsCapacity_ / 2u) + 63u) / 64u) * 64u
		: 256u;
	const std::uint32_t newCap = std::max<std::uint32_t>(minCap, grownCap);
	submeshDescsBuf_.reset();
	indirectArgsBuf_.reset();
	submeshArgsCapacity_ = 0u;

	try {
		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = newCap * static_cast<UINT>(sizeof(SubmeshArgDesc));
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(SubmeshArgDesc);
			submeshDescsBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::StaticSubmeshDescs");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = newCap;
			submeshDescsBuf_->CreateSRV(sd);
		}

		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = newCap * 20u; // 5 uints = 20 bytes per DrawIndexedInstancedIndirect
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			indirectArgsBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::StaticIndirectArgs");

			D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
			ud.Format = DXGI_FORMAT_R32_TYPELESS;
			ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			ud.Buffer.FirstElement = 0u;
			ud.Buffer.NumElements = newCap * 5u;
			ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			indirectArgsBuf_->CreateUAV(ud);
		}
	} catch (...) {
		logger::error("[StreamLOD] Failed to allocate static object indirect-args buffers ({} draw slots)", newCap);
		submeshDescsBuf_.reset();
		indirectArgsBuf_.reset();
		return false;
	}

	submeshArgsCapacity_ = newCap;
	submeshDescsDirty_ = true;
	return true;
}

bool GpuStaticObjectManager::EnsureSubmeshDrawParamsBuffer(ID3D11Device* device, std::uint32_t neededDrawSlots)
{
	if (!constantBufferOffsettingSupported_ || !device || neededDrawSlots == 0u) {
		return false;
	}
	if (neededDrawSlots <= submeshDrawParamsCapacity_ && submeshDrawParamsBuf_) {
		return true;
	}

	const std::uint32_t minCap = ((neededDrawSlots + 127u) / 128u) * 128u;
	const std::uint32_t grownCap = (submeshDrawParamsCapacity_ > 0u)
		? (((submeshDrawParamsCapacity_ + submeshDrawParamsCapacity_ / 2u) + 127u) / 128u) * 128u
		: 256u;
	const std::uint32_t newCap = std::max<std::uint32_t>(minCap, grownCap);

	D3D11_BUFFER_DESC bd{};
	bd.ByteWidth = newCap * static_cast<UINT>(sizeof(StaticDrawParamsSlot));
	bd.Usage = D3D11_USAGE_DYNAMIC;
	bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

	winrt::com_ptr<ID3D11Buffer> newBuf;
	if (FAILED(device->CreateBuffer(&bd, nullptr, newBuf.put())) || !newBuf) {
		if (!warnedDrawParamsBufFail_) {
			warnedDrawParamsBufFail_ = true;
			logger::warn(
				"[StreamLOD] Failed to allocate D3D11.1 StaticDrawParams table ({} slots, {} KB); falling back to per-draw CB",
				newCap,
				(newCap * sizeof(StaticDrawParamsSlot)) / 1024u);
		}
		submeshDrawParamsBuf_ = nullptr;
		submeshDrawParamsCapacity_ = 0u;
		return false;
	}

	Util::SetResourceName(newBuf.get(), "StreamLOD::StaticSubmeshDrawParamsTable");
	submeshDrawParamsBuf_ = std::move(newBuf);
	submeshDrawParamsCapacity_ = newCap;
	submeshDrawParamsDirty_ = true;
	return true;
}

void GpuStaticObjectManager::UploadBucketsBuffer(ID3D11DeviceContext* ctx)
{
	if (!bucketsDirty_ || !ctx || !bucketsBuf_ || bucketsCPU_.empty()) {
		return;
	}
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (SUCCEEDED(ctx->Map(bucketsBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
		std::memcpy(mapped.pData, bucketsCPU_.data(), bucketsCPU_.size() * sizeof(GpuStaticModelBucket));
		ctx->Unmap(bucketsBuf_->resource.get(), 0u);
		bucketsDirty_ = false;
	}
}

void GpuStaticObjectManager::UploadSubmeshDescsBuffer(ID3D11DeviceContext* ctx)
{
	if (!submeshDescsDirty_ || !ctx || !submeshDescsBuf_ || submeshDescsCPU_.empty()) {
		return;
	}
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (SUCCEEDED(ctx->Map(submeshDescsBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
		const std::size_t copyCount = std::min<std::size_t>(submeshDescsCPU_.size(), submeshArgsCapacity_);
		std::memcpy(mapped.pData, submeshDescsCPU_.data(), copyCount * sizeof(SubmeshArgDesc));
		ctx->Unmap(submeshDescsBuf_->resource.get(), 0u);
		submeshDescsDirty_ = false;
	}
}

void GpuStaticObjectManager::UploadSubmeshDrawParamsBuffer(ID3D11DeviceContext* ctx)
{
	if (!submeshDrawParamsDirty_ || !ctx || !submeshDrawParamsBuf_ || submeshDrawParamsCPU_.empty()) {
		return;
	}
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (SUCCEEDED(ctx->Map(submeshDrawParamsBuf_.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) && mapped.pData) {
		const std::size_t copySlots = std::min<std::size_t>(submeshDrawParamsCPU_.size(), submeshDrawParamsCapacity_);
		std::memcpy(mapped.pData, submeshDrawParamsCPU_.data(), copySlots * sizeof(StaticDrawParamsSlot));
		ctx->Unmap(submeshDrawParamsBuf_.get(), 0u);
		submeshDrawParamsDirty_ = false;
	}
}

// ============================================================================
// Worldspace Activation & Lightweight Spatial Index Construction
// ============================================================================

bool GpuStaticObjectManager::BeginWorldspace(
	ID3D11Device* device,
	std::shared_ptr<const VirtualFileSystem> vfs,
	std::shared_ptr<const TruePbrCatalog> pbrCatalog,
	const WorldIndex& worldIndex,
	WorldspaceId worldspaceId,
	const StaticObjectConfig& config,
	const BosWorldspaceEvaluator* bosEval,
	BosApplyStats* outBosStats,
	std::shared_ptr<const RuleCatalog> ruleCatalog,
	const WorldspaceSection* worldspaceOverride,
	const SeasonSwapCatalog* seasonCatalog,
	Season activeSeason,
	std::string_view seasonWorldspaceEdid)
{
	StopWorkers();
	instanceCount_ = 0u;
	bucketCapacity_ = 0u;
	visiblePoolCapacity_ = 0u;
	variants_.clear();
	spatialCells_.clear();
	cellVariantIds_.clear();
	inRangeIds_.clear();
	residentVariantIds_.clear();
	for (auto& b : drawBuckets_) {
		b.clear();
	}
	activeSubmeshCount_ = 0u;
	freeBuckets_.clear();
	freeVisibleSpans_.clear();
	ClearMegaPools();
	residentSubmeshes_.clear();
	submeshDescsCPU_.clear();
	submeshDrawParamsCPU_.clear();
	enableParentLinks_.clear();
	lastVisibleInstances_.store(0u, std::memory_order_relaxed);
	visibleReadbackValid_.store(false, std::memory_order_relaxed);
	inRangeVariants_.store(0u, std::memory_order_relaxed);
	evictedModels_.store(0u, std::memory_order_relaxed);
	lastSubmittedDraws_.store(0u, std::memory_order_relaxed);

	const WorldspaceSection* ws = worldspaceOverride ? worldspaceOverride : worldIndex.FindWorldspace(worldspaceId);
	if (!ws || ws->staticPlacements.empty()) {
		logger::info("[StreamLOD] Worldspace 0x{:08X} has no indexed M3 static objects", worldspaceId);
		return false;
	}

	// Optional M6 Seasons of Skyrim static form/EDID swap lookup table + Winter dynamic snow.
	const std::string_view effectiveSeasonWs =
		!seasonWorldspaceEdid.empty() ? seasonWorldspaceEdid : std::string_view(ws->editorId);
	const bool applySeasons = seasonCatalog && activeSeason != Season::Default && seasonCatalog->RuleCount() > 0u;
	const bool applyWinterDynamicSnow =
		activeSeason == Season::Winter &&
		seasonCatalog &&
		seasonCatalog->HasSnowOverSkyrimPlugin() &&
		seasonCatalog->Config().IsWorldspaceEnabledForSeason(Season::Winter, effectiveSeasonWs);
	std::uint32_t seasonSwappedStatics = 0u;
	std::uint32_t seasonRemovedStatics = 0u;
	std::uint32_t winterDynamicSnowStatics = 0u;
	std::unordered_map<FormId, std::uint32_t> modelByFormId;
	std::unordered_map<std::string, std::uint32_t> modelByEdid;
	if (applySeasons) {
		modelByFormId.reserve(worldIndex.models.size());
		modelByEdid.reserve(worldIndex.models.size());
		for (std::uint32_t mi = 0u; mi < static_cast<std::uint32_t>(worldIndex.models.size()); ++mi) {
			const auto& bm = worldIndex.models[mi];
			modelByFormId.emplace(bm.baseFormId, mi);
			if (!bm.editorId.empty()) {
				std::string lo = bm.editorId;
				std::transform(lo.begin(), lo.end(), lo.begin(),
					[](unsigned char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c); });
				modelByEdid.emplace(std::move(lo), mi);
			}
		}
	}

	auto isWinterSnowExcludedMesh = [](std::string_view modelPath) {
		std::string lo(modelPath.size(), '\0');
		for (std::size_t i = 0u; i < modelPath.size(); ++i) {
			const char c = modelPath[i];
			lo[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
		}
		return lo.find("campfire") != std::string::npos ||
		       lo.find("woodfires") != std::string::npos ||
		       lo.find("burning") != std::string::npos ||
		       lo.find("fire") != std::string::npos ||
		       lo.find("flame") != std::string::npos ||
		       lo.find("brazier") != std::string::npos ||
		       lo.find("water") != std::string::npos ||
		       lo.find("ice") != std::string::npos ||
		       lo.find("glacier") != std::string::npos ||
		       lo.find("snow") != std::string::npos ||
		       lo.find("banner") != std::string::npos ||
		       lo.find("sign") != std::string::npos;
	};

	std::vector<GpuStaticInstanceData> instances;
	instances.reserve(ws->staticPlacements.size());
	std::vector<StaticEnableParentLink> epLinks;

	for (const WorldPlacement& rawPl : ws->staticPlacements) {
		WorldPlacement pl = rawPl;
		if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::Deleted)) != 0u) {
			continue;
		}
		if (IsParkedOutOfWorldPlacement(*ws, pl.position)) {
			continue;
		}
		if (bosEval && !bosEval->Empty() && pl.modelIndex < worldIndex.models.size()) {
			const FormId origBaseId = worldIndex.models[pl.modelIndex].baseFormId;
			if (bosEval->Apply(pl, origBaseId, outBosStats) == BosPlacementOutcome::Removed) {
				continue;
			}
		}
		bool seasonalSwapped = false;
		if (applySeasons && pl.modelIndex < worldIndex.models.size()) {
			const IndexedBaseModel& bm = worldIndex.models[pl.modelIndex];
			if (const auto sw = seasonCatalog->ResolveFormSwap(activeSeason, bm.baseFormId, bm.editorId, effectiveSeasonWs)) {
				if (sw->remove) {
					++seasonRemovedStatics;
					continue;
				}
				if (sw->targetFormId != kInvalidFormId) {
					if (auto it = modelByFormId.find(sw->targetFormId); it != modelByFormId.end()) {
						if (it->second != pl.modelIndex) {
							pl.modelIndex = it->second;
							seasonalSwapped = true;
							++seasonSwappedStatics;
						}
					}
				} else if (!sw->targetEditorId.empty()) {
					std::string lo = sw->targetEditorId;
					std::transform(lo.begin(), lo.end(), lo.begin(),
						[](unsigned char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c); });
					if (auto it = modelByEdid.find(lo); it != modelByEdid.end()) {
						if (it->second != pl.modelIndex) {
							pl.modelIndex = it->second;
							seasonalSwapped = true;
							++seasonSwappedStatics;
						}
					}
				}
			}
		}
		if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::Deleted)) != 0u) {
			continue;
		}

		const bool initDisabled =
			(pl.flags & static_cast<std::uint16_t>(PlacementFlags::InitiallyDisabled)) != 0u;
		const bool isPersistent =
			(pl.flags & static_cast<std::uint16_t>(PlacementFlags::Persistent)) != 0u;
		const bool isDoor =
			(pl.flags & static_cast<std::uint16_t>(PlacementFlags::IsDoor)) != 0u ||
			(pl.modelIndex < worldIndex.models.size() &&
			 worldIndex.models[pl.modelIndex].kind == BaseFormKind::Door);
		if (initDisabled && pl.enableParentFormId == kInvalidFormId && !isPersistent) {
			continue;
		}
		if (pl.modelIndex >= worldIndex.models.size()) {
			continue;
		}

		const IndexedBaseModel& model = worldIndex.models[pl.modelIndex];
		const StaticModelExtra* extra = worldIndex.FindStaticExtra(pl.modelIndex);

		float boundRadius = 128.0f;
		if (model.localBounds.IsValid()) {
			boundRadius = std::max(32.0f, Length(model.localBounds.Extents()));
		}

		std::uint32_t instFlags = InstanceFlags::Active | InstanceFlags::IsStaticMesh;
		if (extra) {
			if (extra->isDirectionalSnow) {
				instFlags |= InstanceFlags::DirectionalSnow;
			}
			if (extra->hasDistantLodFlag) {
				instFlags |= InstanceFlags::HasDistantLod;
			}
		}
		if (applyWinterDynamicSnow && !seasonalSwapped &&
			(instFlags & static_cast<std::uint32_t>(InstanceFlags::DirectionalSnow)) == 0u &&
			!isDoor && !isWinterSnowExcludedMesh(model.modelPath)) {
			instFlags |= InstanceFlags::DirectionalSnow;
			++winterDynamicSnowStatics;
		}

		const std::uint32_t instIdx = static_cast<std::uint32_t>(instances.size());
		const bool needsLivePoll =
			pl.enableParentFormId != kInvalidFormId ||
			(isPersistent && (initDisabled || isDoor));
		if (needsLivePoll) {
			instFlags |= InstanceFlags::HasEnableParent;
			StaticEnableParentLink link{};
			link.instanceIndex = instIdx;
			link.refFormId = pl.refFormId;
			link.enableParentFormId = pl.enableParentFormId;
			link.opposite =
				(pl.flags & static_cast<std::uint16_t>(PlacementFlags::EnableParentOpposite)) != 0u;
			link.initiallyDisabled = initDisabled;
			epLinks.push_back(link);
		}

		GpuStaticInstanceData gpu{};
		gpu.posAndScale[0] = pl.position.x;
		gpu.posAndScale[1] = pl.position.y;
		gpu.posAndScale[2] = pl.position.z;
		gpu.posAndScale[3] = std::max(pl.scale, 0.01f);

		// Store RAW Skyrim REFR Euler XYZ radians for NiMatrix3::SetEulerAnglesXYZ (StreamLODRotateXYZ).
		gpu.rotXyzAndRadius[0] = pl.rotation.x;
		gpu.rotXyzAndRadius[1] = pl.rotation.y;
		gpu.rotXyzAndRadius[2] = pl.rotation.z;
		gpu.rotXyzAndRadius[3] = boundRadius;

		gpu.meta[0] = pl.modelIndex;
		gpu.meta[1] = instFlags;
		gpu.meta[2] = pl.modelIndex;
		gpu.meta[3] = 0u;

		gpu.colorAndFade[0] = 1.0f;
		gpu.colorAndFade[1] = 1.0f;
		gpu.colorAndFade[2] = 1.0f;
		gpu.colorAndFade[3] = 1.0f;
		instances.push_back(gpu);
	}

	if (seasonSwappedStatics > 0u || seasonRemovedStatics > 0u || winterDynamicSnowStatics > 0u) {
		logger::info(
			"[StreamLOD] M6 Seasons ({}): static objects swapped={}, removed={}, winterDynamicSnow={}",
			SeasonDisplayName(activeSeason),
			seasonSwappedStatics,
			seasonRemovedStatics,
			winterDynamicSnowStatics);
	}

	if (instances.empty()) {
		return false;
	}

	return BeginWorldspaceCommon(
		device,
		std::move(vfs),
		std::move(pbrCatalog),
		worldIndex.models,
		worldIndex.staticExtras,
		worldIndex.textureSets,
		instances,
		std::move(epLinks),
		config,
		std::move(ruleCatalog),
		ws->editorId);
}

bool GpuStaticObjectManager::BeginWorldspaceInstances(
	ID3D11Device* device,
	std::shared_ptr<const VirtualFileSystem> vfs,
	std::shared_ptr<const TruePbrCatalog> pbrCatalog,
	const std::vector<IndexedBaseModel>& allModels,
	const std::vector<StaticModelExtra>& staticExtras,
	const std::unordered_map<FormId, IndexedTextureSet>& textureSets,
	std::span<const GpuStaticInstanceData> instances,
	const StaticObjectConfig& config)
{
	return BeginWorldspaceCommon(
		device,
		std::move(vfs),
		std::move(pbrCatalog),
		allModels,
		staticExtras,
		textureSets,
		instances,
		{},
		config,
		nullptr,
		{});
}

bool GpuStaticObjectManager::BeginWorldspaceCommon(
	ID3D11Device* device,
	std::shared_ptr<const VirtualFileSystem> vfs,
	std::shared_ptr<const TruePbrCatalog> pbrCatalog,
	const std::vector<IndexedBaseModel>& allModels,
	const std::vector<StaticModelExtra>& staticExtras,
	const std::unordered_map<FormId, IndexedTextureSet>& textureSets,
	std::span<const GpuStaticInstanceData> instances,
	std::vector<StaticEnableParentLink> enableParentLinks,
	const StaticObjectConfig& config,
	std::shared_ptr<const RuleCatalog> ruleCatalog,
	std::string worldspaceEditorId)
{
	if (!device || !vfs || allModels.empty() || instances.empty()) {
		return false;
	}

	StopWorkers();
	ruleCatalog_ = std::move(ruleCatalog);

	config_ = config;
	// 0 = Unlimited (up to 4096 resident static model variants); default 1024.
	const std::uint32_t requestedMaxModels =
		(config_.maxModels == 0u) ? 4096u : std::clamp(config_.maxModels, 16u, 4096u);
	config_.maxUploadsPerFrame = std::clamp(config_.maxUploadsPerFrame, 1u, 16u);
	config_.workerThreads = std::clamp(config_.workerThreads, 1u, 8u);
	config_.targetTriangleRatio = std::clamp(config_.targetTriangleRatio, 0.10f, 1.0f);
	config_.maxSubmeshTriangles = std::clamp(config_.maxSubmeshTriangles, 256u, 65536u);
	config_.maxTextureDim = std::clamp(config_.maxTextureDim, 64u, 2048u);
	config_.farLodDistance = std::max(0.0f, config_.farLodDistance);
	config_.farLodTriangleRatio = std::clamp(config_.farLodTriangleRatio, 0.10f, 1.0f);
	config_.farLodMinTriangles = std::clamp(config_.farLodMinTriangles, 32u, 65536u);
	config_.ultraFarLodDistance = std::max(0.0f, config_.ultraFarLodDistance);
	config_.ultraFarLodTriangleRatio = std::clamp(config_.ultraFarLodTriangleRatio, 0.05f, 0.60f);
	config_.ultraFarLodMinTriangles = std::clamp(config_.ultraFarLodMinTriangles, 16u, 65536u);
	config_.occluderMinRadius = std::clamp(config_.occluderMinRadius, 64.0f, 4096.0f);
	diskCache_ = std::make_unique<DiskCache>(config_.ddcRoot, kStaticDdcFormatVersion);

	if (!initialized_) {
		SetupResources(config_);
		if (!initialized_) {
			return false;
		}
	}

	const std::uint64_t newGen = generation_.fetch_add(1u, std::memory_order_acq_rel) + 1u;

	// Count placements and scale-weighted max radius per modelIndex across all active instances.
	std::unordered_map<std::uint32_t, std::uint32_t> modelCounts;
	std::unordered_map<std::uint32_t, float> modelMaxRadius;
	modelCounts.reserve(2048u);
	modelMaxRadius.reserve(2048u);

	for (const GpuStaticInstanceData& inst : instances) {
		const std::uint32_t mIdx = inst.meta[0];
		if (mIdx >= allModels.size()) {
			continue;
		}
		++modelCounts[mIdx];
		const float scaledRad = std::max(inst.rotXyzAndRadius[3] * std::max(inst.posAndScale[3], 0.01f), 32.0f);
		auto& curMax = modelMaxRadius[mIdx];
		if (scaledRad > curMax) {
			curMax = scaledRad;
		}
	}

	// Deduplicate ALL qualifying unique variants in the worldspace (NO 2048 global cap!)
	// by canonical variant key (modelPath + authored LOD + MODS alternate textures + snow).
	variants_.clear();
	variants_.reserve(modelCounts.size());
	std::unordered_map<std::string, std::uint32_t> keyToVariantId;
	keyToVariantId.reserve(modelCounts.size());
	std::vector<std::uint32_t> modelIndexToVariantId(allModels.size(), kInvalidVariantId);

	static const StaticModelExtra kEmptyExtra{};

	for (const auto& [mIdx, cnt] : modelCounts) {
		const IndexedBaseModel& m = allModels[mIdx];
		if (m.modelPath.empty()) {
			continue;
		}
		const StaticModelExtra& extra = (mIdx < staticExtras.size()) ? staticExtras[mIdx] : kEmptyExtra;
		ResolvedRule resolvedRule{};
		const ResolvedRule* rulePtr = nullptr;
		if (ruleCatalog_ && !ruleCatalog_->Empty()) {
			RuleQuery rq{};
			rq.modelPath = m.modelPath;
			rq.editorId = m.editorId;
			rq.worldspace = worldspaceEditorId;
			rq.formId = m.baseFormId;
			rq.kind = m.kind;
			resolvedRule = ruleCatalog_->Evaluate(rq);
			if (resolvedRule.matchedRuleCount > 0u) {
				rulePtr = &resolvedRule;
			}
		}
		if (!IsQualifyingStaticModel(m, extra, config_.minStaticSpan, rulePtr)) {
			continue;
		}

		float rad = modelMaxRadius[mIdx];
		if (m.localBounds.IsValid()) {
			rad = std::max(rad, Length(m.localBounds.Extents()));
		}

		const std::string varKey = BuildStaticVariantKey(m.modelPath, extra, config_.preferAuthoredLodMesh);
		auto [it, inserted] = keyToVariantId.emplace(varKey, static_cast<std::uint32_t>(variants_.size()));
		if (inserted) {
			StaticVariantRecord vr{};
			vr.variantId = it->second;
			vr.modelPath = m.modelPath;
			vr.extra = extra;
			vr.targetModelIndices.push_back(mIdx);
			vr.approxBoundRadius = std::max(rad, 32.0f);
			vr.placementCount = cnt;
			vr.hasDistantLod = extra.hasDistantLodFlag || !extra.lodMeshPath.empty();
			if (rulePtr) {
				vr.ruleForceInclude = rulePtr->forceInclude.value_or(false);
				vr.ruleIsOccluder = rulePtr->isOccluder;
				vr.ruleEmissiveScale = rulePtr->emissiveScale.value_or(1.0f);
				vr.ruleDisableAnimation = rulePtr->disableAnimation.value_or(false);
				vr.ruleSpinSpeed = rulePtr->spinSpeedRadPerSec;
				vr.ruleSpinAxis = rulePtr->spinAxis;
				vr.ruleSpinPivot = rulePtr->spinPivot;
			}
			variants_.push_back(std::move(vr));
		} else {
			StaticVariantRecord& existing = variants_[it->second];
			existing.targetModelIndices.push_back(mIdx);
			existing.approxBoundRadius = std::max(existing.approxBoundRadius, rad);
			existing.placementCount += cnt;
			existing.hasDistantLod = existing.hasDistantLod || extra.hasDistantLodFlag || !extra.lodMeshPath.empty();
			if (rulePtr) {
				existing.ruleForceInclude = existing.ruleForceInclude || rulePtr->forceInclude.value_or(false);
				if (rulePtr->isOccluder.has_value()) existing.ruleIsOccluder = rulePtr->isOccluder;
				if (rulePtr->emissiveScale.has_value()) existing.ruleEmissiveScale = *rulePtr->emissiveScale;
				if (rulePtr->disableAnimation.has_value()) existing.ruleDisableAnimation = *rulePtr->disableAnimation;
				if (rulePtr->spinSpeedRadPerSec.has_value()) existing.ruleSpinSpeed = rulePtr->spinSpeedRadPerSec;
				if (rulePtr->spinAxis.has_value()) existing.ruleSpinAxis = rulePtr->spinAxis;
				if (rulePtr->spinPivot.has_value()) existing.ruleSpinPivot = rulePtr->spinPivot;
			}
		}
		modelIndexToVariantId[mIdx] = it->second;
	}

	if (variants_.empty()) {
		return false;
	}

	for (auto& v : variants_) {
		v.desiredCapacity = std::clamp(v.placementCount, 4u, 32768u);
		v.minInstanceScale = 1.0e6f;
		v.maxInstanceScale = 0.01f;
	}

	// Build lightweight cache-friendly spatial index: sorted (cellY, cellX) -> contiguous variantId slice,
	// tight per-variant 2x2-cell spatial clusters for zero-lag CPU frustum/active-cell/tier/pixel-size
	// culling, and conservative per-variant world-space AABB + max world reach across all placements.
	std::vector<float> modelLocalCornerReach(allModels.size(), 32.0f);
	for (std::size_t mIdx = 0u; mIdx < allModels.size(); ++mIdx) {
		const IndexedBaseModel& bm = allModels[mIdx];
		if (bm.localBounds.IsValid()) {
			const float mx = std::max(std::abs(bm.localBounds.min.x), std::abs(bm.localBounds.max.x));
			const float my = std::max(std::abs(bm.localBounds.min.y), std::abs(bm.localBounds.max.y));
			const float mz = std::max(std::abs(bm.localBounds.min.z), std::abs(bm.localBounds.max.z));
			modelLocalCornerReach[mIdx] = std::max(32.0f, std::sqrt(mx * mx + my * my + mz * mz));
		}
	}

	struct ClusterSample
	{
		std::uint64_t sortKey = 0u;
		Aabb box{};
		std::int16_t cx = 0;
		std::int16_t cy = 0;
	};

	std::vector<std::pair<std::uint64_t, std::uint32_t>> cellVarPairs;
	cellVarPairs.reserve(instances.size());
	std::vector<ClusterSample> clusterSamples;
	clusterSamples.reserve(instances.size());
	for (const GpuStaticInstanceData& inst : instances) {
		const std::uint32_t mIdx = inst.meta[0];
		if (mIdx >= modelIndexToVariantId.size()) {
			continue;
		}
		const std::uint32_t varId = modelIndexToVariantId[mIdx];
		if (varId == kInvalidVariantId) {
			continue;
		}
		StaticVariantRecord& vr = variants_[varId];
		const float scale = std::max(inst.posAndScale[3], 0.01f);
		if (scale < vr.minInstanceScale) {
			vr.minInstanceScale = scale;
		}
		if (scale > vr.maxInstanceScale) {
			vr.maxInstanceScale = scale;
		}
		const float localReach = std::max(modelLocalCornerReach[mIdx], std::max(inst.rotXyzAndRadius[3], 32.0f));
		const float instReach = localReach * scale;
		if (instReach > vr.maxWorldReach) {
			vr.maxWorldReach = instReach;
		}
		if (instReach > vr.maxBoundRadius) {
			vr.maxBoundRadius = instReach;
		}
		const float px = inst.posAndScale[0];
		const float py = inst.posAndScale[1];
		const float pz = inst.posAndScale[2];
		const Vec3 bMin{ px - instReach, py - instReach, pz - instReach };
		const Vec3 bMax{ px + instReach, py + instReach, pz + instReach };
		if (!vr.worldBoxValid) {
			vr.worldBox.min = bMin;
			vr.worldBox.max = bMax;
			vr.worldBoxValid = true;
		} else {
			vr.worldBox.Expand(bMin);
			vr.worldBox.Expand(bMax);
		}

		const std::int32_t cx = static_cast<std::int32_t>(std::floor(px * (1.0f / 4096.0f)));
		const std::int32_t cy = static_cast<std::int32_t>(std::floor(py * (1.0f / 4096.0f)));
		cellVarPairs.emplace_back(PackCellKey(cx, cy), varId);

		ClusterSample cs{};
		cs.sortKey = PackVariantTileKey(varId, FloorDiv2(cx), FloorDiv2(cy));
		cs.box.min = bMin;
		cs.box.max = bMax;
		cs.cx = static_cast<std::int16_t>(std::clamp(cx, -32767, 32767));
		cs.cy = static_cast<std::int16_t>(std::clamp(cy, -32767, 32767));
		clusterSamples.push_back(cs);
	}
	std::sort(cellVarPairs.begin(), cellVarPairs.end());
	cellVarPairs.erase(std::unique(cellVarPairs.begin(), cellVarPairs.end()), cellVarPairs.end());

	// Merge per-variant 2x2-cell samples into contiguous VariantCluster spans.
	std::sort(
		clusterSamples.begin(),
		clusterSamples.end(),
		[](const ClusterSample& a, const ClusterSample& b) { return a.sortKey < b.sortKey; });
	variantClusters_.clear();
	variantClusters_.reserve(std::min<std::size_t>(clusterSamples.size(), variants_.size() * 16u + 256u));
	std::size_t cIdx = 0u;
	while (cIdx < clusterSamples.size()) {
		const std::uint32_t varId = static_cast<std::uint32_t>(clusterSamples[cIdx].sortKey >> 32u);
		const std::uint32_t firstCluster = static_cast<std::uint32_t>(variantClusters_.size());
		while (cIdx < clusterSamples.size() &&
		       static_cast<std::uint32_t>(clusterSamples[cIdx].sortKey >> 32u) == varId) {
			const std::uint64_t tileKey = clusterSamples[cIdx].sortKey;
			VariantCluster vc{};
			vc.box = clusterSamples[cIdx].box;
			vc.minCellX = clusterSamples[cIdx].cx;
			vc.maxCellX = clusterSamples[cIdx].cx;
			vc.minCellY = clusterSamples[cIdx].cy;
			vc.maxCellY = clusterSamples[cIdx].cy;
			++cIdx;
			while (cIdx < clusterSamples.size() && clusterSamples[cIdx].sortKey == tileKey) {
				const ClusterSample& s = clusterSamples[cIdx];
				vc.box.Expand(s.box.min);
				vc.box.Expand(s.box.max);
				if (s.cx < vc.minCellX) vc.minCellX = s.cx;
				if (s.cx > vc.maxCellX) vc.maxCellX = s.cx;
				if (s.cy < vc.minCellY) vc.minCellY = s.cy;
				if (s.cy > vc.maxCellY) vc.maxCellY = s.cy;
				++cIdx;
			}
			variantClusters_.push_back(vc);
		}
		if (varId < variants_.size()) {
			variants_[varId].firstCluster = firstCluster;
			variants_[varId].clusterCount = static_cast<std::uint32_t>(variantClusters_.size()) - firstCluster;
		}
	}
	clusterSamples.clear();
	clusterSamples.shrink_to_fit();

	spatialCells_.clear();
	cellVariantIds_.clear();
	cellVariantIds_.reserve(cellVarPairs.size());
	std::size_t idx = 0u;
	while (idx < cellVarPairs.size()) {
		const std::uint64_t key = cellVarPairs[idx].first;
		const std::uint32_t firstVar = static_cast<std::uint32_t>(cellVariantIds_.size());
		while (idx < cellVarPairs.size() && cellVarPairs[idx].first == key) {
			cellVariantIds_.push_back(cellVarPairs[idx].second);
			++idx;
		}
		SpatialCellEntry cell{};
		cell.cellX = UnpackCellX(key);
		cell.cellY = UnpackCellY(key);
		cell.firstVariant = firstVar;
		cell.variantCount = static_cast<std::uint32_t>(cellVariantIds_.size()) - firstVar;
		spatialCells_.push_back(cell);
	}

	effectiveMaxModels_ = std::min<std::uint32_t>(
		requestedMaxModels,
		static_cast<std::uint32_t>(variants_.size()));

	// Compute generous 3-tier visible-instance pool capacity so LRU eviction + slot reuse never starve.
	// Each variant reserves `desiredCapacity * kStaticLodTierCount` contiguous slots (Near/Mid/Ultra-Far).
	std::uint64_t totalAllSlots = 0u;
	std::vector<std::uint32_t> caps;
	caps.reserve(variants_.size());
	for (auto& v : variants_) {
		if (v.minInstanceScale > v.maxInstanceScale || v.minInstanceScale > 1.0e5f) {
			v.minInstanceScale = 1.0f;
			v.maxInstanceScale = std::max(v.maxInstanceScale, 1.0f);
		}
		v.minBoundRadius = std::max(1.0f, v.approxBoundRadius * v.minInstanceScale);
		v.isLandmark = IsLandmarkStaticModel(v.modelPath, v.extra, v.maxBoundRadius, v.ruleForceInclude);
		v.isOccluder = v.ruleIsOccluder.has_value()
			? *v.ruleIsOccluder
			: (v.maxBoundRadius >= config_.occluderMinRadius);
		const std::uint32_t tierSlots = v.desiredCapacity * kStaticLodTierCount;
		totalAllSlots += tierSlots;
		caps.push_back(tierSlots);
	}
	std::uint64_t topSlots = 0u;
	if (caps.size() > effectiveMaxModels_) {
		std::nth_element(
			caps.begin(),
			caps.begin() + static_cast<std::ptrdiff_t>(effectiveMaxModels_),
			caps.end(),
			std::greater<std::uint32_t>{});
		for (std::uint32_t i = 0u; i < effectiveMaxModels_; ++i) {
			topSlots += caps[i];
		}
	} else {
		topSlots = totalAllSlots;
	}
	const std::uint64_t targetSlots = std::min<std::uint64_t>(
		totalAllSlots,
		std::max<std::uint64_t>(topSlots + 131072u, 1048576u));
	const std::uint32_t visiblePoolCap = static_cast<std::uint32_t>(
		std::clamp<std::uint64_t>(targetSlots, 768u, 16u * 1024u * 1024u));

	residentSubmeshes_.clear();
	ClearMegaPools();
	submeshDescsCPU_.clear();
	submeshDrawParamsCPU_.clear();
	residentVariantIds_.clear();
	residentVariantIds_.reserve(effectiveMaxModels_);
	inRangeIds_.clear();
	inRangeIds_.reserve(std::min<std::size_t>(variants_.size(), 2048u));
	for (auto& b : drawBuckets_) {
		b.clear();
	}
	activeSubmeshCount_ = 0u;
	loggedMissingDiffuses_.clear();

	freeBuckets_.clear();
	freeBuckets_.reserve(effectiveMaxModels_);
	for (std::uint32_t b = effectiveMaxModels_; b > 0u; --b) {
		freeBuckets_.push_back(b - 1u);
	}
	freeVisibleSpans_.clear();
	freeVisibleSpans_.push_back({ 0u, visiblePoolCap });

	tickFrame_ = 0u;
	lastSpatialScanFrame_ = 0u;
	hasScannedCamera_ = false;
	hasMoreInRangeToLoad_ = false;
	lastCamCellX_ = 0;
	lastCamCellY_ = 0;
	lastScanMaxRenderDist_ = 0.0f;
	submeshDescsDirty_ = true;
	submeshDrawParamsDirty_ = true;
	activeSubmeshesDirty_ = true;
	enableParentLinks_ = std::move(enableParentLinks);
	enableParentPollCursor_ = 0u;
	enableParentNeedsInitialSync_ = !enableParentLinks_.empty();

	for (std::uint32_t i = 0u; i < kReadbackRingSize; ++i) {
		readbackWritten_[i] = false;
		bucketReadbackMeta_[i] = {};
	}
	readbackRingIdx_ = 0u;
	lastPrimaryCullConfigHash_ = 0u;
	lastReadbackConfigHash_ = 0u;
	bucketZeroCacheValid_ = false;
	enableParentRevision_ = 0u;
	renderFrame_ = 0u;
	lastVisibleInstances_.store(0u, std::memory_order_relaxed);
	visibleReadbackValid_.store(false, std::memory_order_relaxed);
	lastEmptyDrawsSkipped_.store(0u, std::memory_order_relaxed);

	// Keep deduplicated GPU textureCache_ warm across worldspace reloads & config edits!
	if (!AllocatePerWorldspaceBuffers(
			device,
			instances,
			static_cast<std::uint32_t>(allModels.size()),
			effectiveMaxModels_,
			visiblePoolCap,
			!enableParentLinks_.empty())) {
		return false;
	}

	vfs_ = std::move(vfs);
	pbrCatalog_ = std::move(pbrCatalog);
	textureSets_ = std::make_shared<const std::unordered_map<FormId, IndexedTextureSet>>(textureSets);

	{
		std::scoped_lock lk(queueMutex_);
		prepareQueue_.clear();
		uploadQueue_.clear();
		failedQueue_.clear();
	}
	{
		std::scoped_lock lk(texSeenMutex_);
		inflightTextures_.clear();
	}

	totalModelsQueued_.store(effectiveMaxModels_, std::memory_order_relaxed);
	residentModels_.store(0u, std::memory_order_relaxed);
	totalTriangles_.store(0u, std::memory_order_relaxed);
	cacheHits_.store(0u, std::memory_order_relaxed);
	authoredLodHits_.store(0u, std::memory_order_relaxed);
	simplifiedOnCpu_.store(0u, std::memory_order_relaxed);
	skippedOrFailed_.store(0u, std::memory_order_relaxed);
	inRangeVariants_.store(0u, std::memory_order_relaxed);
	evictedModels_.store(0u, std::memory_order_relaxed);
	missingDiffuseTextures_.store(0u, std::memory_order_relaxed);

	const std::uint32_t numWorkers = std::min<std::uint32_t>(
		config_.workerThreads,
		std::max<std::uint32_t>(1u, effectiveMaxModels_));
	workers_.reserve(numWorkers);
	for (std::uint32_t w = 0u; w < numWorkers; ++w) {
		workers_.emplace_back([this](std::stop_token st) { WorkerLoop(st); });
	}

	logger::info(
		"[StreamLOD] Milestone 4 static LRU ready: {} total variants across {} cells for {} instances (LRU cap={}, pool={} slots, {} workers, near={:.0f}%, mid={:.0f}% @ {:.0f}u, ultraFar={:.0f}% @ {:.0f}u, occluder>={:.0f}u, cb1={}, authoredLod={}, gen={})",
		variants_.size(),
		spatialCells_.size(),
		instances.size(),
		effectiveMaxModels_,
		visiblePoolCap,
		numWorkers,
		config_.targetTriangleRatio * 100.0f,
		config_.farLodTriangleRatio * 100.0f,
		config_.farLodDistance,
		config_.ultraFarLodTriangleRatio * 100.0f,
		config_.ultraFarLodDistance,
		config_.occluderMinRadius,
		constantBufferOffsettingSupported_,
		config_.preferAuthoredLodMesh,
		newGen);
	return true;
}

// ============================================================================
// Camera-Proximity Spatial LRU Streaming, Mega-VB/IB Slab Pool & Allocators
// ============================================================================

void GpuStaticObjectManager::ClearMegaPools()
{
	megaVertSlabs_.clear();
	megaIdxSlabs_.clear();
	megaVertBytesUsed_ = 0u;
	megaIdxBytesUsed_ = 0u;
}

bool GpuStaticObjectManager::AllocateMegaVerts(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	std::span<const PackedStaticVertex> verts,
	std::uint32_t& outSlabIdx,
	std::uint32_t& outBaseVertex)
{
	if (!device || !ctx || verts.empty()) {
		return false;
	}

	const std::uint32_t count = static_cast<std::uint32_t>(verts.size());
	const auto tryAllocInSlab = [&](MegaVertSlab& slab, std::uint32_t& outOffset) -> bool {
		for (auto it = slab.freeSpans.begin(); it != slab.freeSpans.end(); ++it) {
			if (it->count >= count) {
				outOffset = it->offset;
				if (it->count == count) {
					slab.freeSpans.erase(it);
				} else {
					it->offset += count;
					it->count -= count;
				}
				return true;
			}
		}
		return false;
	};

	std::uint32_t slabIdx = 0xFFFFFFFFu;
	std::uint32_t baseVertex = 0u;
	for (std::uint32_t i = 0u; i < static_cast<std::uint32_t>(megaVertSlabs_.size()); ++i) {
		if (megaVertSlabs_[i].buf && tryAllocInSlab(megaVertSlabs_[i], baseVertex)) {
			slabIdx = i;
			break;
		}
	}

	if (slabIdx == 0xFFFFFFFFu) {
		const std::uint32_t cap = std::max<std::uint32_t>(kMegaVertSlabCapacity, count);
		MegaVertSlab slab{};
		slab.capacity = cap;
		try {
			D3D11_BUFFER_DESC vbd{};
			vbd.ByteWidth = cap * static_cast<UINT>(sizeof(PackedStaticVertex));
			vbd.Usage = D3D11_USAGE_DEFAULT;
			vbd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			vbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			vbd.StructureByteStride = sizeof(PackedStaticVertex);
			slab.buf = std::make_unique<Buffer>(vbd, nullptr, "StreamLOD::StaticMegaVB");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = cap;
			slab.buf->CreateSRV(sd);
		} catch (...) {
			logger::error("[StreamLOD] Failed to allocate Mega-VB slab ({} packed verts)", cap);
			return false;
		}
		if (cap > count) {
			slab.freeSpans.push_back({ count, cap - count });
		}
		slabIdx = static_cast<std::uint32_t>(megaVertSlabs_.size());
		baseVertex = 0u;
		megaVertSlabs_.push_back(std::move(slab));
	}

	MegaVertSlab& dstSlab = megaVertSlabs_[slabIdx];
	D3D11_BOX box{};
	box.left = baseVertex * static_cast<UINT>(sizeof(PackedStaticVertex));
	box.right = (baseVertex + count) * static_cast<UINT>(sizeof(PackedStaticVertex));
	box.top = 0u;
	box.bottom = 1u;
	box.front = 0u;
	box.back = 1u;
	ctx->UpdateSubresource(dstSlab.buf->resource.get(), 0u, &box, verts.data(), 0u, 0u);

	dstSlab.usedCount += count;
	megaVertBytesUsed_ += static_cast<std::uint64_t>(count) * sizeof(PackedStaticVertex);
	outSlabIdx = slabIdx;
	outBaseVertex = baseVertex;
	return true;
}

void GpuStaticObjectManager::FreeMegaVerts(
	std::uint32_t slabIdx,
	std::uint32_t baseVertex,
	std::uint32_t count)
{
	if (count == 0u || slabIdx >= megaVertSlabs_.size()) {
		return;
	}
	MegaVertSlab& slab = megaVertSlabs_[slabIdx];
	FreeVisibleSpan span{ baseVertex, count };
	auto it = std::lower_bound(
		slab.freeSpans.begin(),
		slab.freeSpans.end(),
		span.offset,
		[](const FreeVisibleSpan& a, std::uint32_t off) { return a.offset < off; });
	it = slab.freeSpans.insert(it, span);

	auto next = std::next(it);
	if (next != slab.freeSpans.end() && it->offset + it->count == next->offset) {
		it->count += next->count;
		slab.freeSpans.erase(next);
	}
	if (it != slab.freeSpans.begin()) {
		auto prev = std::prev(it);
		if (prev->offset + prev->count == it->offset) {
			prev->count += it->count;
			slab.freeSpans.erase(it);
		}
	}

	slab.usedCount = (slab.usedCount > count) ? (slab.usedCount - count) : 0u;
	const std::uint64_t bytes = static_cast<std::uint64_t>(count) * sizeof(PackedStaticVertex);
	megaVertBytesUsed_ = (megaVertBytesUsed_ > bytes) ? (megaVertBytesUsed_ - bytes) : 0u;
}

bool GpuStaticObjectManager::AllocateMegaIndices(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	std::span<const std::uint32_t> indices,
	std::uint32_t& outSlabIdx,
	std::uint32_t& outStartIndex)
{
	if (!device || !ctx || indices.empty()) {
		return false;
	}

	const std::uint32_t count = static_cast<std::uint32_t>(indices.size());
	const auto tryAllocInSlab = [&](MegaIdxSlab& slab, std::uint32_t& outOffset) -> bool {
		for (auto it = slab.freeSpans.begin(); it != slab.freeSpans.end(); ++it) {
			if (it->count >= count) {
				outOffset = it->offset;
				if (it->count == count) {
					slab.freeSpans.erase(it);
				} else {
					it->offset += count;
					it->count -= count;
				}
				return true;
			}
		}
		return false;
	};

	std::uint32_t slabIdx = 0xFFFFFFFFu;
	std::uint32_t startIndex = 0u;
	for (std::uint32_t i = 0u; i < static_cast<std::uint32_t>(megaIdxSlabs_.size()); ++i) {
		if (megaIdxSlabs_[i].buf && tryAllocInSlab(megaIdxSlabs_[i], startIndex)) {
			slabIdx = i;
			break;
		}
	}

	if (slabIdx == 0xFFFFFFFFu) {
		const std::uint32_t cap = std::max<std::uint32_t>(kMegaIdxSlabCapacity, count);
		MegaIdxSlab slab{};
		slab.capacity = cap;

		D3D11_BUFFER_DESC ibd{};
		ibd.ByteWidth = cap * static_cast<UINT>(sizeof(std::uint32_t));
		ibd.Usage = D3D11_USAGE_DEFAULT;
		ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		if (FAILED(device->CreateBuffer(&ibd, nullptr, slab.buf.put())) || !slab.buf) {
			logger::error("[StreamLOD] Failed to allocate Mega-IB slab ({} indices)", cap);
			return false;
		}
		Util::SetResourceName(slab.buf.get(), "StreamLOD::StaticMegaIB");
		if (cap > count) {
			slab.freeSpans.push_back({ count, cap - count });
		}
		slabIdx = static_cast<std::uint32_t>(megaIdxSlabs_.size());
		startIndex = 0u;
		megaIdxSlabs_.push_back(std::move(slab));
	}

	MegaIdxSlab& dstSlab = megaIdxSlabs_[slabIdx];
	D3D11_BOX box{};
	box.left = startIndex * static_cast<UINT>(sizeof(std::uint32_t));
	box.right = (startIndex + count) * static_cast<UINT>(sizeof(std::uint32_t));
	box.top = 0u;
	box.bottom = 1u;
	box.front = 0u;
	box.back = 1u;
	ctx->UpdateSubresource(dstSlab.buf.get(), 0u, &box, indices.data(), 0u, 0u);

	dstSlab.usedCount += count;
	megaIdxBytesUsed_ += static_cast<std::uint64_t>(count) * sizeof(std::uint32_t);
	outSlabIdx = slabIdx;
	outStartIndex = startIndex;
	return true;
}

void GpuStaticObjectManager::FreeMegaIndices(
	std::uint32_t slabIdx,
	std::uint32_t startIndex,
	std::uint32_t count)
{
	if (count == 0u || slabIdx >= megaIdxSlabs_.size()) {
		return;
	}
	MegaIdxSlab& slab = megaIdxSlabs_[slabIdx];
	FreeVisibleSpan span{ startIndex, count };
	auto it = std::lower_bound(
		slab.freeSpans.begin(),
		slab.freeSpans.end(),
		span.offset,
		[](const FreeVisibleSpan& a, std::uint32_t off) { return a.offset < off; });
	it = slab.freeSpans.insert(it, span);

	auto next = std::next(it);
	if (next != slab.freeSpans.end() && it->offset + it->count == next->offset) {
		it->count += next->count;
		slab.freeSpans.erase(next);
	}
	if (it != slab.freeSpans.begin()) {
		auto prev = std::prev(it);
		if (prev->offset + prev->count == it->offset) {
			prev->count += it->count;
			slab.freeSpans.erase(it);
		}
	}

	slab.usedCount = (slab.usedCount > count) ? (slab.usedCount - count) : 0u;
	const std::uint64_t bytes = static_cast<std::uint64_t>(count) * sizeof(std::uint32_t);
	megaIdxBytesUsed_ = (megaIdxBytesUsed_ > bytes) ? (megaIdxBytesUsed_ - bytes) : 0u;
}

void GpuStaticObjectManager::FreeVisibleRange(std::uint32_t offset, std::uint32_t count)
{
	if (count == 0u) {
		return;
	}
	FreeVisibleSpan span{ offset, count };
	auto it = std::lower_bound(
		freeVisibleSpans_.begin(),
		freeVisibleSpans_.end(),
		span.offset,
		[](const FreeVisibleSpan& a, std::uint32_t off) { return a.offset < off; });

	it = freeVisibleSpans_.insert(it, span);

	// Coalesce with next span if adjacent
	auto next = std::next(it);
	if (next != freeVisibleSpans_.end() && it->offset + it->count == next->offset) {
		it->count += next->count;
		freeVisibleSpans_.erase(next);
	}
	// Coalesce with previous span if adjacent
	if (it != freeVisibleSpans_.begin()) {
		auto prev = std::prev(it);
		if (prev->offset + prev->count == it->offset) {
			prev->count += it->count;
			freeVisibleSpans_.erase(it);
		}
	}
}

void GpuStaticObjectManager::CompactVisibleRanges()
{
	// StaticVisibleIndices is ephemeral scratch written fresh on every CullStatics dispatch,
	// so we can compact all resident variant ranges contiguously from offset 0 between frames!
	std::uint32_t runningOffset = 0u;
	for (const std::uint32_t varId : residentVariantIds_) {
		if (varId >= variants_.size()) {
			continue;
		}
		StaticVariantRecord& v = variants_[varId];
		if (v.state != VariantResidency::Resident) {
			continue;
		}
		v.instanceOffset = runningOffset;
		for (const std::uint32_t mIdx : v.targetModelIndices) {
			if (mIdx < bucketsCPU_.size()) {
				bucketsCPU_[mIdx].instanceOffset = runningOffset;
			}
		}
		for (const std::uint32_t slot : v.submeshSlots) {
			if (slot < residentSubmeshes_.size()) {
				residentSubmeshes_[slot].instanceOffset = runningOffset;
				const std::uint32_t cap = residentSubmeshes_[slot].instanceCapacity;
				const std::uint32_t baseDraw = slot * kStaticLodTierCount;
				if (baseDraw + (kStaticLodTierCount - 1u) < submeshDrawParamsCPU_.size()) {
					for (std::uint32_t t = 0u; t < kStaticLodTierCount; ++t) {
						submeshDrawParamsCPU_[baseDraw + t].params.instanceOffset = runningOffset + t * cap;
					}
				}
			}
		}
		runningOffset += v.instanceCapacity * kStaticLodTierCount;
	}

	freeVisibleSpans_.clear();
	if (runningOffset < visiblePoolCapacity_) {
		freeVisibleSpans_.push_back({ runningOffset, visiblePoolCapacity_ - runningOffset });
	}
	bucketsDirty_ = true;
	submeshDrawParamsDirty_ = true;
}

bool GpuStaticObjectManager::AllocateVisibleRange(
	ID3D11Device* device,
	std::uint32_t needed,
	std::uint32_t& outOffset)
{
	if (needed == 0u) {
		outOffset = 0u;
		return true;
	}

	const auto tryFirstFit = [&]() -> bool {
		for (auto it = freeVisibleSpans_.begin(); it != freeVisibleSpans_.end(); ++it) {
			if (it->count >= needed) {
				outOffset = it->offset;
				if (it->count == needed) {
					freeVisibleSpans_.erase(it);
				} else {
					it->offset += needed;
					it->count -= needed;
				}
				return true;
			}
		}
		return false;
	};

	if (tryFirstFit()) {
		return true;
	}

	// Fragmented: compact resident spans contiguously and retry.
	CompactVisibleRanges();
	if (tryFirstFit()) {
		return true;
	}

	// Still insufficient: grow visibleIndicesBuf_ to accommodate the incoming variant.
	const std::uint32_t freeTail = freeVisibleSpans_.empty() ? 0u : freeVisibleSpans_.back().count;
	const std::uint32_t deficit = (needed > freeTail) ? (needed - freeTail) : needed;
	if (!GrowVisibleIndicesBuffer(device, visiblePoolCapacity_ + deficit)) {
		return false;
	}
	return tryFirstFit();
}

void GpuStaticObjectManager::EvictVariantById(std::uint32_t variantId)
{
	if (variantId >= variants_.size()) {
		return;
	}
	StaticVariantRecord& victim = variants_[variantId];
	if (victim.state != VariantResidency::Resident) {
		return;
	}

	// 1. Invalidate all targetModelIndices in GPU bucket table immediately.
	for (const std::uint32_t mIdx : victim.targetModelIndices) {
		if (mIdx < bucketsCPU_.size()) {
			bucketsCPU_[mIdx] = GpuStaticModelBucket{};
		}
	}
	bucketsDirty_ = true;

	// 2. Remove all resident submeshes belonging to victim via strictly-descending swap-and-pop.
	//    Sorting descending guarantees every moved `last` slot belongs to a different variant!
	//    Each submesh owns 3 consecutive entries (Near/Mid/Ultra-Far = slot*3 + {0,1,2}) in both
	//    `submeshDescsCPU_` and `submeshDrawParamsCPU_`, plus Mega-VB and owned Mega-IB slices.
	std::sort(victim.submeshSlots.begin(), victim.submeshSlots.end(), std::greater<std::uint32_t>{});
	for (const std::uint32_t slot : victim.submeshSlots) {
		if (slot >= residentSubmeshes_.size()) {
			continue;
		}
		{
			const ResidentStaticSubmesh& dying = residentSubmeshes_[slot];
			if (dying.vertSlabIdx != 0xFFFFFFFFu && dying.vertexCount > 0u) {
				FreeMegaVerts(dying.vertSlabIdx, dying.baseVertex, dying.vertexCount);
			}
			for (std::uint32_t t = 0u; t < kStaticLodTierCount; ++t) {
				if (dying.ownsIdxSlice[t] && dying.idxSlabIdx[t] != 0xFFFFFFFFu && dying.indexCount[t] > 0u) {
					FreeMegaIndices(dying.idxSlabIdx[t], dying.startIndex[t], dying.indexCount[t]);
				}
			}
		}

		const std::uint32_t last = static_cast<std::uint32_t>(residentSubmeshes_.size() - 1u);
		if (slot != last) {
			residentSubmeshes_[slot] = std::move(residentSubmeshes_[last]);
			const std::uint32_t dstBase = slot * kStaticLodTierCount;
			const std::uint32_t srcBase = last * kStaticLodTierCount;
			if (srcBase + (kStaticLodTierCount - 1u) < submeshDescsCPU_.size()) {
				for (std::uint32_t t = 0u; t < kStaticLodTierCount; ++t) {
					submeshDescsCPU_[dstBase + t] = submeshDescsCPU_[srcBase + t];
				}
			}
			if (srcBase + (kStaticLodTierCount - 1u) < submeshDrawParamsCPU_.size()) {
				for (std::uint32_t t = 0u; t < kStaticLodTierCount; ++t) {
					submeshDrawParamsCPU_[dstBase + t] = submeshDrawParamsCPU_[srcBase + t];
				}
			}
			const std::uint32_t movedVarId = residentSubmeshes_[slot].variantId;
			if (movedVarId < variants_.size()) {
				for (std::uint32_t& s : variants_[movedVarId].submeshSlots) {
					if (s == last) {
						s = slot;
						break;
					}
				}
			}
		}
		residentSubmeshes_.pop_back();
		if (submeshDescsCPU_.size() >= kStaticLodTierCount) {
			for (std::uint32_t t = 0u; t < kStaticLodTierCount; ++t) {
				submeshDescsCPU_.pop_back();
			}
		} else {
			submeshDescsCPU_.clear();
		}
		if (submeshDrawParamsCPU_.size() >= kStaticLodTierCount) {
			for (std::uint32_t t = 0u; t < kStaticLodTierCount; ++t) {
				submeshDrawParamsCPU_.pop_back();
			}
		} else {
			submeshDrawParamsCPU_.clear();
		}
	}
	victim.submeshSlots.clear();

	// 3. Recycle pooled bucketIndex and 3-tier visible-indices slot range.
	if (victim.bucketIndex < bucketCapacity_) {
		freeBuckets_.push_back(victim.bucketIndex);
		const std::uint32_t cBase = victim.bucketIndex * kStaticLodTierCount;
		if (cBase + (kStaticLodTierCount - 1u) < bucketZeroStreak_.size()) {
			for (std::uint32_t t = 0u; t < kStaticLodTierCount; ++t) {
				bucketZeroStreak_[cBase + t] = 0u;
			}
		}
	}
	FreeVisibleRange(victim.instanceOffset, victim.instanceCapacity * kStaticLodTierCount);

	// 4. Update stats and remove from residentVariantIds_.
	const std::uint32_t curTris = totalTriangles_.load(std::memory_order_relaxed);
	totalTriangles_.store(
		(curTris > victim.triangleCount) ? (curTris - victim.triangleCount) : 0u,
		std::memory_order_relaxed);
	const std::uint32_t curRes = residentModels_.load(std::memory_order_relaxed);
	if (curRes > 0u) {
		residentModels_.store(curRes - 1u, std::memory_order_relaxed);
	}
	evictedModels_.fetch_add(1u, std::memory_order_relaxed);

	victim.state = VariantResidency::NotLoaded;
	victim.bucketIndex = kInvalidBucketIndex;
	victim.instanceOffset = 0u;
	victim.instanceCapacity = 0u;
	victim.triangleCount = 0u;
	victim.readyTime = 0.0f;
	victim.hasMidLod = false;
	victim.hasUltraFarLod = false;

	for (std::size_t i = 0u; i < residentVariantIds_.size(); ++i) {
		if (residentVariantIds_[i] == variantId) {
			residentVariantIds_[i] = residentVariantIds_.back();
			residentVariantIds_.pop_back();
			break;
		}
	}

	submeshDescsDirty_ = true;
	submeshDrawParamsDirty_ = true;
	activeSubmeshesDirty_ = true;
}

bool GpuStaticObjectManager::EvictOneVariantFor(const StaticVariantRecord& incoming)
{
	if (residentVariantIds_.empty()) {
		return false;
	}

	// Tier 1: Prefer evicting any out-of-range resident variant (oldest lastNearFrame, then farthest).
	std::uint32_t bestOutId = kInvalidVariantId;
	std::uint64_t bestOutFrame = UINT64_MAX;
	float bestOutDistSq = -1.0f;
	double bestOutPrio = 1e300;

	// Tier 2: Otherwise evict lowest-priority in-range resident strictly below incoming / hysteresis.
	std::uint32_t bestInId = kInvalidVariantId;
	double bestInPrio = 1e300;
	float bestInDistSq = -1.0f;

	for (const std::uint32_t varId : residentVariantIds_) {
		if (varId >= variants_.size()) {
			continue;
		}
		const StaticVariantRecord& cand = variants_[varId];
		if (cand.state != VariantResidency::Resident) {
			continue;
		}

		if (cand.lastNearFrame < lastSpatialScanFrame_) {
			const bool better =
				(bestOutId == kInvalidVariantId) ||
				(cand.lastNearFrame < bestOutFrame) ||
				(cand.lastNearFrame == bestOutFrame && cand.lastDistCellsSq > bestOutDistSq) ||
				(cand.lastNearFrame == bestOutFrame && cand.lastDistCellsSq == bestOutDistSq && cand.lastPriority < bestOutPrio);
			if (better) {
				bestOutId = varId;
				bestOutFrame = cand.lastNearFrame;
				bestOutDistSq = cand.lastDistCellsSq;
				bestOutPrio = cand.lastPriority;
			}
		} else if (cand.lastPriority * kEvictHysteresisFactor < incoming.lastPriority) {
			const bool better =
				(bestInId == kInvalidVariantId) ||
				(cand.lastPriority < bestInPrio) ||
				(cand.lastPriority == bestInPrio && cand.lastDistCellsSq > bestInDistSq);
			if (better) {
				bestInId = varId;
				bestInPrio = cand.lastPriority;
				bestInDistSq = cand.lastDistCellsSq;
			}
		}
	}

	const std::uint32_t victimId = (bestOutId != kInvalidVariantId) ? bestOutId : bestInId;
	if (victimId == kInvalidVariantId) {
		return false;
	}

	EvictVariantById(victimId);
	return true;
}

void GpuStaticObjectManager::RebuildActiveSubmeshList()
{
	std::uint32_t count = 0u;
	for (const std::uint32_t varId : residentVariantIds_) {
		if (varId < variants_.size() &&
			variants_[varId].state == VariantResidency::Resident &&
			(!hasScannedCamera_ || variants_[varId].lastNearFrame == lastSpatialScanFrame_)) {
			count += static_cast<std::uint32_t>(variants_[varId].submeshSlots.size());
		}
	}
	activeSubmeshCount_ = count;
	activeSubmeshesDirty_ = false;
}

void GpuStaticObjectManager::EnqueueInRangeVariants()
{
	if (inRangeIds_.empty()) {
		hasMoreInRangeToLoad_ = false;
		return;
	}

	// Determine whether any eviction headroom exists when pool is full so we avoid queuing unwinnable jobs.
	bool hasOutOfRangeResident = false;
	double minInRangeResidentPrio = 1e300;
	for (const std::uint32_t varId : residentVariantIds_) {
		if (varId >= variants_.size()) {
			continue;
		}
		const auto& rv = variants_[varId];
		if (rv.state != VariantResidency::Resident) {
			continue;
		}
		if (rv.lastNearFrame < lastSpatialScanFrame_) {
			hasOutOfRangeResident = true;
			break;
		}
		if (rv.lastPriority < minInRangeResidentPrio) {
			minInRangeResidentPrio = rv.lastPriority;
		}
	}

	const std::uint64_t curGen = generation_.load(std::memory_order_acquire);
	const bool poolFull = (residentVariantIds_.size() >= effectiveMaxModels_);

	bool addedAny = false;
	bool remainingUnqueued = false;
	{
		std::scoped_lock lk(queueMutex_);

		// Prune out-of-range queued jobs on fast-travel / camera movement and refresh priorities.
		for (auto it = prepareQueue_.begin(); it != prepareQueue_.end();) {
			if (it->variantId >= variants_.size() ||
				variants_[it->variantId].lastNearFrame != lastSpatialScanFrame_) {
				if (it->variantId < variants_.size() &&
					variants_[it->variantId].state == VariantResidency::Queued) {
					variants_[it->variantId].state = VariantResidency::NotLoaded;
				}
				it = prepareQueue_.erase(it);
			} else {
				it->priority = variants_[it->variantId].lastPriority;
				++it;
			}
		}

		// Enqueue highest-priority NotLoaded variants within top effectiveMaxModels_ in-range candidates.
		std::uint32_t consideredValid = 0u;
		for (const std::uint32_t varId : inRangeIds_) {
			StaticVariantRecord& v = variants_[varId];
			if (v.state == VariantResidency::Failed) {
				continue;
			}
			if (consideredValid >= effectiveMaxModels_) {
				break;
			}
			++consideredValid;

			if (v.state != VariantResidency::NotLoaded) {
				continue;
			}
			if (poolFull && !hasOutOfRangeResident &&
				v.lastPriority <= minInRangeResidentPrio * kEvictHysteresisFactor) {
				// All remaining candidates are sorted by descending priority, so none can beat the pool.
				break;
			}
			if (prepareQueue_.size() >= kMaxPrepareQueueDepth) {
				remainingUnqueued = true;
				break;
			}

			PrepareJob pj{};
			pj.generation = curGen;
			pj.variantId = varId;
			pj.priority = v.lastPriority;
			pj.modelPath = v.modelPath;
			pj.extra = v.extra;
			pj.isLandmark = v.isLandmark;
			pj.forceInclude = v.ruleForceInclude;
			pj.emissiveScale = v.ruleEmissiveScale;
			pj.disableAnimation = v.ruleDisableAnimation;
			pj.spinSpeedOverride = v.ruleSpinSpeed;
			pj.spinAxisOverride = v.ruleSpinAxis;
			pj.spinPivotOverride = v.ruleSpinPivot;
			v.state = VariantResidency::Queued;
			prepareQueue_.push_back(std::move(pj));
			addedAny = true;
		}

		if (prepareQueue_.size() > 1u) {
			std::sort(prepareQueue_.begin(), prepareQueue_.end(), [](const PrepareJob& a, const PrepareJob& b) {
				if (a.priority != b.priority) {
					return a.priority > b.priority;
				}
				return a.variantId < b.variantId;
			});
		}
	}

	hasMoreInRangeToLoad_ = remainingUnqueued;
	if (addedAny) {
		queueCv_.notify_all();
	}
}

void GpuStaticObjectManager::UpdateSpatialResidency(const Vec3& cameraPos, float maxRenderDistance)
{
	const float effDist = (maxRenderDistance > 1.0f) ? maxRenderDistance : 200000.0f;
	const std::int32_t camCellX = static_cast<std::int32_t>(std::floor(cameraPos.x * (1.0f / 4096.0f)));
	const std::int32_t camCellY = static_cast<std::int32_t>(std::floor(cameraPos.y * (1.0f / 4096.0f)));
	const std::int32_t cellRadius = std::clamp(
		static_cast<std::int32_t>(std::ceil(effDist * (1.0f / 4096.0f))) + 2,
		4,
		256);

	lastSpatialScanFrame_ = tickFrame_;
	lastCamCellX_ = camCellX;
	lastCamCellY_ = camCellY;
	lastScanMaxRenderDist_ = effDist;
	hasScannedCamera_ = true;

	inRangeIds_.clear();

	const std::int32_t minY = camCellY - cellRadius;
	const std::int32_t maxY = camCellY + cellRadius;
	const std::int32_t minX = camCellX - cellRadius;
	const std::int32_t maxX = camCellX + cellRadius;
	const float camCellFx = cameraPos.x * (1.0f / 4096.0f);
	const float camCellFy = cameraPos.y * (1.0f / 4096.0f);
	const float maxCellDistSq = static_cast<float>(cellRadius * cellRadius);

	// Binary search first cell row >= minY, then linearly scan contiguous cache-friendly slice.
	auto it = std::lower_bound(
		spatialCells_.begin(),
		spatialCells_.end(),
		minY,
		[](const SpatialCellEntry& cell, std::int32_t y) { return cell.cellY < y; });

	for (; it != spatialCells_.end() && it->cellY <= maxY; ++it) {
		if (it->cellX < minX || it->cellX > maxX) {
			continue;
		}
		const float dx = (static_cast<float>(it->cellX) + 0.5f) - camCellFx;
		const float dy = (static_cast<float>(it->cellY) + 0.5f) - camCellFy;
		const float distCellsSq = dx * dx + dy * dy;
		if (distCellsSq > maxCellDistSq) {
			continue;
		}

		const std::uint32_t endVar = it->firstVariant + it->variantCount;
		for (std::uint32_t k = it->firstVariant; k < endVar; ++k) {
			const std::uint32_t varId = cellVariantIds_[k];
			StaticVariantRecord& v = variants_[varId];
			if (v.lastNearFrame != tickFrame_) {
				v.lastNearFrame = tickFrame_;
				v.lastDistCellsSq = distCellsSq;
				v.inRangeMinCellX = it->cellX;
				v.inRangeMaxCellX = it->cellX;
				v.inRangeMinCellY = it->cellY;
				v.inRangeMaxCellY = it->cellY;
				inRangeIds_.push_back(varId);
			} else {
				if (distCellsSq < v.lastDistCellsSq) {
					v.lastDistCellsSq = distCellsSq;
				}
				if (it->cellX < v.inRangeMinCellX) v.inRangeMinCellX = it->cellX;
				if (it->cellX > v.inRangeMaxCellX) v.inRangeMaxCellX = it->cellX;
				if (it->cellY < v.inRangeMinCellY) v.inRangeMinCellY = it->cellY;
				if (it->cellY > v.inRangeMaxCellY) v.inRangeMaxCellY = it->cellY;
			}
		}
	}

	std::uint32_t validInRangeCount = 0u;
	for (const std::uint32_t varId : inRangeIds_) {
		StaticVariantRecord& v = variants_[varId];
		const float pad = std::max(v.maxWorldReach, v.approxBoundRadius) + 64.0f;
		float boxMinX = static_cast<float>(v.inRangeMinCellX) * 4096.0f - pad;
		float boxMaxX = static_cast<float>(v.inRangeMaxCellX + 1) * 4096.0f + pad;
		float boxMinY = static_cast<float>(v.inRangeMinCellY) * 4096.0f - pad;
		float boxMaxY = static_cast<float>(v.inRangeMaxCellY + 1) * 4096.0f + pad;
		float boxMinZ = -65536.0f;
		float boxMaxZ = 65536.0f;
		if (v.worldBoxValid) {
			boxMinX = std::max(boxMinX, v.worldBox.min.x);
			boxMaxX = std::min(boxMaxX, v.worldBox.max.x);
			boxMinY = std::max(boxMinY, v.worldBox.min.y);
			boxMaxY = std::min(boxMaxY, v.worldBox.max.y);
			boxMinZ = v.worldBox.min.z;
			boxMaxZ = v.worldBox.max.z;
			if (boxMinX > boxMaxX) {
				boxMinX = v.worldBox.min.x;
				boxMaxX = v.worldBox.max.x;
			}
			if (boxMinY > boxMaxY) {
				boxMinY = v.worldBox.min.y;
				boxMaxY = v.worldBox.max.y;
			}
		}
		v.inRangeBox.min = { boxMinX, boxMinY, boxMinZ };
		v.inRangeBox.max = { boxMaxX, boxMaxY, boxMaxZ };
		v.inRangeBoxValid = true;

		const double radius = std::max(32.0, static_cast<double>(v.approxBoundRadius));
		const double denom = std::max(1.0, static_cast<double>(v.lastDistCellsSq));
		double score = (radius * radius) / denom;
		if (v.hasDistantLod) {
			score *= 2.5;
		}
		if (v.isLandmark) {
			score *= 6.0;
		}
		if (radius >= 1024.0) {
			score *= 4.0;
		}
		v.lastPriority = score;
		if (v.state != VariantResidency::Failed) {
			++validInRangeCount;
		}
	}

	std::sort(inRangeIds_.begin(), inRangeIds_.end(), [&](std::uint32_t a, std::uint32_t b) {
		const double pa = variants_[a].lastPriority;
		const double pb = variants_[b].lastPriority;
		if (pa != pb) {
			return pa > pb;
		}
		return a < b;
	});

	inRangeVariants_.store(validInRangeCount, std::memory_order_relaxed);
	const std::uint32_t curRes = residentModels_.load(std::memory_order_relaxed);
	totalModelsQueued_.store(
		std::min<std::uint32_t>(effectiveMaxModels_, std::max<std::uint32_t>(validInRangeCount, curRes)),
		std::memory_order_relaxed);

	EnqueueInRangeVariants();
	activeSubmeshesDirty_ = true;
}

void GpuStaticObjectManager::PushFailedJob(std::uint64_t generation, std::uint32_t variantId)
{
	skippedOrFailed_.fetch_add(1u, std::memory_order_relaxed);
	std::scoped_lock lk(queueMutex_);
	failedQueue_.push_back({ generation, variantId });
}

// ============================================================================
// Background Worker Pool (Authored `_lod_0.nif` -> QEM Fallback -> DDC Cache)
// ============================================================================

void GpuStaticObjectManager::WorkerLoop(std::stop_token st)
{
	while (!st.stop_requested()) {
		PrepareJob job{};
		{
			std::unique_lock lk(queueMutex_);
			queueCv_.wait(lk, st, [&]() {
				return !prepareQueue_.empty() && uploadQueue_.size() < kMaxUploadQueueDepth;
			});
			if (st.stop_requested()) {
				break;
			}
			job = std::move(prepareQueue_.front());
			prepareQueue_.pop_front();
		}
		if (job.generation != generation_.load(std::memory_order_acquire)) {
			continue;
		}
		ProcessPrepareJob(std::move(job));
	}
}

void GpuStaticObjectManager::ProcessPrepareJob(PrepareJob&& job)
{
	if (!vfs_ || !diskCache_) {
		PushFailedJob(job.generation, job.variantId);
		return;
	}

	NifLoader loader;
	std::optional<std::vector<std::uint8_t>> nifBytes;
	std::optional<NifModel> modelOpt;
	std::string activeMeshPath;
	bool usedAuthoredLod = false;

	// 1. Prefer authored STAT MNAM `_lod_0.nif` when enabled and valid in VFS.
	if (config_.preferAuthoredLodMesh && !job.extra.lodMeshPath.empty()) {
		if (auto lodBytes = vfs_->ReadFile(job.extra.lodMeshPath); lodBytes && !lodBytes->empty()) {
			auto lodModel = loader.LoadFromMemory(*lodBytes, job.extra.lodMeshPath, pbrCatalog_.get());
			if (lodModel && !lodModel->submeshes.empty() && lodModel->bounds.IsValid()) {
				nifBytes = std::move(lodBytes);
				modelOpt = std::move(lodModel);
				activeMeshPath = job.extra.lodMeshPath;
				usedAuthoredLod = true;
			}
		}
	}

	// 2. Fallback to full `.nif` + MODS -> TXST alternate texture overrides + TruePbrCatalog.
	if (!modelOpt) {
		nifBytes = vfs_->ReadFile(job.modelPath);
		if (!nifBytes || nifBytes->empty()) {
			PushFailedJob(job.generation, job.variantId);
			return;
		}
		modelOpt = loader.LoadFromMemory(*nifBytes, job.modelPath, pbrCatalog_.get());
		if (!modelOpt || modelOpt->submeshes.empty() || !modelOpt->bounds.IsValid()) {
			PushFailedJob(job.generation, job.variantId);
			return;
		}
		activeMeshPath = job.modelPath;
		if (textureSets_ && !job.extra.alternateTextures.empty()) {
			(void)ApplyTextureSetOverrides(*modelOpt, job.extra, *textureSets_, pbrCatalog_.get());
		}
	}

	// Guard against tiny clutter unless explicitly flagged HasDistantLOD / authored LOD / rule forceInclude.
	if (!usedAuthoredLod && !job.extra.hasDistantLodFlag && !job.forceInclude) {
		const Vec3 size = modelOpt->bounds.max - modelOpt->bounds.min;
		const float maxSpan = std::max({ size.x, size.y, size.z });
		if (maxSpan < config_.minStaticSpan) {
			PushFailedJob(job.generation, job.variantId);
			return;
		}
	}

	// 3. Compute content-addressed DDC key covering mesh bytes, LOD mode, 3-tier QEM settings,
	//    resolved MODS/PBR/glow textures, emissive parameters, directional snow, and M5A rule overrides.
	const std::uint32_t ratioPct = static_cast<std::uint32_t>(std::lround(config_.targetTriangleRatio * 100.0f));
	const std::uint32_t farRatioPct = static_cast<std::uint32_t>(std::lround(config_.farLodTriangleRatio * 100.0f));
	const std::uint32_t ultraFarRatioPct = static_cast<std::uint32_t>(std::lround(config_.ultraFarLodTriangleRatio * 100.0f));
	const float snowCosThreshold = ComputeSnowCosThreshold(job.extra);

	const bool isPreAuthoredLod = usedAuthoredLod || IsPreAuthoredLodMeshPath(activeMeshPath);
	const bool isLandmarkMesh = job.isLandmark;

	ContentHasher hasher;
	hasher.UpdateU32(kStaticDdcFormatVersion);
	hasher.UpdateU32(StaticMeshAssetBlob::kVersion);
	hasher.UpdateU32((usedAuthoredLod ? 1u : 0u) | (isPreAuthoredLod ? 2u : 0u) | (isLandmarkMesh ? 4u : 0u));
	hasher.UpdateU32(ratioPct);
	hasher.UpdateU32(config_.maxSubmeshTriangles);
	hasher.UpdateU32(farRatioPct);
	hasher.UpdateU32(config_.farLodMinTriangles);
	hasher.UpdateU32(ultraFarRatioPct);
	hasher.UpdateU32(config_.ultraFarLodMinTriangles);
	hasher.UpdateU32(job.extra.isDirectionalSnow ? 1u : 0u);
	hasher.UpdateU32(static_cast<std::uint32_t>(std::lround(snowCosThreshold * 10000.0f)));
	hasher.UpdateU32(static_cast<std::uint32_t>(QuantizeFloat1e4(job.emissiveScale)));
	hasher.UpdateU32(job.disableAnimation ? 1u : 0u);
	hasher.UpdateU32(job.spinSpeedOverride.has_value() ? static_cast<std::uint32_t>(QuantizeFloat1e4(*job.spinSpeedOverride)) : 0x80000000u);
	if (job.spinAxisOverride.has_value()) {
		hasher.UpdateU32(static_cast<std::uint32_t>(QuantizeFloat1e4(job.spinAxisOverride->x)));
		hasher.UpdateU32(static_cast<std::uint32_t>(QuantizeFloat1e4(job.spinAxisOverride->y)));
		hasher.UpdateU32(static_cast<std::uint32_t>(QuantizeFloat1e4(job.spinAxisOverride->z)));
	}
	if (job.spinPivotOverride.has_value()) {
		hasher.UpdateU32(static_cast<std::uint32_t>(QuantizeFloat1e4(job.spinPivotOverride->x)));
		hasher.UpdateU32(static_cast<std::uint32_t>(QuantizeFloat1e4(job.spinPivotOverride->y)));
		hasher.UpdateU32(static_cast<std::uint32_t>(QuantizeFloat1e4(job.spinPivotOverride->z)));
	}
	hasher.Update(activeMeshPath);
	hasher.Update(*nifBytes);

	bool isTruePbr = false;
	for (const NifSubmesh& sm : modelOpt->submeshes) {
		const std::string& normPath = !sm.material.pbr.normalOverridePath.empty()
			? sm.material.pbr.normalOverridePath
			: sm.material.textureSlots[1];
		hasher.Update(sm.material.textureSlots[0]);
		hasher.Update(normPath);
		hasher.Update(sm.material.pbr.rmaosPath);
		hasher.Update(sm.material.textureSlots[2]);
		hasher.UpdateU32(
			(sm.material.pbr.isTruePbr ? 1u : 0u) |
			(sm.material.hasGlowMap ? 2u : 0u) |
			(sm.material.externalEmittance ? 4u : 0u) |
			(sm.material.alphaBlendEnabled ? 8u : 0u) |
			(sm.material.alphaTestEnabled ? 16u : 0u) |
			(sm.material.isDecal ? 32u : 0u) |
			(sm.material.isRefraction ? 64u : 0u) |
			(sm.material.isBillboard ? 128u : 0u));
		if (sm.material.pbr.isTruePbr) {
			isTruePbr = true;
		}
	}
	const ContentHash key = hasher.Finalize();

	// 4. Check DDC cache (`StreamLOD/DDC/statics/<hh>/<hash>.s3d`).
	StaticMeshAssetBlob blob{};
	bool fromCache = false;
	if (auto cachedBytes = diskCache_->Get("statics", key, "s3d")) {
		if (auto decoded = StaticMeshAssetBlob::Deserialize(*cachedBytes)) {
			if (!decoded->submeshes.empty()) {
				blob = std::move(*decoded);
				fromCache = true;
				usedAuthoredLod = blob.usedAuthoredLod;
			}
		}
	}

	// 5. On DDC miss: filter translucent/decal shells, simplify only if requested or oversized,
	//    merge identical-material submeshes within the NIF (2.5x-3x fewer draw calls!), generate
	//    shared-vertex border-locked Mid LOD1 + Ultra-Far LOD2 index buffers, pack vertices to
	//    24-byte PackedStaticVertex, and persist DDC v4 blob.
	if (!fromCache) {
		blob.framingSphere = ComputeTightModelSphere(*modelOpt);
		blob.isTruePbr = isTruePbr;
		blob.usedAuthoredLod = usedAuthoredLod;
		blob.isDirectionalSnow = job.extra.isDirectionalSnow;
		blob.submeshes.reserve(std::min<std::size_t>(modelOpt->submeshes.size(), kMaxSubmeshesPerStaticModel));
		std::vector<std::vector<NifVertex>> unpackedVerts;
		unpackedVerts.reserve(std::min<std::size_t>(modelOpt->submeshes.size(), kMaxSubmeshesPerStaticModel));

		std::unordered_map<StaticMaterialMergeKey, std::size_t, StaticMaterialMergeKeyHash> mergeGroups;
		mergeGroups.reserve(modelOpt->submeshes.size());

		bool ranSimplifier = false;
		for (const NifSubmesh& sm : modelOpt->submeshes) {
			if (sm.vertices.empty() || sm.indices.size() < 3u) {
				continue;
			}

			// Never feed BSEffectShaderProperty shapes (waterwheel spray emitters, fire/smoke/waterfalls),
			// refraction/heat-shimmer distortion planes (`SLSF1_Refraction` / `SLSF1_Fire_Refraction` such
			// as `Heat:0` / `Warp` on campfires), `NiBillboardNode` sprite cards, additive blends,
			// translucent alpha-blended submeshes, or coplanar soft/vertex-alpha decals.
			// Exception: solid glow-mapped burning logs/embers (`Wood:2`, `L2_Wood`, `EmbersBase`) author
			// `NiAlphaProperty(4333)` (`blend=True, test=False, thresh>=128`) only for charred ends —
			// promote them to alpha-tested opaque geometry so they render with depth, normals, and glow!
			if (sm.material.isEffectShader || sm.material.isRefraction || sm.material.isBillboard) {
				continue;
			}
			if (sm.material.isAdditiveBlend) {
				continue;
			}
			const std::string& slot2 = sm.material.textureSlots[2];
			const bool hasTruePbrGlowTex =
				sm.material.ownEmit &&
				!slot2.empty() &&
				EndsWithIgnoreCaseAscii(slot2, "_g.dds");
			const bool hasValidGlowTex =
				(sm.material.hasGlowMap || hasTruePbrGlowTex) &&
				!slot2.empty() &&
				!EndsWithIgnoreCaseAscii(slot2, "_rmaos.dds");
			const bool keepSolidGlowingLogs =
				sm.material.alphaBlendEnabled &&
				!sm.material.alphaTestEnabled &&
				!sm.material.isDecal &&
				hasValidGlowTex &&
				sm.material.alpha >= 0.99f &&
				sm.material.alphaTestThreshold >= 0.25f;
			if (sm.material.alphaBlendEnabled && !sm.material.alphaTestEnabled && !keepSolidGlowingLogs) {
				continue;
			}
			if (sm.material.isDecal && (!sm.material.alphaTestEnabled || sm.material.vertexAlphaEnabled)) {
				continue;
			}
			if (sm.material.alpha < 0.1f) {
				continue;
			}
			if (sm.material.externalEmittance && sm.material.alpha < 0.99f) {
				continue;
			}
			const bool effectiveAlphaTest = sm.material.alphaTestEnabled || keepSolidGlowingLogs;

			const std::size_t inputTris = sm.indices.size() / 3u;
			float effectiveRatio = isPreAuthoredLod ? 1.0f : config_.targetTriangleRatio;
			if (isLandmarkMesh && !isPreAuthoredLod) {
				effectiveRatio = std::max(effectiveRatio, 0.70f);
			}
			if (config_.maxSubmeshTriangles > 0u && inputTris > config_.maxSubmeshTriangles) {
				const float clampRatio =
					static_cast<float>(config_.maxSubmeshTriangles) / static_cast<float>(inputTris);
				effectiveRatio = std::min(effectiveRatio, clampRatio);
			}
			effectiveRatio = std::clamp(effectiveRatio, 0.05f, 1.0f);

			std::vector<NifVertex> subVerts;
			std::vector<std::uint32_t> subIndices;
			if (effectiveRatio < 0.999f && inputTris > 12u) {
				MeshSimplifyOptions opts{};
				opts.targetIndexRatio = effectiveRatio;
				opts.maxGeometricError = (inputTris > config_.maxSubmeshTriangles) ? 0.12f : 0.06f;
				opts.lockBorders = true;
				opts.preserveFoliageSilhouette = effectiveAlphaTest;

				SimplifiedSubmesh simp = MeshSimplifier::Simplify(sm.vertices, sm.indices, opts);
				if (simp.vertices.empty() || simp.indices.size() < 3u) {
					continue;
				}
				subVerts = std::move(simp.vertices);
				subIndices = std::move(simp.indices);
				ranSimplifier = true;
			} else {
				subVerts = sm.vertices;
				const std::size_t vCount = subVerts.size();
				const std::size_t triCount = sm.indices.size() / 3u;
				subIndices.reserve(triCount * 3u);
				for (std::size_t t = 0u; t < triCount; ++t) {
					const std::uint32_t i0 = sm.indices[t * 3u + 0u];
					const std::uint32_t i1 = sm.indices[t * 3u + 1u];
					const std::uint32_t i2 = sm.indices[t * 3u + 2u];
					if (i0 < vCount && i1 < vCount && i2 < vCount) {
						subIndices.push_back(i0);
						subIndices.push_back(i1);
						subIndices.push_back(i2);
					}
				}
				if (subIndices.size() < 3u) {
					continue;
				}
			}

			const std::string& resolvedNormal = !sm.material.pbr.normalOverridePath.empty()
				? sm.material.pbr.normalOverridePath
				: sm.material.textureSlots[1];

			std::string diffusePath = sm.material.textureSlots[0];
			std::string normalPath = sm.material.isModelSpaceNormals ? std::string{} : resolvedNormal;
			std::string rmaosPath = sm.material.pbr.rmaosPath;
			std::string glowPath;
			const std::array<float, 3> colorScale = sm.material.pbr.colorScale;
			const float specularLevel = sm.material.pbr.specularLevel;
			const float alphaTestThreshold = effectiveAlphaTest ? sm.material.alphaTestThreshold : 0.5f;
			const float roughnessScale = sm.material.pbr.roughnessScale;
			const float roughnessOffset = sm.material.pbr.roughnessOffset;

			// Real opaque GlowMap / OwnEmit support (including TruePBR `_g.dds` slot 2 while guarding against `_rmaos.dds`).
			if (hasValidGlowTex) {
				glowPath = slot2;
			}

			std::array<float, 3> emitCol{
				std::isfinite(sm.material.emissiveColor[0]) ? std::clamp(sm.material.emissiveColor[0], 0.0f, 4.0f) : 0.0f,
				std::isfinite(sm.material.emissiveColor[1]) ? std::clamp(sm.material.emissiveColor[1], 0.0f, 4.0f) : 0.0f,
				std::isfinite(sm.material.emissiveColor[2]) ? std::clamp(sm.material.emissiveColor[2], 0.0f, 4.0f) : 0.0f
			};
			float emitMult = std::isfinite(sm.material.emissiveMultiple)
				? std::clamp(sm.material.emissiveMultiple, 0.0f, 8.0f)
				: 0.0f;
			const float maxEmitCol = std::max({ emitCol[0], emitCol[1], emitCol[2] });

			std::array<float, 3> finalEmitCol{ 0.0f, 0.0f, 0.0f };
			float finalEmitMult = 0.0f;
			if (hasValidGlowTex) {
				if (maxEmitCol <= 1e-4f && sm.material.externalEmittance) {
					// Skyrim external-emittance windows with (0,0,0) NIF color receive warm weather window glow.
					emitCol = { 1.0f, 0.78f, 0.48f };
					emitMult = std::max(emitMult, 1.0f);
				}
				if (std::max({ emitCol[0], emitCol[1], emitCol[2] }) > 1e-4f && emitMult > 1e-4f) {
					finalEmitCol = emitCol;
					finalEmitMult = emitMult;
				}
			} else if (sm.material.ownEmit && !sm.material.hasGlowMap && maxEmitCol > 1e-4f && emitMult > 1e-4f) {
				finalEmitCol = emitCol;
				finalEmitMult = emitMult;
			}

			if (finalEmitMult > 1e-4f && std::isfinite(job.emissiveScale)) {
				finalEmitMult = std::clamp(finalEmitMult * std::max(job.emissiveScale, 0.0f), 0.0f, 16.0f);
			}

			// Resolve M5A rigid spin animation (NIF controller + optional RuleCatalog overrides).
			std::array<float, 3> animPivot{ 0.0f, 0.0f, 0.0f };
			std::array<float, 3> animAxis{ 0.0f, 0.0f, 1.0f };
			float animAngularSpeed = 0.0f;
			if (!job.disableAnimation) {
				if (sm.spinAnim.active) {
					animPivot = { sm.spinAnim.pivot.x, sm.spinAnim.pivot.y, sm.spinAnim.pivot.z };
					animAxis = { sm.spinAnim.axis.x, sm.spinAnim.axis.y, sm.spinAnim.axis.z };
					animAngularSpeed = sm.spinAnim.angularSpeedRadPerSec;
				}
				if (job.spinSpeedOverride.has_value()) {
					animAngularSpeed = *job.spinSpeedOverride;
				}
				if (job.spinAxisOverride.has_value()) {
					const Vec3 n = Normalize(*job.spinAxisOverride, { 0.0f, 0.0f, 1.0f });
					animAxis = { n.x, n.y, n.z };
				}
				if (job.spinPivotOverride.has_value()) {
					animPivot = { job.spinPivotOverride->x, job.spinPivotOverride->y, job.spinPivotOverride->z };
				}
				if (!std::isfinite(animAngularSpeed) || std::abs(animAngularSpeed) <= 1e-4f) {
					animAngularSpeed = 0.0f;
					animPivot = { 0.0f, 0.0f, 0.0f };
					animAxis = { 0.0f, 0.0f, 1.0f };
				}
			}

			std::uint32_t mFlags = StaticMeshMaterialFlags::None;
			if (effectiveAlphaTest) mFlags |= StaticMeshMaterialFlags::AlphaTest;
			if (sm.material.vertexColorsEnabled) mFlags |= StaticMeshMaterialFlags::VertexColors;
			if (sm.material.doubleSided) mFlags |= StaticMeshMaterialFlags::DoubleSided;
			if (sm.material.pbr.isTruePbr) mFlags |= StaticMeshMaterialFlags::TruePbr;
			if (sm.material.pbr.isFoliage) mFlags |= StaticMeshMaterialFlags::Foliage;
			if (sm.material.isModelSpaceNormals) mFlags |= StaticMeshMaterialFlags::ModelSpaceNormals;
			if (!normalPath.empty() && !sm.material.isModelSpaceNormals) {
				mFlags |= StaticMeshMaterialFlags::HasNormalMap;
			}
			if (job.extra.isDirectionalSnow) {
				mFlags |= StaticMeshMaterialFlags::DirectionalSnow;
			}
			if (!glowPath.empty() && finalEmitMult > 1e-4f) {
				mFlags |= StaticMeshMaterialFlags::HasGlowMap;
			}
			if (sm.material.externalEmittance && finalEmitMult > 1e-4f) {
				mFlags |= StaticMeshMaterialFlags::ExternalEmittance;
			}
			if (sm.material.vertexAlphaEnabled && sm.material.vertexColorsEnabled) {
				mFlags |= StaticMeshMaterialFlags::HasVertexAlpha;
			}

			StaticMaterialMergeKey mKey{};
			mKey.diffusePath = diffusePath;
			mKey.normalPath = normalPath;
			mKey.rmaosPath = rmaosPath;
			mKey.glowPath = glowPath;
			mKey.materialFlags = mFlags;
			mKey.alphaTestThresholdQ = QuantizeFloat1e4(alphaTestThreshold);
			mKey.colorScaleQ = {
				QuantizeFloat1e4(colorScale[0]),
				QuantizeFloat1e4(colorScale[1]),
				QuantizeFloat1e4(colorScale[2])
			};
			mKey.specularLevelQ = QuantizeFloat1e4(specularLevel);
			mKey.roughnessScaleQ = QuantizeFloat1e4(roughnessScale);
			mKey.roughnessOffsetQ = QuantizeFloat1e4(roughnessOffset);
			mKey.snowCosThresholdQ = QuantizeFloat1e4(snowCosThreshold);
			mKey.emissiveColorQ = {
				QuantizeFloat1e4(finalEmitCol[0]),
				QuantizeFloat1e4(finalEmitCol[1]),
				QuantizeFloat1e4(finalEmitCol[2])
			};
			mKey.emissiveMultipleQ = QuantizeFloat1e4(finalEmitMult);
			mKey.animPivotQ = {
				QuantizeFloat1e4(animPivot[0]),
				QuantizeFloat1e4(animPivot[1]),
				QuantizeFloat1e4(animPivot[2])
			};
			mKey.animAxisQ = {
				QuantizeFloat1e4(animAxis[0]),
				QuantizeFloat1e4(animAxis[1]),
				QuantizeFloat1e4(animAxis[2])
			};
			mKey.animSpeedQ = QuantizeFloat1e4(animAngularSpeed);

			auto grpIt = mergeGroups.find(mKey);
			bool canMerge = false;
			if (grpIt != mergeGroups.end()) {
				const auto& dst = blob.submeshes[grpIt->second];
				const auto& dstVerts = unpackedVerts[grpIt->second];
				const std::size_t mergedTris = (dst.indices.size() + subIndices.size()) / 3u;
				const std::size_t mergedVerts = dstVerts.size() + subVerts.size();
				if (mergedTris <= kMaxMergedSubmeshTriangles && mergedVerts <= kMaxMergedSubmeshVertices) {
					canMerge = true;
				}
			}

			if (canMerge) {
				SimplifiedStaticSubmeshAsset& dst = blob.submeshes[grpIt->second];
				auto& dstVerts = unpackedVerts[grpIt->second];
				const std::uint32_t baseVertex = static_cast<std::uint32_t>(dstVerts.size());
				dstVerts.insert(dstVerts.end(), subVerts.begin(), subVerts.end());
				dst.indices.reserve(dst.indices.size() + subIndices.size());
				for (const std::uint32_t idx : subIndices) {
					dst.indices.push_back(baseVertex + idx);
				}
			} else {
				if (blob.submeshes.size() >= kMaxSubmeshesPerStaticModel) {
					continue;
				}
				SimplifiedStaticSubmeshAsset asset{};
				asset.diffusePath = std::move(diffusePath);
				asset.normalPath = std::move(normalPath);
				asset.rmaosPath = std::move(rmaosPath);
				asset.glowPath = std::move(glowPath);
				asset.colorScale = colorScale;
				asset.specularLevel = specularLevel;
				asset.alphaTestThreshold = alphaTestThreshold;
				asset.roughnessScale = roughnessScale;
				asset.roughnessOffset = roughnessOffset;
				asset.snowCosThreshold = snowCosThreshold;
				asset.emissiveColor = finalEmitCol;
				asset.emissiveMultiple = finalEmitMult;
				asset.materialFlags = mFlags;
				asset.animPivot = animPivot;
				asset.animAxis = animAxis;
				asset.animAngularSpeed = animAngularSpeed;
				asset.indices = std::move(subIndices);

				const std::size_t newIdx = blob.submeshes.size();
				blob.submeshes.push_back(std::move(asset));
				unpackedVerts.push_back(std::move(subVerts));
				mergeGroups[std::move(mKey)] = newIdx;
			}
		}

		if (blob.submeshes.empty()) {
			PushFailedJob(job.generation, job.variantId);
			return;
		}

		// Recompute tight framing sphere from the surviving opaque/alpha-tested submeshes only
		// (excludes stripped heat-refraction billboards & BSEffectShader flame/smoke cones).
		{
			Aabb survivingBounds{};
			for (const auto& verts : unpackedVerts) {
				for (const NifVertex& v : verts) {
					survivingBounds.Expand(v.position);
				}
			}
			if (survivingBounds.IsValid()) {
				const Vec3 center = survivingBounds.Center();
				float maxDistSq = 0.0f;
				for (const auto& verts : unpackedVerts) {
					for (const NifVertex& v : verts) {
						const Vec3 d = v.position - center;
						maxDistSq = std::max(maxDistSq, d.x * d.x + d.y * d.y + d.z * d.z);
					}
				}
				const float radius = maxDistSq > 1e-4f
					? (std::sqrt(maxDistSq) * 1.02f)
					: ComputeFramingSphere(survivingBounds).radius;
				blob.framingSphere = { center, std::max(radius, 1.0f) };
			}
		}

		// Generate shared-vertex border-locked Mid LOD1 & Ultra-Far LOD2 index buffers (zero extra vertex VRAM!)
		// BEFORE packing NifVertex -> 24-byte PackedStaticVertex.
		// Pre-authored `_lod.nif` castle/palace base meshes (e.g. wrcastlemainbuilding01lod.nif, sbluepalace_lod.nif)
		// are already artist-decimated and must NOT be further crushed into broken silhouettes unless huge (>4000 tris).
		// Major landmarks use higher triangle floors, gentler ratios, and never allow sloppy topology-breaking collapses.
		const float effMidRatio = isLandmarkMesh
			? std::max(config_.farLodTriangleRatio, 0.50f)
			: config_.farLodTriangleRatio;
		const float effUltraRatio = isLandmarkMesh
			? std::max(config_.ultraFarLodTriangleRatio, 0.30f)
			: config_.ultraFarLodTriangleRatio;
		const std::uint32_t effMidMinTris = isPreAuthoredLod
			? std::max(config_.farLodMinTriangles, 4000u)
			: (isLandmarkMesh ? std::max(config_.farLodMinTriangles, 900u) : config_.farLodMinTriangles);
		const std::uint32_t effUltraMinTris = isPreAuthoredLod
			? std::max(config_.ultraFarLodMinTriangles, 6000u)
			: (isLandmarkMesh ? std::max(config_.ultraFarLodMinTriangles, 2400u) : std::max(config_.ultraFarLodMinTriangles, 320u));

		for (std::size_t si = 0u; si < blob.submeshes.size(); ++si) {
			SimplifiedStaticSubmeshAsset& asset = blob.submeshes[si];
			auto& verts = unpackedVerts[si];
			const std::size_t lod0Tris = asset.indices.size() / 3u;
			const bool wantMid =
				(effMidRatio < 0.99f) &&
				(lod0Tris > effMidMinTris) &&
				!verts.empty();
			const bool wantUltraFar =
				(effUltraRatio < 0.99f) &&
				(lod0Tris > effUltraMinTris) &&
				!verts.empty();

			if (wantMid || wantUltraFar) {
				NifSubmesh tmpSub{};
				tmpSub.vertices.swap(verts);
				tmpSub.indices.swap(asset.indices);
				tmpSub.material.alphaTestEnabled =
					(asset.materialFlags & StaticMeshMaterialFlags::AlphaTest) != 0u;

				const std::size_t vCount = tmpSub.vertices.size();
				const auto validateTierIndices = [vCount](const std::vector<std::uint32_t>& cand, std::size_t refSize) -> bool {
					if (cand.size() < 3u || (cand.size() % 3u) != 0u || cand.size() * 100u >= refSize * 85u) {
						return false;
					}
					for (const std::uint32_t idx : cand) {
						if (idx >= vCount) {
							return false;
						}
					}
					return true;
				};

				if (wantMid) {
					std::vector<std::uint32_t> midIdx = MeshSimplifier::SimplifyIndicesInPlace(
						tmpSub,
						effMidRatio,
						isLandmarkMesh ? 96u : 24u,
						config_.maxSubmeshTriangles,
						/*allowUnlockedFallback=*/!isLandmarkMesh,
						/*allowSloppyFallback=*/false);
					if (validateTierIndices(midIdx, tmpSub.indices.size())) {
						asset.midIndices = std::move(midIdx);
						ranSimplifier = true;
					}
				}

				if (wantUltraFar) {
					const bool allowSloppyUltra =
						!isLandmarkMesh && !isPreAuthoredLod && !tmpSub.material.alphaTestEnabled && (lod0Tris > 512u);
					std::vector<std::uint32_t> ultraIdx = MeshSimplifier::SimplifyIndicesInPlace(
						tmpSub,
						effUltraRatio,
						isLandmarkMesh ? 64u : 12u,
						config_.maxSubmeshTriangles,
						/*allowUnlockedFallback=*/!isLandmarkMesh,
						/*allowSloppyFallback=*/allowSloppyUltra);
					const std::size_t refSize = !asset.midIndices.empty() ? asset.midIndices.size() : tmpSub.indices.size();
					if (validateTierIndices(ultraIdx, refSize)) {
						asset.ultraFarIndices = std::move(ultraIdx);
						ranSimplifier = true;
					}
				}

				verts.swap(tmpSub.vertices);
				asset.indices.swap(tmpSub.indices);
			}

			PackStaticVertices(verts, asset.vertices, asset.uvMin, asset.uvRange);
		}

		const auto serialized = blob.Serialize();
		if (!diskCache_->Put("statics", key, serialized, "s3d")) {
			if (!warnedDdcWriteFail_.exchange(true, std::memory_order_relaxed)) {
				logger::warn("[StreamLOD] Failed to persist M3 static mesh DDC blob to '{}'", PathToUtf8(config_.ddcRoot));
			}
		}
		if (ranSimplifier) {
			simplifiedOnCpu_.fetch_add(1u, std::memory_order_relaxed);
		}
	}

	if (job.generation != generation_.load(std::memory_order_acquire)) {
		return;
	}

	// 6. Pre-read DDS bytes (diffuse + normal + RMAOS + glow) off the render thread for textures not yet on GPU.
	ReadyUploadJob upload{};
	upload.generation = job.generation;
	upload.variantId = job.variantId;
	upload.modelPath = std::move(job.modelPath);
	upload.fromCache = fromCache;
	upload.usedAuthoredLod = usedAuthoredLod;
	upload.textures.resize(blob.submeshes.size());

	std::unordered_set<std::string> readInThisJob;
	const auto tryReadDds = [&](const std::string& path, std::vector<std::uint8_t>& outBytes) {
		if (path.empty()) return;
		if (!readInThisJob.insert(path).second) return;
		{
			std::scoped_lock lk(texSeenMutex_);
			if (knownTextures_.find(path) != knownTextures_.end() || !inflightTextures_.insert(path).second) {
				return;
			}
		}
		if (auto bytes = vfs_->ReadFile(path); bytes && !bytes->empty()) {
			outBytes = std::move(*bytes);
		} else {
			std::scoped_lock lk(texSeenMutex_);
			inflightTextures_.erase(path);
		}
	};

	for (std::size_t i = 0; i < blob.submeshes.size(); ++i) {
		const auto& sm = blob.submeshes[i];
		upload.textures[i].diffusePath = sm.diffusePath;
		upload.textures[i].normalPath = sm.normalPath;
		upload.textures[i].rmaosPath = sm.rmaosPath;
		upload.textures[i].glowPath = sm.glowPath;

		tryReadDds(sm.diffusePath, upload.textures[i].diffuseDds);
		tryReadDds(sm.normalPath, upload.textures[i].normalDds);
		tryReadDds(sm.rmaosPath, upload.textures[i].rmaosDds);
		tryReadDds(sm.glowPath, upload.textures[i].glowDds);
	}
	upload.blob = std::move(blob);

	{
		std::scoped_lock lk(queueMutex_);
		uploadQueue_.push_back(std::move(upload));
	}
}

// ============================================================================
// Render-Thread Texture Cache & Model Upload
// ============================================================================

winrt::com_ptr<ID3D11ShaderResourceView> GpuStaticObjectManager::AcquireOrUploadTexture(
	ID3D11Device* device,
	const std::string& normPath,
	std::span<const std::uint8_t> ddsBytes,
	std::uint32_t maxDim)
{
	if (normPath.empty()) {
		return nullptr;
	}
	if (auto it = textureCache_.find(normPath); it != textureCache_.end()) {
		return it->second;
	}

	std::vector<std::uint8_t> fallbackRead;
	std::span<const std::uint8_t> bytes = ddsBytes;
	if (bytes.empty() && vfs_) {
		if (auto loaded = vfs_->ReadFile(normPath)) {
			fallbackRead = std::move(*loaded);
			bytes = fallbackRead;
		}
	}

	auto srv = CreateClampedSrvFromDdsBytes(device, bytes, maxDim);
	textureCache_.emplace(normPath, srv);
	{
		std::scoped_lock lk(texSeenMutex_);
		knownTextures_.insert(normPath);
	}
	return srv;
}

bool GpuStaticObjectManager::UploadReadyModel(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	const ReadyUploadJob& job,
	float currentTimer)
{
	if (!device || !ctx || job.variantId >= variants_.size() || job.blob.submeshes.empty() || freeBuckets_.empty()) {
		return false;
	}

	StaticVariantRecord& variant = variants_[job.variantId];
	const std::uint32_t bucketIndex = freeBuckets_.back();
	freeBuckets_.pop_back();

	const std::uint32_t instanceCapacity = variant.desiredCapacity;
	std::uint32_t instanceOffset = 0u;
	if (!AllocateVisibleRange(device, instanceCapacity * kStaticLodTierCount, instanceOffset)) {
		freeBuckets_.push_back(bucketIndex);
		return false;
	}

	const float readyTime = std::max(0.001f, currentTimer);
	std::uint32_t uploadedSubs = 0u;
	std::uint32_t addedTris = 0u;
	bool anyMidLod = false;
	bool anyUltraFarLod = false;
	std::vector<std::uint32_t> newSlots;
	newSlots.reserve(job.blob.submeshes.size());

	for (std::size_t i = 0; i < job.blob.submeshes.size(); ++i) {
		const SimplifiedStaticSubmeshAsset& sm = job.blob.submeshes[i];
		if (sm.vertices.empty() || sm.indices.size() < 3u) {
			continue;
		}

		ResidentStaticSubmesh rs{};
		rs.vertexCount = static_cast<std::uint32_t>(sm.vertices.size());
		rs.uvMin = sm.uvMin;
		rs.uvRange = sm.uvRange;
		rs.variantId = job.variantId;
		rs.bucketIndex = bucketIndex;
		rs.instanceOffset = instanceOffset;
		rs.instanceCapacity = instanceCapacity;
		rs.readyTime = readyTime;
		rs.colorScale = sm.colorScale;
		rs.specularLevel = sm.specularLevel;
		rs.alphaTestThreshold = sm.alphaTestThreshold;
		rs.roughnessScale = sm.roughnessScale;
		rs.roughnessOffset = sm.roughnessOffset;
		rs.snowCosThreshold = sm.snowCosThreshold;
		rs.emissiveColor = sm.emissiveColor;
		rs.emissiveMultiple = sm.emissiveMultiple;
		rs.materialFlags = sm.materialFlags;
		rs.animPivot = sm.animPivot;
		rs.animAxis = sm.animAxis;
		rs.animAngularSpeed = sm.animAngularSpeed;

		if (!AllocateMegaVerts(device, ctx, sm.vertices, rs.vertSlabIdx, rs.baseVertex)) {
			continue;
		}

		// Tier 0 (Near LOD0) index slice (required)
		if (!AllocateMegaIndices(device, ctx, sm.indices, rs.idxSlabIdx[0], rs.startIndex[0])) {
			FreeMegaVerts(rs.vertSlabIdx, rs.baseVertex, rs.vertexCount);
			continue;
		}
		rs.indexCount[0] = static_cast<std::uint32_t>(sm.indices.size());
		rs.ownsIdxSlice[0] = true;

		// Tier 1 (Mid LOD1) index slice (optional; aliases Tier 0 if omitted)
		if (sm.midIndices.size() >= 3u &&
			AllocateMegaIndices(device, ctx, sm.midIndices, rs.idxSlabIdx[1], rs.startIndex[1])) {
			rs.indexCount[1] = static_cast<std::uint32_t>(sm.midIndices.size());
			rs.ownsIdxSlice[1] = true;
		} else {
			rs.idxSlabIdx[1] = rs.idxSlabIdx[0];
			rs.startIndex[1] = rs.startIndex[0];
			rs.indexCount[1] = rs.indexCount[0];
			rs.ownsIdxSlice[1] = false;
		}

		// Tier 2 (Ultra-Far LOD2) index slice (optional; aliases Tier 1 -> Tier 0 if omitted)
		if (sm.ultraFarIndices.size() >= 3u &&
			AllocateMegaIndices(device, ctx, sm.ultraFarIndices, rs.idxSlabIdx[2], rs.startIndex[2])) {
			rs.indexCount[2] = static_cast<std::uint32_t>(sm.ultraFarIndices.size());
			rs.ownsIdxSlice[2] = true;
		} else {
			rs.idxSlabIdx[2] = rs.idxSlabIdx[1];
			rs.startIndex[2] = rs.startIndex[1];
			rs.indexCount[2] = rs.indexCount[1];
			rs.ownsIdxSlice[2] = false;
		}

		if (i < job.textures.size()) {
			rs.diffuseSRV = AcquireOrUploadTexture(
				device, job.textures[i].diffusePath, job.textures[i].diffuseDds, config_.maxTextureDim);
			rs.normalSRV = AcquireOrUploadTexture(
				device, job.textures[i].normalPath, job.textures[i].normalDds, config_.maxTextureDim);
			rs.rmaosSRV = AcquireOrUploadTexture(
				device, job.textures[i].rmaosPath, job.textures[i].rmaosDds, config_.maxTextureDim);
			rs.glowSRV = AcquireOrUploadTexture(
				device, job.textures[i].glowPath, job.textures[i].glowDds, config_.maxTextureDim);
		}
		if (!rs.diffuseSRV) {
			const std::string& missingPath = (i < job.textures.size()) ? job.textures[i].diffusePath : std::string{};
			const std::string missKey = missingPath.empty() ? ("<empty>@" + job.modelPath) : missingPath;
			if (loggedMissingDiffuses_.insert(missKey).second) {
				const std::size_t missCount = loggedMissingDiffuses_.size();
				missingDiffuseTextures_.store(static_cast<std::uint32_t>(missCount), std::memory_order_relaxed);
				if (missCount <= kMaxMissingDiffuseLogs) {
					logger::warn(
						"[StreamLOD] M3 missing diffuse texture ({}/{}): '{}' (model '{}')",
						missCount,
						kMaxMissingDiffuseLogs,
						missingPath.empty() ? "<empty>" : missingPath,
						job.modelPath);
				}
			}
			rs.diffuseSRV = fallbackDiffuseSRV_;
		}
		if (!rs.normalSRV) {
			rs.normalSRV = fallbackFlatNormalSRV_;
			rs.materialFlags &= ~StaticMeshMaterialFlags::HasNormalMap;
		}
		if ((rs.materialFlags & StaticMeshMaterialFlags::HasGlowMap) != 0u && !rs.glowSRV) {
			rs.materialFlags &= ~StaticMeshMaterialFlags::HasGlowMap;
			rs.emissiveMultiple = 0.0f;
		}

		// Register 3 consecutive draw slots per submesh:
		//   slot * 3 + 0 = Near LOD0      (counter = bucketIndex * 3 + 0)
		//   slot * 3 + 1 = Mid LOD1       (counter = bucketIndex * 3 + 1)
		//   slot * 3 + 2 = Ultra-Far LOD2 (counter = bucketIndex * 3 + 2)
		std::array<SubmeshArgDesc, kStaticLodTierCount> descs{};
		std::array<StaticDrawParamsSlot, kStaticLodTierCount> drawParams{};
		for (std::uint32_t t = 0u; t < kStaticLodTierCount; ++t) {
			descs[t].bucketIndex = rs.bucketIndex * kStaticLodTierCount + t;
			descs[t].indexCount = rs.indexCount[t];
			descs[t].instanceCapacity = rs.instanceCapacity;
			descs[t].startIndexLocation = rs.startIndex[t];
			drawParams[t] = BuildStaticDrawParamsSlot(rs, t);
		}

		const std::uint32_t slot = static_cast<std::uint32_t>(residentSubmeshes_.size());
		anyMidLod = anyMidLod || rs.ownsIdxSlice[1];
		anyUltraFarLod = anyUltraFarLod || rs.ownsIdxSlice[2];
		residentSubmeshes_.push_back(std::move(rs));
		for (std::uint32_t t = 0u; t < kStaticLodTierCount; ++t) {
			submeshDescsCPU_.push_back(descs[t]);
			submeshDrawParamsCPU_.push_back(drawParams[t]);
		}
		newSlots.push_back(slot);
		addedTris += static_cast<std::uint32_t>(sm.indices.size() / 3u);
		++uploadedSubs;
	}

	if (uploadedSubs == 0u) {
		freeBuckets_.push_back(bucketIndex);
		FreeVisibleRange(instanceOffset, instanceCapacity * kStaticLodTierCount);
		return false;
	}

	// Conservatively expand variant world/in-range/cluster AABBs if actual loaded NIF framing sphere exceeds world_index bounds.
	const float exactLocalRadius = std::max(job.blob.framingSphere.radius, 1.0f);
	variant.minBoundRadius = std::max(1.0f, exactLocalRadius * variant.minInstanceScale);
	variant.maxBoundRadius = exactLocalRadius * variant.maxInstanceScale;
	variant.isLandmark = variant.isLandmark ||
		IsLandmarkStaticModel(variant.modelPath, variant.extra, variant.maxBoundRadius, variant.ruleForceInclude);
	const std::uint32_t tierAvailFlags =
		(anyMidLod ? 1u : 0u) |
		(anyUltraFarLod ? 2u : 0u) |
		(variant.isLandmark ? 4u : 0u);
	for (const std::uint32_t slot : newSlots) {
		if (slot < residentSubmeshes_.size()) {
			residentSubmeshes_[slot].boundRadius = exactLocalRadius;
			residentSubmeshes_[slot].tierAvailFlags = tierAvailFlags;
			for (std::uint32_t t = 0u; t < kStaticLodTierCount; ++t) {
				const std::size_t drawSlot = static_cast<std::size_t>(slot) * kStaticLodTierCount + t;
				if (drawSlot < submeshDrawParamsCPU_.size()) {
					submeshDrawParamsCPU_[drawSlot] = BuildStaticDrawParamsSlot(residentSubmeshes_[slot], t);
				}
			}
		}
	}
	variant.isOccluder = variant.ruleIsOccluder.has_value()
		? *variant.ruleIsOccluder
		: (variant.maxBoundRadius >= config_.occluderMinRadius);
	const float exactLocalReach = Length(job.blob.framingSphere.center) + exactLocalRadius;
	const float exactWorldReach = exactLocalReach * variant.maxInstanceScale;
	if (exactWorldReach > variant.maxWorldReach) {
		const float delta = exactWorldReach - variant.maxWorldReach;
		variant.maxWorldReach = exactWorldReach;
		if (variant.worldBoxValid) {
			variant.worldBox.min.x -= delta;
			variant.worldBox.min.y -= delta;
			variant.worldBox.min.z -= delta;
			variant.worldBox.max.x += delta;
			variant.worldBox.max.y += delta;
			variant.worldBox.max.z += delta;
		}
		if (variant.inRangeBoxValid) {
			variant.inRangeBox.min.x -= delta;
			variant.inRangeBox.min.y -= delta;
			variant.inRangeBox.min.z -= delta;
			variant.inRangeBox.max.x += delta;
			variant.inRangeBox.max.y += delta;
			variant.inRangeBox.max.z += delta;
		}
		const std::uint32_t clusterEnd = std::min<std::uint32_t>(
			variant.firstCluster + variant.clusterCount,
			static_cast<std::uint32_t>(variantClusters_.size()));
		for (std::uint32_t ci = variant.firstCluster; ci < clusterEnd; ++ci) {
			VariantCluster& vc = variantClusters_[ci];
			vc.box.min.x -= delta;
			vc.box.min.y -= delta;
			vc.box.min.z -= delta;
			vc.box.max.x += delta;
			vc.box.max.y += delta;
			vc.box.max.z += delta;
		}
	}

	const std::uint32_t packedBucketIndex =
		bucketIndex |
		(anyMidLod ? kStaticBucketHasMid : 0u) |
		(anyUltraFarLod ? kStaticBucketHasUltra : 0u) |
		(variant.isLandmark ? kStaticBucketIsLandmark : 0u);
	for (const std::uint32_t modelIdx : variant.targetModelIndices) {
		if (modelIdx < bucketsCPU_.size()) {
			GpuStaticModelBucket& b = bucketsCPU_[modelIdx];
			b.boundCenterX = job.blob.framingSphere.center.x;
			b.boundCenterY = job.blob.framingSphere.center.y;
			b.boundCenterZ = job.blob.framingSphere.center.z;
			b.boundRadius = exactLocalRadius;
			b.bucketIndex = packedBucketIndex;
			b.instanceOffset = instanceOffset;
			b.instanceCapacity = instanceCapacity;
			b.readyTime = readyTime;
		}
	}

	variant.state = VariantResidency::Resident;
	variant.bucketIndex = bucketIndex;
	variant.instanceOffset = instanceOffset;
	variant.instanceCapacity = instanceCapacity;
	variant.triangleCount = addedTris;
	variant.readyTime = readyTime;
	variant.uploadRenderFrame = renderFrame_;
	variant.hasMidLod = anyMidLod;
	variant.hasUltraFarLod = anyUltraFarLod;
	variant.submeshSlots = std::move(newSlots);
	residentVariantIds_.push_back(job.variantId);
	const std::uint32_t zeroBase = bucketIndex * kStaticLodTierCount;
	if (zeroBase + (kStaticLodTierCount - 1u) < bucketZeroStreak_.size()) {
		for (std::uint32_t t = 0u; t < kStaticLodTierCount; ++t) {
			bucketZeroStreak_[zeroBase + t] = 0u;
		}
	}

	bucketsDirty_ = true;
	submeshDescsDirty_ = true;
	submeshDrawParamsDirty_ = true;
	activeSubmeshesDirty_ = true;
	residentModels_.fetch_add(1u, std::memory_order_relaxed);
	totalTriangles_.fetch_add(addedTris, std::memory_order_relaxed);
	if (job.fromCache) {
		cacheHits_.fetch_add(1u, std::memory_order_relaxed);
	}
	if (job.usedAuthoredLod) {
		authoredLodHits_.fetch_add(1u, std::memory_order_relaxed);
	}
	return true;
}

bool GpuStaticObjectManager::Tick(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	const Vec3& cameraPos,
	float maxRenderDistance,
	float currentTimer,
	std::uint32_t maxUploadsThisFrame)
{
	if (!IsReady() || !device || !ctx) {
		return false;
	}

	++tickFrame_;
	lastCameraPos_ = cameraPos;
	const float effMaxDist = (maxRenderDistance > 1.0f) ? maxRenderDistance : 200000.0f;
	lastMaxRenderDistance_ = effMaxDist;

	const std::uint64_t curGen = generation_.load(std::memory_order_acquire);

	// 1. Drain failed/skipped worker reports so variant states never stall in Queued.
	{
		std::vector<FailedPrepareJob> failedBatch;
		{
			std::scoped_lock lk(queueMutex_);
			if (!failedQueue_.empty()) {
				failedBatch.swap(failedQueue_);
			}
		}
		for (const auto& f : failedBatch) {
			if (f.generation == curGen && f.variantId < variants_.size()) {
				if (variants_[f.variantId].state == VariantResidency::Queued) {
					variants_[f.variantId].state = VariantResidency::Failed;
				}
			}
		}
	}

	// 2. Spatial proximity scan when camera enters a new cell, on first tick, every 30 frames, or on distance change.
	const std::int32_t camCellX = static_cast<std::int32_t>(std::floor(cameraPos.x * (1.0f / 4096.0f)));
	const std::int32_t camCellY = static_cast<std::int32_t>(std::floor(cameraPos.y * (1.0f / 4096.0f)));
	const bool needSpatialScan =
		!hasScannedCamera_ ||
		camCellX != lastCamCellX_ ||
		camCellY != lastCamCellY_ ||
		(tickFrame_ - lastSpatialScanFrame_) >= kSpatialScanIntervalFrames ||
		std::abs(effMaxDist - lastScanMaxRenderDist_) > 2048.0f;

	if (needSpatialScan) {
		UpdateSpatialResidency(cameraPos, effMaxDist);
	} else if (hasMoreInRangeToLoad_) {
		std::size_t qSize = 0u;
		{
			std::scoped_lock lk(queueMutex_);
			qSize = prepareQueue_.size();
		}
		if (qSize < kPrepareRefillThreshold) {
			EnqueueInRangeVariants();
		}
	}

	// 3. Drain budgeted ready static uploads on the render thread with clean LRU eviction when pool is full.
	const std::uint32_t budget = (maxUploadsThisFrame > 0u) ? maxUploadsThisFrame : config_.maxUploadsPerFrame;
	const std::uint32_t maxPops = budget * 8u;
	std::uint32_t uploadedThisFrame = 0u;
	bool anyUploaded = false;

	const auto releaseInflightTextures = [this](const ReadyUploadJob& job) {
		std::scoped_lock lk(texSeenMutex_);
		for (const auto& t : job.textures) {
			if (!t.diffuseDds.empty()) inflightTextures_.erase(t.diffusePath);
			if (!t.normalDds.empty()) inflightTextures_.erase(t.normalPath);
			if (!t.rmaosDds.empty()) inflightTextures_.erase(t.rmaosPath);
			if (!t.glowDds.empty()) inflightTextures_.erase(t.glowPath);
		}
	};

	bool poppedAnyUpload = false;
	for (std::uint32_t p = 0u; p < maxPops && uploadedThisFrame < budget; ++p) {
		ReadyUploadJob job{};
		{
			std::scoped_lock lk(queueMutex_);
			if (uploadQueue_.empty()) {
				break;
			}
			job = std::move(uploadQueue_.front());
			uploadQueue_.pop_front();
			poppedAnyUpload = true;
		}
		if (job.generation != curGen || job.variantId >= variants_.size()) {
			releaseInflightTextures(job);
			continue;
		}

		StaticVariantRecord& variant = variants_[job.variantId];
		if (variant.state != VariantResidency::Queued) {
			releaseInflightTextures(job);
			continue;
		}
		// Drop stale jobs from a region we teleported away from (DDC blob is already cached on disk).
		if (hasScannedCamera_ && variant.lastNearFrame != lastSpatialScanFrame_) {
			variant.state = VariantResidency::NotLoaded;
			releaseInflightTextures(job);
			continue;
		}

		if (residentVariantIds_.size() >= effectiveMaxModels_ || freeBuckets_.empty()) {
			if (!EvictOneVariantFor(variant)) {
				variant.state = VariantResidency::NotLoaded;
				releaseInflightTextures(job);
				continue;
			}
		}

		if (UploadReadyModel(device, ctx, job, currentTimer)) {
			anyUploaded = true;
			++uploadedThisFrame;
		} else {
			variant.state = VariantResidency::Failed;
			skippedOrFailed_.fetch_add(1u, std::memory_order_relaxed);
		}
		releaseInflightTextures(job);
	}
	if (poppedAnyUpload) {
		queueCv_.notify_all();
	}

	if (!submeshDescsCPU_.empty()) {
		(void)EnsureSubmeshArgsBuffers(device, static_cast<std::uint32_t>(submeshDescsCPU_.size()));
	}
	if (!submeshDrawParamsCPU_.empty()) {
		(void)EnsureSubmeshDrawParamsBuffer(device, static_cast<std::uint32_t>(submeshDrawParamsCPU_.size()));
	}
	if (bucketsDirty_) {
		UploadBucketsBuffer(ctx);
	}
	if (submeshDescsDirty_) {
		UploadSubmeshDescsBuffer(ctx);
	}
	if (submeshDrawParamsDirty_) {
		UploadSubmeshDrawParamsBuffer(ctx);
	}
	if (activeSubmeshesDirty_) {
		RebuildActiveSubmeshList();
	}

	if (!enableParentLinks_.empty()) {
		UpdateEnableParentBitset(ctx, enableParentNeedsInitialSync_);
		enableParentNeedsInitialSync_ = false;
	}

	return anyUploaded;
}

bool GpuStaticObjectManager::Tick(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	float currentTimer,
	std::uint32_t maxUploadsThisFrame)
{
	return Tick(device, ctx, lastCameraPos_, lastMaxRenderDistance_, currentTimer, maxUploadsThisFrame);
}

void GpuStaticObjectManager::UpdateEnableParentBitset(ID3D11DeviceContext* ctx, bool forceAll)
{
	if (!ctx || !visibilityBitsBuf_ || enableParentLinks_.empty() || visibilityBitsCPU_.empty()) {
		return;
	}

	const std::size_t totalLinks = enableParentLinks_.size();
	const std::size_t countToPoll = forceAll ? totalLinks : std::min(totalLinks, kEnableParentChunkSize);
	std::size_t cursor = forceAll ? 0u : enableParentPollCursor_;

	bool changed = forceAll;
	for (std::size_t i = 0u; i < countToPoll; ++i) {
		const StaticEnableParentLink& link = enableParentLinks_[cursor];
		cursor = (cursor + 1u) % totalLinks;

		bool visible = !link.initiallyDisabled;
		if (auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(link.refFormId)) {
			visible = !ref->IsDisabled() && !ref->IsDeleted();
		} else if (link.enableParentFormId != kInvalidFormId) {
			if (auto* parentRef = RE::TESForm::LookupByID<RE::TESObjectREFR>(link.enableParentFormId)) {
				const bool parentEnabled = !parentRef->IsDisabled() && !parentRef->IsDeleted();
				visible = link.opposite ? !parentEnabled : parentEnabled;
			}
		}

		const std::uint32_t wordIdx = link.instanceIndex >> 5u;
		if (wordIdx >= visibilityBitsCPU_.size()) {
			continue;
		}
		const std::uint32_t bitMask = 1u << (link.instanceIndex & 31u);
		const bool wasVisible = (visibilityBitsCPU_[wordIdx] & bitMask) != 0u;
		if (visible != wasVisible) {
			if (visible) {
				visibilityBitsCPU_[wordIdx] |= bitMask;
			} else {
				visibilityBitsCPU_[wordIdx] &= ~bitMask;
			}
			changed = true;
		}
	}

	enableParentPollCursor_ = cursor;

	if (changed) {
		++enableParentRevision_;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(ctx->Map(visibilityBitsBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
			std::memcpy(mapped.pData, visibilityBitsCPU_.data(), visibilityBitsCPU_.size() * sizeof(std::uint32_t));
			ctx->Unmap(visibilityBitsBuf_->resource.get(), 0u);
		}
	}
}

// ============================================================================
// GPU Culling, Indirect Args Finalization, Zero-Stall Readback, and Rendering
// ============================================================================

bool GpuStaticObjectManager::FinalizeIndirectArgs(ID3D11DeviceContext* ctx)
{
	const std::uint32_t subCount = static_cast<std::uint32_t>(submeshDescsCPU_.size());
	if (!ctx || subCount == 0u || !submeshDescsBuf_ || !modelCountsBuf_ || !indirectArgsBuf_ || !finalizeParamsCB_) {
		return false;
	}

	ID3D11ComputeShader* cs = GetFinalizeCS();
	if (!cs) {
		return false;
	}

	FinalizeParamsCB cb{};
	cb.submeshCount = subCount;
	finalizeParamsCB_->Update(cb);

	ID3D11Buffer* cbs[1]{ finalizeParamsCB_->CB() };
	ID3D11ShaderResourceView* srvs[2]{ submeshDescsBuf_->srv.get(), modelCountsBuf_->srv.get() };
	ID3D11UnorderedAccessView* uavs[1]{ indirectArgsBuf_->uav.get() };

	ctx->CSSetShader(cs, nullptr, 0);
	ctx->CSSetConstantBuffers(0, 1, cbs);
	ctx->CSSetShaderResources(0, 2, srvs);
	ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);

	const std::uint32_t groups = (subCount + kFinalizeGroupSize - 1u) / kFinalizeGroupSize;
	ctx->Dispatch(groups, 1u, 1u);

	ID3D11UnorderedAccessView* nullUAVs[1]{ nullptr };
	ID3D11ShaderResourceView* nullSRVs[2]{ nullptr, nullptr };
	ctx->CSSetUnorderedAccessViews(0, 1, nullUAVs, nullptr);
	ctx->CSSetShaderResources(0, 2, nullSRVs);
	ctx->CSSetShader(nullptr, nullptr, 0);
	return true;
}

void GpuStaticObjectManager::UpdateVisibilityReadback(
	ID3D11DeviceContext* ctx,
	const StaticCullDispatchInput& input,
	const Vec3& camPos,
	std::uint64_t cullConfigHash)
{
	if (!ctx || !totalVisibleBuf_) {
		return;
	}

	// Read slot written 2 frames ago using DO_NOT_WAIT (zero GPU pipeline stall).
	const std::uint32_t readSlot = (readbackRingIdx_ + 1u) % kReadbackRingSize;
	if (readbackWritten_[readSlot] && readbackStaging_[readSlot]) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT hr = ctx->Map(
			readbackStaging_[readSlot].get(),
			0u,
			D3D11_MAP_READ,
			D3D11_MAP_FLAG_DO_NOT_WAIT,
			&mapped);
		if (SUCCEEDED(hr) && mapped.pData) {
			std::uint32_t visibleCount = 0u;
			std::memcpy(&visibleCount, mapped.pData, sizeof(visibleCount));
			ctx->Unmap(readbackStaging_[readSlot].get(), 0u);
			lastVisibleInstances_.store(visibleCount, std::memory_order_relaxed);
			visibleReadbackValid_.store(true, std::memory_order_relaxed);
			readbackWritten_[readSlot] = false;
		}
	}

	// Read per-bucket 3-tier Near/Mid/Ultra-Far counts (~12 KB at 1024 models) using DO_NOT_WAIT.
	const std::uint32_t counterCount = bucketCapacity_ * kStaticLodTierCount;
	auto& readMeta = bucketReadbackMeta_[readSlot];
	if (readMeta.written && bucketReadbackStaging_[readSlot] && counterCount > 0u &&
		readMeta.counterCount == counterCount && bucketZeroStreak_.size() == counterCount) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT hr = ctx->Map(
			bucketReadbackStaging_[readSlot].get(),
			0u,
			D3D11_MAP_READ,
			D3D11_MAP_FLAG_DO_NOT_WAIT,
			&mapped);
		if (SUCCEEDED(hr) && mapped.pData) {
			const auto* counts = static_cast<const std::uint32_t*>(mapped.pData);
			if (readMeta.cullConfigHash != cullConfigHash ||
				!ActiveCellsEqual(readMeta.activeCells, input.activeCells)) {
				std::fill(bucketZeroStreak_.begin(), bucketZeroStreak_.end(), 0u);
				bucketZeroCacheValid_ = false;
			} else {
				const bool streakReset =
					!bucketZeroCacheValid_ ||
					lastReadbackConfigHash_ != readMeta.cullConfigHash ||
					!ActiveCellsEqual(lastReadbackActiveCells_, readMeta.activeCells);
				if (streakReset) {
					for (std::uint32_t i = 0u; i < counterCount; ++i) {
						bucketZeroStreak_[i] = (counts[i] == 0u) ? 1u : 0u;
					}
				} else {
					for (std::uint32_t i = 0u; i < counterCount; ++i) {
						if (counts[i] > 0u) {
							bucketZeroStreak_[i] = 0u;
						} else if (bucketZeroStreak_[i] < 255u) {
							++bucketZeroStreak_[i];
						}
					}
				}
				lastReadbackConfigHash_ = readMeta.cullConfigHash;
				lastReadbackCamPos_ = readMeta.camPos;
				lastReadbackFrustum_ = readMeta.frustum;
				lastReadbackActiveCells_ = readMeta.activeCells;
				bucketZeroCacheValid_ = true;
			}
			ctx->Unmap(bucketReadbackStaging_[readSlot].get(), 0u);
			readMeta.written = false;
		}
	}

	// Copy current frame's 4-byte total visible counter & per-bucket Near/Far counts into the active staging slot.
	const std::uint32_t writeSlot = readbackRingIdx_;
	if (readbackStaging_[writeSlot]) {
		ctx->CopyResource(readbackStaging_[writeSlot].get(), totalVisibleBuf_->resource.get());
		readbackWritten_[writeSlot] = true;
	}
	if (modelCountsBuf_ && bucketReadbackStaging_[writeSlot] && counterCount > 0u) {
		ctx->CopyResource(bucketReadbackStaging_[writeSlot].get(), modelCountsBuf_->resource.get());
		auto& writeMeta = bucketReadbackMeta_[writeSlot];
		writeMeta.written = true;
		writeMeta.counterCount = counterCount;
		writeMeta.cullConfigHash = cullConfigHash;
		writeMeta.camPos = camPos;
		writeMeta.frustum = input.frustum;
		writeMeta.activeCells = input.activeCells;
	}
	readbackRingIdx_ = (readbackRingIdx_ + 1u) % kReadbackRingSize;
}

bool GpuStaticObjectManager::DispatchCullAndFinalize(
	ID3D11DeviceContext* ctx,
	const StaticCullDispatchInput& input)
{
	if (!ctx || !IsReady() || residentSubmeshes_.empty() || !staticCullParamsCB_ || !totalVisibleBuf_) {
		return false;
	}

	ID3D11ComputeShader* cs = GetCullCS(input.reverseZ);
	if (!cs) {
		return false;
	}

	ID3D11Buffer* perFrameBuf = input.perFrameCBOverride
		? input.perFrameCBOverride
		: (globals::game::perFrame.get() ? *globals::game::perFrame.get() : nullptr);
	if (!perFrameBuf) {
		return false;
	}

	const UINT clearZero[4]{ 0u, 0u, 0u, 0u };
	ctx->ClearUnorderedAccessViewUint(modelCountsBuf_->uav.get(), clearZero);
	ctx->ClearUnorderedAccessViewUint(totalVisibleBuf_->uav.get(), clearZero);

	GpuStaticCullParamsCB cb{};
	for (std::size_t i = 0u; i < 6u; ++i) {
		cb.frustumPlanes[i][0] = input.frustum.planes[i].x;
		cb.frustumPlanes[i][1] = input.frustum.planes[i].y;
		cb.frustumPlanes[i][2] = input.frustum.planes[i].z;
		cb.frustumPlanes[i][3] = input.frustum.planes[i].w;
	}

	const float maxDist = std::max(1.0f, input.maxRenderDistance);
	const float minDist = std::max(0.0f, input.minRenderDistance);
	cb.maxDistSq = maxDist * maxDist;
	cb.minDistSq = minDist * minDist;
	cb.projScale = std::max(1.0f, input.projScale);
	cb.minPixelSize = std::max(0.0f, input.minPixelSize);

	cb.hiZEnabled = input.hiZ.valid ? 1.0f : 0.0f;
	cb.hiZWidth = input.hiZ.width;
	cb.hiZHeight = input.hiZ.height;
	cb.hiZTexelPixels = std::max(1.0f, input.hiZ.texelPixels);
	cb.hiZMipCount = std::max(1.0f, input.hiZ.mipCount);
	cb.occlusionBias = std::max(0.0f, input.occlusionBias);
	cb.hiZUVScaleX = input.hiZ.uvScaleX;
	cb.hiZUVScaleY = input.hiZ.uvScaleY;

	cb.activeGridOriginX = input.activeCells.originCellX;
	cb.activeGridOriginY = input.activeCells.originCellY;
	cb.activeGridLength = input.activeCells.gridLength;
	cb.activeGridEnabled = (input.enableActiveCellCull && input.activeCells.valid) ? 1u : 0u;
	cb.activeMaskLo = input.activeCells.MaskLo();
	cb.activeMaskHi = input.activeCells.MaskHi();

	ID3D11ShaderResourceView* visSRV = input.enableVisibilitySRVOverride
		? input.enableVisibilitySRVOverride
		: (visibilityBitsBuf_ ? visibilityBitsBuf_->srv.get() : nullptr);

	const auto computeTierBands = [forceFar = input.forceFarLod](
		float rawMid, float rawFar,
		float& outMid, float& outFar, float& outMidHalf, float& outFarHalf) {
		outMid = std::max(0.0f, rawMid);
		const float clampedFar = std::max(0.0f, rawFar);
		outFar = (clampedFar > 1.0f && outMid > 1.0f) ? std::max(clampedFar, outMid) : clampedFar;
		outMidHalf = (!forceFar && outMid > 1.0f) ? std::clamp(outMid * 0.08f, 800.0f, 3200.0f) : 0.0f;
		outFarHalf = (!forceFar && outFar > 1.0f) ? std::clamp(outFar * 0.08f, 1200.0f, 5000.0f) : 0.0f;
		if (outMid > 1.0f && outFar > outMid) {
			const float maxNonOverlap = std::max(0.0f, (outFar - outMid) * 0.40f);
			outMidHalf = std::min(outMidHalf, maxNonOverlap);
			outFarHalf = std::min(outFarHalf, maxNonOverlap);
		}
	};

	float farDist = 0.0f, ultraFarDist = 0.0f, midHalfBand = 0.0f, farHalfBand = 0.0f;
	computeTierBands(input.farLodDistance, input.ultraFarLodDistance, farDist, ultraFarDist, midHalfBand, farHalfBand);

	const float lmMaxDist = (input.landmarkMaxRenderDistance >= 0.0f)
		? std::max(1.0f, input.landmarkMaxRenderDistance)
		: maxDist;
	const float lmMinPixelSize = (input.landmarkMinPixelSize >= 0.0f)
		? std::max(0.0f, input.landmarkMinPixelSize)
		: cb.minPixelSize;
	const float lmRawFarDist = (input.landmarkFarLodDistance >= 0.0f)
		? input.landmarkFarLodDistance
		: input.farLodDistance;
	const float lmRawUltraDist = (input.landmarkUltraFarLodDistance >= 0.0f)
		? input.landmarkUltraFarLodDistance
		: input.ultraFarLodDistance;
	float lmFarDist = 0.0f, lmUltraDist = 0.0f, lmMidHalfBand = 0.0f, lmFarHalfBand = 0.0f;
	computeTierBands(lmRawFarDist, lmRawUltraDist, lmFarDist, lmUltraDist, lmMidHalfBand, lmFarHalfBand);

	cb.instanceCount = instanceCount_;
	cb.flags = (input.enableFrustumCull ? kStaticCullFlagFrustum : 0u) |
	           (input.reverseZ ? kStaticCullFlagReverseZ : 0u) |
	           (visSRV ? kStaticCullFlagCheckVisibilityBits : 0u) |
	           (input.forceFarLod ? kStaticCullFlagForceFarLod : 0u);
	cb.bucketCount = bucketCapacity_;
	cb.modelCount = modelCount_;
	cb.farLodDistSq = (farDist > 1.0f) ? (farDist * farDist) : 0.0f;
	cb.ultraFarLodDistSq = (ultraFarDist > 1.0f) ? (ultraFarDist * ultraFarDist) : 0.0f;
	cb.tierCrossFadeHalf[0] = midHalfBand;
	cb.tierCrossFadeHalf[1] = farHalfBand;
	cb.tierCrossFadeHalf[2] = farDist;
	cb.tierCrossFadeHalf[3] = ultraFarDist;
	cb.landmarkCullParams[0] = lmMaxDist * lmMaxDist;
	cb.landmarkCullParams[1] = lmMinPixelSize;
	cb.landmarkCullParams[2] = 0.0f;
	cb.landmarkCullParams[3] = 0.0f;
	cb.landmarkTierCrossFadeHalf[0] = lmMidHalfBand;
	cb.landmarkTierCrossFadeHalf[1] = lmFarHalfBand;
	cb.landmarkTierCrossFadeHalf[2] = lmFarDist;
	cb.landmarkTierCrossFadeHalf[3] = lmUltraDist;

	staticCullParamsCB_->Update(cb);

	ID3D11Buffer* cbs[1]{ staticCullParamsCB_->CB() };
	ID3D11Buffer* perFrameCB[1]{ perFrameBuf };
	ID3D11ShaderResourceView* srvs[4]{
		instancesBuf_->srv.get(),
		input.hiZ.valid ? input.hiZ.srv : nullptr,
		bucketsBuf_->srv.get(),
		visSRV
	};
	ID3D11UnorderedAccessView* uavs[3]{
		visibleIndicesBuf_->uav.get(),
		modelCountsBuf_->uav.get(),
		totalVisibleBuf_->uav.get()
	};

	ctx->CSSetShader(cs, nullptr, 0);
	ctx->CSSetConstantBuffers(0, 1, cbs);
	ctx->CSSetConstantBuffers(12, 1, perFrameCB);
	ctx->CSSetShaderResources(0, 4, srvs);
	ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);

	const std::uint32_t groups = (instanceCount_ + kCullGroupSize - 1u) / kCullGroupSize;
	ctx->Dispatch(groups, 1u, 1u);

	ID3D11UnorderedAccessView* nullUAVs[3]{ nullptr, nullptr, nullptr };
	ID3D11ShaderResourceView* nullSRVs[4]{ nullptr, nullptr, nullptr, nullptr };
	ctx->CSSetUnorderedAccessViews(0, 3, nullUAVs, nullptr);
	ctx->CSSetShaderResources(0, 4, nullSRVs);
	ctx->CSSetShader(nullptr, nullptr, 0);

	if (input.updateReadback) {
		++renderFrame_;
		const bool hasInputCamPos =
			(input.cameraPos.x != 0.0f || input.cameraPos.y != 0.0f || input.cameraPos.z != 0.0f);
		const Vec3 camPos = hasInputCamPos ? input.cameraPos : lastCameraPos_;
		const std::uint64_t cullConfigHash = HashStaticCullConfig(input, enableParentRevision_);
		lastPrimaryCullConfigHash_ = cullConfigHash;
		UpdateVisibilityReadback(ctx, input, camPos, cullConfigHash);
	}

	return FinalizeIndirectArgs(ctx);
}

bool GpuStaticObjectManager::Render(ID3D11DeviceContext* ctx, const StaticRenderInput& input)
{
	if (!ctx || !IsReady() || residentSubmeshes_.empty() || !indirectArgsBuf_ ||
		!staticDrawParamsCB_ || !staticFrameParamsCB_ || !input.renderParamsCB || !input.cellFadeCB ||
		!globals::state || !globals::state->sharedDataCB ||
		!globals::state->permutationCB || !globals::state->featureDataCB) {
		return false;
	}

	if (activeSubmeshesDirty_) {
		RebuildActiveSubmeshList();
	}
	if (submeshDrawParamsDirty_) {
		UploadSubmeshDrawParamsBuffer(ctx);
	}

	const bool isDepthPrepass = (input.passKind == StaticPassKind::DepthPrepass);
	const bool isDeferredColor = (input.passKind == StaticPassKind::DeferredColor);
	const bool occluderOnlyDepth = isDepthPrepass && input.depthOccluderOnly;
	const float occluderMinRad = std::clamp(input.occluderMinRadius, 64.0f, 4096.0f);
	const float fadeDur = std::max(0.05f, input.fadeInSeconds);

	struct TierDistSet
	{
		float farLodDist = 0.0f;
		float ultraFarLodDist = 0.0f;
		float midHalfBand = 0.0f;
		float farHalfBand = 0.0f;
		float farLodDistSq = 0.0f;
		float ultraFarLodDistSq = 0.0f;
		float midMaxDistSq = 1e30f;
		float nearMaxDistSq = 1e30f;
	};
	const auto buildTierSet = [forceFar = input.forceFarLod](float rawMid, float rawFar) -> TierDistSet {
		TierDistSet s{};
		s.farLodDist = std::max(0.0f, rawMid);
		const float clampedFar = std::max(0.0f, rawFar);
		s.ultraFarLodDist = (clampedFar > 1.0f && s.farLodDist > 1.0f)
			? std::max(clampedFar, s.farLodDist)
			: clampedFar;
		s.midHalfBand = (!forceFar && s.farLodDist > 1.0f) ? std::clamp(s.farLodDist * 0.08f, 800.0f, 3200.0f) : 0.0f;
		s.farHalfBand = (!forceFar && s.ultraFarLodDist > 1.0f) ? std::clamp(s.ultraFarLodDist * 0.08f, 1200.0f, 5000.0f) : 0.0f;
		if (s.farLodDist > 1.0f && s.ultraFarLodDist > s.farLodDist) {
			const float maxNonOverlap = std::max(0.0f, (s.ultraFarLodDist - s.farLodDist) * 0.40f);
			s.midHalfBand = std::min(s.midHalfBand, maxNonOverlap);
			s.farHalfBand = std::min(s.farHalfBand, maxNonOverlap);
		}
		const float farLodMin = std::max(0.0f, s.farLodDist - s.midHalfBand);
		const float farLodMax = s.farLodDist + s.midHalfBand;
		const float ultraFarMin = std::max(0.0f, s.ultraFarLodDist - s.farHalfBand);
		const float ultraFarMax = s.ultraFarLodDist + s.farHalfBand;
		s.farLodDistSq = (s.farLodDist > 1.0f) ? (farLodMin * farLodMin) : 0.0f;
		s.ultraFarLodDistSq = (s.ultraFarLodDist > 1.0f) ? (ultraFarMin * ultraFarMin) : 0.0f;
		s.midMaxDistSq = (s.ultraFarLodDist > 1.0f) ? (ultraFarMax * ultraFarMax) : 1e30f;
		s.nearMaxDistSq = (s.farLodDist > 1.0f)
			? (farLodMax * farLodMax)
			: ((s.ultraFarLodDist > 1.0f) ? (ultraFarMax * ultraFarMax) : 1e30f);
		return s;
	};

	const TierDistSet regTiers = buildTierSet(input.farLodDistance, input.ultraFarLodDistance);
	const TierDistSet lmTiers = buildTierSet(
		(input.landmarkFarLodDistance >= 0.0f) ? input.landmarkFarLodDistance : input.farLodDistance,
		(input.landmarkUltraFarLodDistance >= 0.0f) ? input.landmarkUltraFarLodDistance : input.ultraFarLodDistance);

	const bool callerProvidedCamPos =
		(input.cameraPos.x != 0.0f || input.cameraPos.y != 0.0f || input.cameraPos.z != 0.0f);
	const Vec3 camPos = callerProvidedCamPos ? input.cameraPos : lastCameraPos_;
	const bool hasValidCamPos = callerProvidedCamPos || hasScannedCamera_;

	const bool doActiveCellCull =
		input.enableActiveCellCull &&
		input.activeCells.valid &&
		input.activeCells.gridLength > 0u &&
		!input.anyActiveCellFading &&
		hasScannedCamera_;
	const std::int32_t activeGridMinX = input.activeCells.originCellX;
	const std::int32_t activeGridMinY = input.activeCells.originCellY;
	const std::int32_t activeGridMaxX = activeGridMinX + static_cast<std::int32_t>(input.activeCells.gridLength) - 1;
	const std::int32_t activeGridMaxY = activeGridMinY + static_cast<std::int32_t>(input.activeCells.gridLength) - 1;

	const float maxRenderDist = std::max(0.0f, input.maxRenderDistance);
	const float maxRenderDistSq = (maxRenderDist > 1.0f) ? (maxRenderDist * maxRenderDist) : 0.0f;
	const float lmMaxRenderDist = (input.landmarkMaxRenderDistance >= 0.0f)
		? std::max(0.0f, input.landmarkMaxRenderDistance)
		: maxRenderDist;
	const float lmMaxRenderDistSq = (lmMaxRenderDist > 1.0f) ? (lmMaxRenderDist * lmMaxRenderDist) : 0.0f;
	const float regMinPx = std::max(0.0f, input.minPixelSize);
	const float lmMinPx = (input.landmarkMinPixelSize >= 0.0f)
		? std::max(0.0f, input.landmarkMinPixelSize)
		: regMinPx;
	const bool hasProjScale = (input.projScale > 1.0f && hasValidCamPos);

	// Zero-stall, zero-pop-in async Hi-Z/sub-pixel empty-draw skipping (primary views only):
	// Only active when camera pose (pos <= 48u & rotation <= 1.8 deg), active cell grid, and
	// cull config match the completed 2-frame-old readback snapshot; fast turns fall back
	// immediately to zero-lag exact per-cluster frustum + active-cell + 3-tier + minPixelSize culling.
	const bool allowAsyncZeroSkip =
		(input.passKind != StaticPassKind::Reflections) &&
		!input.anyActiveCellFading &&
		hasValidCamPos &&
		bucketZeroCacheValid_ &&
		(lastReadbackConfigHash_ != 0u) &&
		(lastReadbackConfigHash_ == lastPrimaryCullConfigHash_) &&
		(bucketZeroStreak_.size() >= static_cast<std::size_t>(bucketCapacity_) * kStaticLodTierCount) &&
		ActiveCellsEqual(input.activeCells, lastReadbackActiveCells_) &&
		AreCameraPosesCoherent(
			camPos,
			input.frustum,
			lastReadbackCamPos_,
			lastReadbackFrustum_,
			kCoherentCameraPosDeltaSq,
			kCoherentCameraPlaneMinDot);

	// 1. CPU per-variant & per-cluster Frustum + Active-Cell + Distance + MinPixelSize + 3-Tier culling,
	//    optional occluder-only DepthPrepass filtering, camera-coherent async zero-instance bucket
	//    skipping, and 4-bucket state sorting.
	//    Bucket bits: bit 1 = alphaTest (or fading in DepthPrepass), bit 0 = doubleSided.
	for (auto& bucket : drawBuckets_) {
		bucket.clear();
	}

	std::uint32_t emptyDrawsSkipped = 0u;

	for (const std::uint32_t varId : residentVariantIds_) {
		if (varId >= variants_.size()) {
			continue;
		}
		const StaticVariantRecord& v = variants_[varId];
		if (v.state != VariantResidency::Resident || v.submeshSlots.empty()) {
			continue;
		}
		const bool inCurrentScan = !hasScannedCamera_ || (v.lastNearFrame == lastSpatialScanFrame_);
		if (!inCurrentScan) {
			continue;
		}

		// Occluder-only DepthPrepass renders only large settled solid geometry (mountains, castles,
		// forts, walls, cliffs) with NullPS — skipping tiny clutter, alpha-test foliage, and fading meshes.
		if (occluderOnlyDepth && v.maxBoundRadius < occluderMinRad) {
			continue;
		}
		const bool variantSettled = !input.anyActiveCellFading &&
			((input.currentTimer <= 0.0f) || ((input.currentTimer - v.readyTime) >= fadeDur));
		if (occluderOnlyDepth && !variantSettled) {
			continue;
		}

		// Variant-wide active 5x5 cell early-out.
		if (doActiveCellCull &&
			v.inRangeMinCellX <= v.inRangeMaxCellX &&
			v.inRangeMinCellX >= activeGridMinX && v.inRangeMaxCellX <= activeGridMaxX &&
			v.inRangeMinCellY >= activeGridMinY && v.inRangeMaxCellY <= activeGridMaxY) {
			bool allAttached = true;
			for (std::int32_t cy = v.inRangeMinCellY; cy <= v.inRangeMaxCellY && allAttached; ++cy) {
				for (std::int32_t cx = v.inRangeMinCellX; cx <= v.inRangeMaxCellX; ++cx) {
					if (!input.activeCells.IsCellAttached(cx, cy)) {
						allAttached = false;
						break;
					}
				}
			}
			if (allAttached) {
				continue;
			}
		}

		const bool useInRangeBox = hasScannedCamera_ && v.inRangeBoxValid;
		const Aabb& box = useInRangeBox ? v.inRangeBox : v.worldBox;
		const bool boxValid = useInRangeBox || v.worldBoxValid;

		// Quick variant-wide 6-plane Frustum-AABB early-out.
		if (input.enableFrustumCull && boxValid && !input.frustum.IntersectsAabb(box)) {
			continue;
		}

		const TierDistSet& tiers = v.isLandmark ? lmTiers : regTiers;
		const float vMaxDist = v.isLandmark ? lmMaxRenderDist : maxRenderDist;
		const float vMaxDistSq = v.isLandmark ? lmMaxRenderDistSq : maxRenderDistSq;
		const float vMinPx = v.isLandmark ? lmMinPx : regMinPx;
		const bool vDoPixelCull = hasProjScale && (vMinPx > 0.01f);

		// Exact conservative distance cap combining MaxRenderDistance & MinPixelSize (5% safety margin).
		float effectiveMaxDistSq = vMaxDistSq;
		if (vDoPixelCull) {
			const float rawPxDist =
				(std::max(v.maxBoundRadius, 1.0f) * input.projScale / vMinPx) * 1.05f;
			const float clampedPxDist = std::min(rawPxDist, 1.0e7f);
			const float pxDistSq = clampedPxDist * clampedPxDist;
			effectiveMaxDistSq = (effectiveMaxDistSq > 0.0f)
				? std::min(effectiveMaxDistSq, pxDistSq)
				: pxDistSq;
		}

		// Compute conservative distance threshold at which ANY instance of this variant enters
		// `ComputeStaticDistanceAndTierFade` dither fade (either pixel-size ramp [minPx .. 1.65*minPx]
		// or the final 8% horizon dissolve). In DepthPrepass, variants entering dither fade MUST NOT
		// use NullPS solid depth, or deferred color dither-discards leave bright unshaded white blocks!
		float ditherFadeStartDistSq = 1e30f;
		if (isDepthPrepass) {
			if (vDoPixelCull) {
				const float pxFadeWidth = std::max(vMinPx * 0.65f, 1.0f);
				const float pxFadeTop = (vMinPx + pxFadeWidth) * 1.05f;
				const float minRad = std::max(std::min(v.minBoundRadius, v.maxBoundRadius), 1.0f);
				const float pxStart = std::min((minRad * input.projScale) / pxFadeTop, 1.0e7f);
				ditherFadeStartDistSq = std::min(ditherFadeStartDistSq, pxStart * pxStart);
			}
			if (vMaxDist > 1.0f) {
				const float horizonBand = std::max(vMaxDist * 0.08f, 1024.0f) + 256.0f;
				const float horizonStart = std::max(0.0f, vMaxDist - horizonBand);
				ditherFadeStartDistSq = std::min(ditherFadeStartDistSq, horizonStart * horizonStart);
			}
		}
		bool variantDistFading = isDepthPrepass && !hasValidCamPos && (ditherFadeStartDistSq < 1e29f);

		std::array<bool, kStaticLodTierCount> wantTier{ false, false, false };

		if (v.clusterCount > 0u &&
			(static_cast<std::size_t>(v.firstCluster) + v.clusterCount) <= variantClusters_.size()) {
			const std::uint32_t clusterEnd = v.firstCluster + v.clusterCount;
			for (std::uint32_t ci = v.firstCluster; ci < clusterEnd; ++ci) {
				const VariantCluster& vc = variantClusters_[ci];

				// Per-cluster active 5x5 cell early-out (at most 2x2 = 4 cells per cluster).
				if (doActiveCellCull &&
					vc.minCellX >= activeGridMinX && vc.maxCellX <= activeGridMaxX &&
					vc.minCellY >= activeGridMinY && vc.maxCellY <= activeGridMaxY) {
					bool clusterAttached = true;
					for (std::int32_t cy = vc.minCellY; cy <= vc.maxCellY && clusterAttached; ++cy) {
						for (std::int32_t cx = vc.minCellX; cx <= vc.maxCellX; ++cx) {
							if (!input.activeCells.IsCellAttached(cx, cy)) {
								clusterAttached = false;
								break;
							}
						}
					}
					if (clusterAttached) {
						continue;
					}
				}

				float minDistSq = 0.0f;
				if (hasValidCamPos) {
					const float clx = std::clamp(camPos.x, vc.box.min.x, vc.box.max.x) - camPos.x;
					const float cly = std::clamp(camPos.y, vc.box.min.y, vc.box.max.y) - camPos.y;
					const float clz = std::clamp(camPos.z, vc.box.min.z, vc.box.max.z) - camPos.z;
					minDistSq = clx * clx + cly * cly + clz * clz;
					if (effectiveMaxDistSq > 0.0f && minDistSq > effectiveMaxDistSq) {
						continue;
					}
				}

				if (input.enableFrustumCull && !input.frustum.IntersectsAabb(vc.box)) {
					continue;
				}

				if (input.forceFarLod) {
					wantTier[2] = true;
					break;
				}
				if (!hasValidCamPos) {
					wantTier[0] = true;
					wantTier[1] = (tiers.farLodDistSq > 1.0f);
					wantTier[2] = (tiers.ultraFarLodDistSq > 1.0f);
					break;
				}

				if (minDistSq <= tiers.nearMaxDistSq) {
					wantTier[0] = true;
				}
				const bool needMaxDist =
					(tiers.farLodDistSq > 1.0f && !wantTier[1]) ||
					(tiers.ultraFarLodDistSq > 1.0f && !wantTier[2]) ||
					(isDepthPrepass && !variantDistFading && ditherFadeStartDistSq < 1e29f);
				if (needMaxDist) {
					const float fx = std::max(std::abs(camPos.x - vc.box.min.x), std::abs(vc.box.max.x - camPos.x));
					const float fy = std::max(std::abs(camPos.y - vc.box.min.y), std::abs(vc.box.max.y - camPos.y));
					const float fz = std::max(std::abs(camPos.z - vc.box.min.z), std::abs(vc.box.max.z - camPos.z));
					const float maxDistSq = fx * fx + fy * fy + fz * fz;
					if (tiers.farLodDistSq > 1.0f && maxDistSq >= tiers.farLodDistSq &&
						(tiers.ultraFarLodDistSq <= 1.0f || minDistSq <= tiers.midMaxDistSq)) {
						wantTier[1] = true;
					}
					if (tiers.ultraFarLodDistSq > 1.0f && maxDistSq >= tiers.ultraFarLodDistSq) {
						wantTier[2] = true;
					}
					if (isDepthPrepass && maxDistSq >= ditherFadeStartDistSq) {
						variantDistFading = true;
					}
				}
				if (wantTier[0] &&
					(tiers.farLodDistSq <= 1.0f || wantTier[1]) &&
					(tiers.ultraFarLodDistSq <= 1.0f || wantTier[2]) &&
					(!isDepthPrepass || variantDistFading || ditherFadeStartDistSq >= 1e29f)) {
					break;
				}
			}
		} else {
			// Fallback when cluster table is unavailable (uses variant-wide box).
			if (input.forceFarLod) {
				wantTier[2] = true;
			} else {
				wantTier[0] = true;
				wantTier[1] = (tiers.farLodDistSq > 1.0f);
				wantTier[2] = (tiers.ultraFarLodDistSq > 1.0f);
			}
			if (hasValidCamPos && boxValid) {
				const float clx = std::clamp(camPos.x, box.min.x, box.max.x) - camPos.x;
				const float cly = std::clamp(camPos.y, box.min.y, box.max.y) - camPos.y;
				const float clz = std::clamp(camPos.z, box.min.z, box.max.z) - camPos.z;
				const float minDistSq = clx * clx + cly * cly + clz * clz;
				if (effectiveMaxDistSq > 0.0f && minDistSq > effectiveMaxDistSq) {
					wantTier = { false, false, false };
				} else if (!input.forceFarLod) {
					const float fx = std::max(std::abs(camPos.x - box.min.x), std::abs(box.max.x - camPos.x));
					const float fy = std::max(std::abs(camPos.y - box.min.y), std::abs(box.max.y - camPos.y));
					const float fz = std::max(std::abs(camPos.z - box.min.z), std::abs(box.max.z - camPos.z));
					const float maxDistSq = fx * fx + fy * fy + fz * fz;
					wantTier[0] = (minDistSq <= tiers.nearMaxDistSq);
					wantTier[1] = (tiers.farLodDistSq > 1.0f) && (maxDistSq >= tiers.farLodDistSq) &&
						(tiers.ultraFarLodDistSq <= 1.0f || minDistSq <= tiers.midMaxDistSq);
					wantTier[2] = (tiers.ultraFarLodDistSq > 1.0f) && (maxDistSq >= tiers.ultraFarLodDistSq);
					if (isDepthPrepass && maxDistSq >= ditherFadeStartDistSq) {
						variantDistFading = true;
					}
				}
			}
		}

		if (!wantTier[0] && !wantTier[1] && !wantTier[2]) {
			continue;
		}

		// Coalesce absent Mid/Ultra-Far tiers identically to CullStatics.cs.hlsl so small
		// single-tier meshes emit 1 indirect draw instead of 2-3 redundant split draws!
		if (!v.hasUltraFarLod && wantTier[2]) {
			wantTier[2] = false;
			if (v.hasMidLod) {
				wantTier[1] = true;
			} else {
				wantTier[0] = true;
			}
		}
		if (!v.hasMidLod && wantTier[1]) {
			wantTier[1] = false;
			wantTier[0] = true;
		}

		// Camera-coherent async GPU readback zero-instance skip (eliminates Hi-Z occluded empty indirect draws).
		if (allowAsyncZeroSkip &&
			v.bucketIndex < bucketCapacity_ &&
			renderFrame_ >= (v.uploadRenderFrame + kUploadZeroSkipGraceFrames)) {
			const std::uint32_t cBase = v.bucketIndex * kStaticLodTierCount;
			const std::uint32_t subCount = static_cast<std::uint32_t>(v.submeshSlots.size());
			for (std::uint32_t t = 0u; t < kStaticLodTierCount; ++t) {
				if (wantTier[t] && bucketZeroStreak_[cBase + t] >= kMinZeroStreakToSkip) {
					wantTier[t] = false;
					emptyDrawsSkipped += subCount;
				}
			}
			if (!wantTier[0] && !wantTier[1] && !wantTier[2]) {
				continue;
			}
		}

		const bool variantCrossFading =
			(wantTier[0] && wantTier[1]) ||
			(wantTier[1] && wantTier[2]) ||
			(wantTier[0] && wantTier[2]);
		const bool variantAnyDitherFade = !variantSettled || variantCrossFading || variantDistFading;
		if (occluderOnlyDepth && variantAnyDitherFade) {
			// Skip NullPS solid prepass while a large occluder straddles a tier cross-fade, pixel-fade,
			// or horizon-fade band so dithered color discards never fight against solid prepass depth.
			continue;
		}

		for (const std::uint32_t slot : v.submeshSlots) {
			if (slot >= residentSubmeshes_.size()) {
				continue;
			}
			const ResidentStaticSubmesh& sub = residentSubmeshes_[slot];
			if (sub.vertSlabIdx >= megaVertSlabs_.size() || !megaVertSlabs_[sub.vertSlabIdx].buf ||
				sub.indexCount[0] == 0u) {
				continue;
			}
			const bool alphaTest = (sub.materialFlags & StaticMeshMaterialFlags::AlphaTest) != 0u;
			if (occluderOnlyDepth && alphaTest) {
				continue; // Pure NullPS solid occluders only
			}
			const bool doubleSided = (sub.materialFlags & StaticMeshMaterialFlags::DoubleSided) != 0u;
			const bool needsDepthPs = isDepthPrepass ? (alphaTest || variantAnyDitherFade) : alphaTest;
			const std::uint32_t bKey = (needsDepthPs ? 2u : 0u) | (doubleSided ? 1u : 0u);
			auto& dstBucket = drawBuckets_[bKey];
			for (std::uint32_t t = 0u; t < kStaticLodTierCount; ++t) {
				if (wantTier[t] && sub.indexCount[t] > 0u) {
					dstBucket.push_back((slot << 2u) | t);
				}
			}
		}
	}

	const std::uint32_t totalDraws = static_cast<std::uint32_t>(
		drawBuckets_[0].size() + drawBuckets_[1].size() + drawBuckets_[2].size() + drawBuckets_[3].size());
	if (input.passKind != StaticPassKind::Reflections ||
		lastSubmittedDraws_.load(std::memory_order_relaxed) == 0u) {
		lastSubmittedDraws_.store(totalDraws, std::memory_order_relaxed);
		lastEmptyDrawsSkipped_.store(emptyDrawsSkipped, std::memory_order_relaxed);
	}
	if (totalDraws == 0u) {
		return true;
	}

	// Mega-slab & texture-coherent draw sort inside every bucket:
	//   - Primary key `(vertSlabIdx, idxSlabIdx[tier])` keeps Mega-VB & Mega-IB bound for hundreds of draws (~2-6 binds/pass!).
	//   - Secondary key `(diffuseSRV, normalSRV)` maximizes PS texture cache hits on non-NullPS buckets.
	for (std::uint32_t bKey = 0u; bKey < 4u; ++bKey) {
		auto& bucket = drawBuckets_[bKey];
		if (bucket.size() <= 2u) {
			continue;
		}
		const bool isNullPsBucket = isDepthPrepass && ((bKey & 2u) == 0u);
		std::sort(bucket.begin(), bucket.end(), [this, isNullPsBucket](std::uint32_t a, std::uint32_t b) {
			const std::uint32_t sa = a >> 2u;
			const std::uint32_t sb = b >> 2u;
			const std::uint32_t ta = a & 3u;
			const std::uint32_t tb = b & 3u;
			const auto& subA = residentSubmeshes_[sa];
			const auto& subB = residentSubmeshes_[sb];
			if (subA.vertSlabIdx != subB.vertSlabIdx) {
				return subA.vertSlabIdx < subB.vertSlabIdx;
			}
			if (subA.idxSlabIdx[ta] != subB.idxSlabIdx[tb]) {
				return subA.idxSlabIdx[ta] < subB.idxSlabIdx[tb];
			}
			if (!isNullPsBucket) {
				if (subA.diffuseSRV.get() != subB.diffuseSRV.get()) {
					return subA.diffuseSRV.get() < subB.diffuseSRV.get();
				}
				if (subA.normalSRV.get() != subB.normalSRV.get()) {
					return subA.normalSRV.get() < subB.normalSRV.get();
				}
			}
			if (sa != sb) {
				return sa < sb;
			}
			return ta < tb;
		});
	}

	ID3D11VertexShader* vsDepthNull = nullptr;
	ID3D11VertexShader* vsDepthAlpha = nullptr;
	ID3D11VertexShader* vsColor = nullptr;
	ID3D11PixelShader* ps = nullptr;
	if (isDepthPrepass) {
		const bool hasNullBuckets = !drawBuckets_[0].empty() || !drawBuckets_[1].empty();
		const bool hasAlphaBuckets = !drawBuckets_[2].empty() || !drawBuckets_[3].empty();
		if (hasNullBuckets) {
			vsDepthNull = GetStaticVS(StaticVsKind::DepthNull);
			if (!vsDepthNull) {
				return false;
			}
		}
		if (hasAlphaBuckets) {
			vsDepthAlpha = GetStaticVS(StaticVsKind::DepthAlpha);
			ps = GetStaticDepthPS(input.reverseZ);
			if (!vsDepthAlpha || !ps) {
				return false;
			}
		}
	} else {
		vsColor = GetStaticVS(isDeferredColor ? StaticVsKind::Deferred : StaticVsKind::Forward);
		ps = GetStaticPS(isDeferredColor, input.reverseZ);
		if (!vsColor || !ps) {
			return false;
		}
	}

	ID3D11Buffer* perFrameBuf = input.perFrameCBOverride
		? input.perFrameCBOverride
		: (globals::game::perFrame.get() ? *globals::game::perFrame.get() : nullptr);
	if (!perFrameBuf) {
		return false;
	}

	// 2. Check D3D11.1 constant-buffer offsetting (`VSSetConstantBuffers1` / `PSSetConstantBuffers1`)
	//    for ZERO per-frame Map(WRITE_DISCARD) calls on steady frames.
	winrt::com_ptr<ID3D11DeviceContext1> ctx1;
	const bool useOffsetCB =
		constantBufferOffsettingSupported_ &&
		submeshDrawParamsBuf_ != nullptr &&
		submeshDrawParamsCPU_.size() >= residentSubmeshes_.size() * kStaticLodTierCount &&
		submeshDrawParamsCapacity_ >= submeshDrawParamsCPU_.size() &&
		SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), ctx1.put_void())) &&
		ctx1 != nullptr;

	ID3D11SamplerState* anisoSamp = input.anisoWrapSampler ? input.anisoWrapSampler : anisoWrapSampler_.get();
	ID3D11SamplerState* linearSamp = input.linearSampler ? input.linearSampler : linearSampler_.get();
	ID3D11RasterizerState* rsSolid = input.rsSolid ? input.rsSolid : rsStateSolid_.get();
	ID3D11RasterizerState* rsDouble = input.rsDoubleSided ? input.rsDoubleSided : rsStateDoubleSided_.get();

	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	ID3D11Buffer* renderCB[1]{ input.renderParamsCB };
	ID3D11Buffer* fallbackDrawCB[1]{ staticDrawParamsCB_->CB() };
	ID3D11Buffer* cellFadeCB[1]{ input.cellFadeCB };
	ID3D11Buffer* sharedCB[1]{ globals::state->sharedDataCB->CB() };
	ID3D11Buffer* perFrameCB[1]{ perFrameBuf };
	ID3D11Buffer* hostPSCBs[3]{
		globals::state->permutationCB->CB(),
		globals::state->sharedDataCB->CB(),
		globals::state->featureDataCB->CB()
	};

	ID3D11ShaderResourceView* sharedVsSRVs[2]{
		instancesBuf_->srv.get(),
		visibleIndicesBuf_->srv.get()
	};
	StaticFrameParamsCB fcb{};
	fcb.snowTintAndStr[0] = input.snowTint[0];
	fcb.snowTintAndStr[1] = input.snowTint[1];
	fcb.snowTintAndStr[2] = input.snowTint[2];
	fcb.snowTintAndStr[3] = input.snowStrength;
	fcb.staticTierFade[0] = regTiers.farLodDist;
	fcb.staticTierFade[1] = regTiers.midHalfBand;
	fcb.staticTierFade[2] = regTiers.ultraFarLodDist;
	fcb.staticTierFade[3] = regTiers.farHalfBand;
	const bool doRegPxFade = hasProjScale && (regMinPx > 0.01f);
	const float regPxFadeWidth = doRegPxFade ? std::max(regMinPx * 0.65f, 1.0f) : 0.0f;
	fcb.staticPixelAndDist[0] = doRegPxFade ? regMinPx : 0.0f;
	fcb.staticPixelAndDist[1] = (doRegPxFade && regPxFadeWidth > 0.0f) ? (1.0f / regPxFadeWidth) : 0.0f;
	fcb.staticPixelAndDist[2] = doRegPxFade ? input.projScale : 0.0f;
	fcb.staticPixelAndDist[3] = maxRenderDist;
	fcb.landmarkTierFade[0] = lmTiers.farLodDist;
	fcb.landmarkTierFade[1] = lmTiers.midHalfBand;
	fcb.landmarkTierFade[2] = lmTiers.ultraFarLodDist;
	fcb.landmarkTierFade[3] = lmTiers.farHalfBand;
	const bool doLmPxFade = hasProjScale && (lmMinPx > 0.01f);
	const float lmPxFadeWidth = doLmPxFade ? std::max(lmMinPx * 0.65f, 1.0f) : 0.0f;
	fcb.landmarkPixelAndDist[0] = doLmPxFade ? lmMinPx : 0.0f;
	fcb.landmarkPixelAndDist[1] = (doLmPxFade && lmPxFadeWidth > 0.0f) ? (1.0f / lmPxFadeWidth) : 0.0f;
	fcb.landmarkPixelAndDist[2] = doLmPxFade ? input.projScale : 0.0f;
	fcb.landmarkPixelAndDist[3] = lmMaxRenderDist;
	staticFrameParamsCB_->Update(fcb);
	ID3D11Buffer* frameCB[1]{ staticFrameParamsCB_->CB() };

	if (!isDepthPrepass) {
		ctx->VSSetShader(vsColor, nullptr, 0);
	}
	ctx->VSSetConstantBuffers(0, 1, renderCB);
	if (!useOffsetCB) {
		ctx->VSSetConstantBuffers(1, 1, fallbackDrawCB);
	}
	ctx->VSSetConstantBuffers(2, 1, cellFadeCB);
	ctx->VSSetConstantBuffers(3, 1, frameCB);
	ctx->VSSetConstantBuffers(5, 1, sharedCB);
	ctx->VSSetConstantBuffers(12, 1, perFrameCB);
	ctx->VSSetShaderResources(1, 2, sharedVsSRVs);

	ctx->PSSetConstantBuffers(0, 1, renderCB);
	if (!useOffsetCB) {
		ctx->PSSetConstantBuffers(1, 1, fallbackDrawCB);
	}
	if (!isDepthPrepass) {
		ctx->PSSetShader(ps, nullptr, 0);
		ctx->PSSetConstantBuffers(3, 1, frameCB);
		ctx->PSSetConstantBuffers(4, 3, hostPSCBs);
		ctx->PSSetConstantBuffers(12, 1, perFrameCB);
	}
	ID3D11SamplerState* samplers[2]{ anisoSamp, linearSamp };
	ctx->PSSetSamplers(0, isDepthPrepass ? 1u : 2u, samplers);

	ID3D11Buffer* indirectArgs = indirectArgsBuf_->resource.get();
	ID3D11Buffer* drawParamsTableBuf = submeshDrawParamsBuf_.get();
	ID3D11ShaderResourceView* fallbackDiffuse = fallbackDiffuseSRV_.get();
	ID3D11ShaderResourceView* fallbackNormal = fallbackFlatNormalSRV_.get();
	ID3D11ShaderResourceView* fallbackBlack = fallbackBlackSRV_.get();

	// Optimal state-transition bucket ordering:
	//   DepthPrepass:      0(NullPS,Solid) -> 1(NullPS,Double) -> 3(AlphaPS,Double) -> 2(AlphaPS,Solid)
	//                      (at most 1 PSSetShader switch, 1-2 RSSetState switches!)
	//   Color/Reflections: 0(Opaque,Solid) -> 2(Alpha,Solid)   -> 1(Opaque,Double)  -> 3(Alpha,Double)
	//                      (0 PSSetShader switches, at most 1 RSSetState switch!)
	static constexpr std::uint32_t kDepthBucketOrder[4]{ 0u, 1u, 3u, 2u };
	static constexpr std::uint32_t kColorBucketOrder[4]{ 0u, 2u, 1u, 3u };
	const std::uint32_t* bucketOrder = isDepthPrepass ? kDepthBucketOrder : kColorBucketOrder;

	int lastDoubleSided = -1;
	int lastDepthNullPs = -1;
	ID3D11ShaderResourceView* lastVertSRV = nullptr;
	ID3D11Buffer* lastIndexBuf = nullptr;
	ID3D11ShaderResourceView* lastPsSRVs[4]{ nullptr, nullptr, nullptr, nullptr };
	constexpr UINT kSlotConstCount = 16u; // 256 bytes = 16 x float4 constants

	for (std::uint32_t oi = 0u; oi < 4u; ++oi) {
		const std::uint32_t bKey = bucketOrder[oi];
		const auto& bucket = drawBuckets_[bKey];
		if (bucket.empty()) {
			continue;
		}

		const int ds = static_cast<int>(bKey & 1u);
		if (ds != lastDoubleSided) {
			ctx->RSSetState(ds ? rsDouble : rsSolid);
			lastDoubleSided = ds;
		}

		const int wantNullPs = (isDepthPrepass && (bKey & 2u) == 0u) ? 1 : 0;
		if (isDepthPrepass && wantNullPs != lastDepthNullPs) {
			ctx->VSSetShader(wantNullPs ? vsDepthNull : vsDepthAlpha, nullptr, 0);
			ctx->PSSetShader(wantNullPs ? nullptr : ps, nullptr, 0);
			lastDepthNullPs = wantNullPs;
			lastPsSRVs[0] = nullptr;
		}

		for (const std::uint32_t packed : bucket) {
			const std::uint32_t s = packed >> 2u;
			const std::uint32_t tier = packed & 3u;
			const ResidentStaticSubmesh& sub = residentSubmeshes_[s];
			const std::uint32_t drawSlot = s * kStaticLodTierCount + tier;

			const std::uint32_t vSlab = sub.vertSlabIdx;
			const std::uint32_t iSlab = sub.idxSlabIdx[tier];
			if (vSlab >= megaVertSlabs_.size() || !megaVertSlabs_[vSlab].buf ||
				iSlab >= megaIdxSlabs_.size() || !megaIdxSlabs_[iSlab].buf) {
				continue;
			}

			if (useOffsetCB) {
				const UINT firstConst = static_cast<UINT>(drawSlot * kSlotConstCount);
				ctx1->VSSetConstantBuffers1(1u, 1u, &drawParamsTableBuf, &firstConst, &kSlotConstCount);
				if (!isDepthPrepass || !wantNullPs) {
					ctx1->PSSetConstantBuffers1(1u, 1u, &drawParamsTableBuf, &firstConst, &kSlotConstCount);
				}
			} else if (drawSlot < submeshDrawParamsCPU_.size()) {
				staticDrawParamsCB_->Update(submeshDrawParamsCPU_[drawSlot].params);
			} else {
				const StaticDrawParamsSlot fallbackSlot = BuildStaticDrawParamsSlot(sub, tier);
				staticDrawParamsCB_->Update(fallbackSlot.params);
			}

			ID3D11ShaderResourceView* vertSRV = megaVertSlabs_[vSlab].buf->srv.get();
			if (vertSRV != lastVertSRV) {
				ctx->VSSetShaderResources(0, 1, &vertSRV);
				lastVertSRV = vertSRV;
			}

			ID3D11Buffer* ib = megaIdxSlabs_[iSlab].buf.get();
			if (ib != lastIndexBuf) {
				ctx->IASetIndexBuffer(ib, DXGI_FORMAT_R32_UINT, 0u);
				lastIndexBuf = ib;
			}

			if (isDepthPrepass) {
				if (!wantNullPs) {
					ID3D11ShaderResourceView* diffSRV = sub.diffuseSRV ? sub.diffuseSRV.get() : fallbackDiffuse;
					if (diffSRV != lastPsSRVs[0]) {
						ctx->PSSetShaderResources(0, 1, &diffSRV);
						lastPsSRVs[0] = diffSRV;
					}
				}
			} else {
				ID3D11ShaderResourceView* psSRVs[4]{
					sub.diffuseSRV ? sub.diffuseSRV.get() : fallbackDiffuse,
					sub.normalSRV ? sub.normalSRV.get() : fallbackNormal,
					sub.rmaosSRV ? sub.rmaosSRV.get() : fallbackBlack,
					sub.glowSRV ? sub.glowSRV.get() : fallbackBlack
				};
				if (psSRVs[0] != lastPsSRVs[0] || psSRVs[1] != lastPsSRVs[1] ||
					psSRVs[2] != lastPsSRVs[2] || psSRVs[3] != lastPsSRVs[3]) {
					ctx->PSSetShaderResources(0, 4, psSRVs);
					lastPsSRVs[0] = psSRVs[0];
					lastPsSRVs[1] = psSRVs[1];
					lastPsSRVs[2] = psSRVs[2];
					lastPsSRVs[3] = psSRVs[3];
				}
			}

			ctx->DrawIndexedInstancedIndirect(indirectArgs, static_cast<UINT>(drawSlot * 20u));
		}
	}

	ID3D11ShaderResourceView* nullVsSRVs[3]{ nullptr, nullptr, nullptr };
	ID3D11ShaderResourceView* nullPsSRVs[4]{ nullptr, nullptr, nullptr, nullptr };
	ctx->VSSetShaderResources(0, 3, nullVsSRVs);
	ctx->PSSetShaderResources(0, 4, nullPsSRVs);
	return true;
}

StaticObjectStats GpuStaticObjectManager::GetStats() const
{
	StaticObjectStats s{};
	s.totalInstances = instanceCount_;
	s.totalModelsQueued = totalModelsQueued_.load(std::memory_order_relaxed);
	s.residentModels = residentModels_.load(std::memory_order_relaxed);
	s.residentSubmeshes = static_cast<std::uint32_t>(residentSubmeshes_.size());
	s.totalTriangles = totalTriangles_.load(std::memory_order_relaxed);
	s.cacheHits = cacheHits_.load(std::memory_order_relaxed);
	s.authoredLodHits = authoredLodHits_.load(std::memory_order_relaxed);
	s.simplifiedOnCpu = simplifiedOnCpu_.load(std::memory_order_relaxed);
	s.skippedOrFailed = skippedOrFailed_.load(std::memory_order_relaxed);
	s.uniqueTexturesResident = static_cast<std::uint32_t>(textureCache_.size());
	s.enableParentLinks = static_cast<std::uint32_t>(enableParentLinks_.size());
	s.lastVisibleInstances = lastVisibleInstances_.load(std::memory_order_relaxed);
	s.visibleReadbackValid = visibleReadbackValid_.load(std::memory_order_relaxed);
	s.totalWorldspaceVariants = static_cast<std::uint32_t>(variants_.size());
	s.inRangeVariants = inRangeVariants_.load(std::memory_order_relaxed);
	s.activeSubmeshes = activeSubmeshCount_;
	s.evictedModels = evictedModels_.load(std::memory_order_relaxed);
	s.missingDiffuseTextures = missingDiffuseTextures_.load(std::memory_order_relaxed);
	s.lastSubmittedDraws = lastSubmittedDraws_.load(std::memory_order_relaxed);
	s.lastEmptyDrawsSkipped = lastEmptyDrawsSkipped_.load(std::memory_order_relaxed);
	s.megaVertSlabs = static_cast<std::uint32_t>(megaVertSlabs_.size());
	s.megaIdxSlabs = static_cast<std::uint32_t>(megaIdxSlabs_.size());
	s.megaVertBytesUsed = megaVertBytesUsed_;
	s.megaIdxBytesUsed = megaIdxBytesUsed_;
	{
		std::scoped_lock lk(queueMutex_);
		s.pendingPrepare = static_cast<std::uint32_t>(prepareQueue_.size());
		s.pendingUpload = static_cast<std::uint32_t>(uploadQueue_.size());
	}
	return s;
}

} // namespace streamlod::adapter
