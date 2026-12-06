#ifndef __STREAMLOD_COMMON_HLSLI__
#define __STREAMLOD_COMMON_HLSLI__

static const float STREAMLOD_CELL_SIZE = 4096.0f;
static const float STREAMLOD_INV_CELL_SIZE = 1.0f / 4096.0f;

static const uint STREAMLOD_INST_ACTIVE = 1u << 0;
static const uint STREAMLOD_INST_HAS_ENABLE_PARENT = 1u << 1;
static const uint STREAMLOD_INST_IS_TREE_IMPOSTOR = 1u << 2;
static const uint STREAMLOD_INST_IS_STATIC_MESH = 1u << 3;
static const uint STREAMLOD_INST_IS_DEBUG_MARKER = 1u << 4;

static const uint STREAMLOD_META_READY = 1u << 0;
static const uint STREAMLOD_META_TRUE_PBR = 1u << 1;
static const uint STREAMLOD_INVALID_BUCKET = 0xFFFFFFFFu;

// Byte-for-byte match with `streamlod::GpuInstanceData` (48 bytes, 16-byte aligned).
struct GpuInstanceData
{
	float4 posAndScale;     // xyz = absolute world pos, w = uniform scale
	float4 rotRadiusIdxFlg; // x = rotZ (rad), y = unscaled boundRadius, z = asfloat(modelIndex), w = asfloat(flags)
	float4 colorAndFade;    // rgb = tint, w = fadeParam
};

// Byte-for-byte match with `streamlod::adapter::GpuImpostorModelMeta` (32 bytes, 16-byte aligned).
struct GpuImpostorModelMeta
{
	float4 boundCenterAndRadius; // xyz = local framing sphere center, w = local framing sphere radius
	uint sliceIndex;
	uint gridDim;
	float readyTime;
	uint flags; // bit 0 = ready, bit 1 = truePbr
};

// Byte-for-byte match with `streamlod::adapter::GpuTree3DModelBucket` (32 bytes, 16-byte aligned).
struct GpuTree3DModelBucket
{
	float4 boundCenterAndRadius; // xyz = local tight framing sphere center, w = local framing sphere radius
	uint bucketIndex;            // 0..maxBuckets-1, or STREAMLOD_INVALID_BUCKET if not resident
	uint instanceOffset;         // Start slot in shared Mesh3DVisibleIndices buffer
	uint instanceCapacity;       // Max visible instances reserved for this bucket
	float readyTime;             // SharedData::Timer when 3D mesh became resident
};

// Byte-for-byte match with `streamlod::TestMeshVertex` (48 bytes).
struct TestMeshVertex
{
	float3 position;
	float3 normal;
	float2 uv;
	float4 color;
};

int2 StreamLODWorldToCell(float2 worldXY)
{
	return int2(floor(worldXY * STREAMLOD_INV_CELL_SIZE));
}

// Mirrors `streamlod::ActiveCellGrid::IsCellAttached` bit-for-bit using uint2(maskLo, maskHi).
bool StreamLODIsCellAttached(
	int2 cellCoord,
	int2 gridOrigin,
	uint gridLength,
	uint2 maskLoHi)
{
	int2 local = cellCoord - gridOrigin;
	if (local.x < 0 || local.y < 0 ||
		(uint)local.x >= gridLength || (uint)local.y >= gridLength) {
		return false;
	}

	uint bitIndex = (uint)local.y * gridLength + (uint)local.x;
	if (bitIndex >= 64u) {
		return false;
	}

	uint word = (bitIndex < 32u) ? maskLoHi.x : maskLoHi.y;
	uint bit = 1u << (bitIndex & 31u);
	return (word & bit) != 0u;
}

// Looks up smooth active-cell fade-out factor [0..1] (1 = outside active grid / fully visible,
// smoothly ramps 1 -> 0 over ActiveCellFadeSeconds once a cell attaches).
float StreamLODLookupCellFade(
	int2 cellCoord,
	int2 gridOrigin,
	uint gridLength,
	float4 cellFade[16])
{
	if (gridLength == 0u) {
		return 1.0f;
	}
	int2 local = cellCoord - gridOrigin;
	if (local.x < 0 || local.y < 0 ||
		(uint)local.x >= gridLength || (uint)local.y >= gridLength) {
		return 1.0f;
	}
	uint idx = (uint)local.y * gridLength + (uint)local.x;
	if (idx >= 64u) {
		return 1.0f;
	}
	float4 v = cellFade[idx >> 2u];
	uint comp = idx & 3u;
	return (comp == 0u) ? v.x : ((comp == 1u) ? v.y : ((comp == 2u) ? v.z : v.w));
}

bool StreamLODIsBitSet(StructuredBuffer<uint> bitset, uint bitIndex)
{
	uint word = bitset[bitIndex >> 5u];
	return (word & (1u << (bitIndex & 31u))) != 0u;
}

float3 StreamLODRotateZ(float3 v, float radians)
{
	float s, c;
	sincos(radians, s, c);
	return float3(v.x * c - v.y * s, v.x * s + v.y * c, v.z);
}

// NaN/Inf-safe normalization and output sanitization helpers (bit-exact IEEE-754 exponent check
// via asuint so D3DCompiler never optimizes the check away or emits warning X3577 without /Gis).
bool StreamLODIsFinite1(float v)
{
	return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

float3 StreamLODSafeNormalize(float3 v, float3 fallback)
{
	const float lenSq = dot(v, v);
	return (StreamLODIsFinite1(lenSq) && lenSq > 1e-8f) ? (v * rsqrt(lenSq)) : fallback;
}

float3 StreamLODSanitizeColor(float3 c)
{
	const uint3 bits = asuint(c) & 0x7F800000u;
	return all(bits != 0x7F800000u) ? max(c, float3(0.0f, 0.0f, 0.0f)) : float3(0.0f, 0.0f, 0.0f);
}

float2 StreamLODSanitizeFloat2(float2 v)
{
	const uint2 bits = asuint(v) & 0x7F800000u;
	return all(bits != 0x7F800000u) ? v : float2(0.0f, 0.0f);
}

float StreamLODSanitizeScalar(float v, float fallback)
{
	return StreamLODIsFinite1(v) ? v : fallback;
}

// ============================================================================
// Hemi-Octahedral Math (1:1 mirror of `core/src/OctahedralMath.cpp`)
// ============================================================================

float2 StreamLODEncodeHemiOctahedral(float3 dir)
{
	float3 d = normalize(dir);
	if (d.z < 0.0f) {
		d.z = 0.0f;
		float lxy = length(d.xy);
		d.xy = (lxy > 1e-6f) ? (d.xy / lxy) : float2(1.0f, 0.0f);
	}
	float l1 = abs(d.x) + abs(d.y) + d.z;
	float2 p = d.xy / max(l1, 1e-6f);
	float2 oct = float2(p.x + p.y, p.x - p.y);
	return saturate(oct * 0.5f + 0.5f);
}

float3 StreamLODDecodeHemiOctahedral(float2 uv)
{
	float2 oct = saturate(uv) * 2.0f - 1.0f;
	float px = 0.5f * (oct.x + oct.y);
	float py = 0.5f * (oct.x - oct.y);
	float pz = max(0.0f, 1.0f - abs(px) - abs(py));
	return normalize(float3(px, py, pz));
}

float3 StreamLODHemiOctahedralGridDir(uint cellX, uint cellY, uint gridDim)
{
	float denom = max((float)(gridDim - 1u), 1.0f);
	float2 uv = float2((float)cellX, (float)cellY) / denom;
	return StreamLODDecodeHemiOctahedral(uv);
}

void StreamLODBuildImpostorBasis(float3 viewDir, out float3 outRight, out float3 outUp)
{
	float3 fwd = normalize(viewDir);
	float3 refUp = (abs(fwd.z) < 0.999f) ? float3(0.0f, 0.0f, 1.0f) : float3(0.0f, 1.0f, 0.0f);
	outRight = normalize(cross(refUp, fwd));
	outUp = normalize(cross(fwd, outRight));
}

void StreamLODSampleHemiOctahedralGrid(
	float3 viewDir,
	uint gridDim,
	out uint3 outCellX,
	out uint3 outCellY,
	out float3 outWeights)
{
	if (gridDim <= 1u) {
		outCellX = uint3(0u, 0u, 0u);
		outCellY = uint3(0u, 0u, 0u);
		outWeights = float3(1.0f, 0.0f, 0.0f);
		return;
	}

	float2 uv = StreamLODEncodeHemiOctahedral(viewDir);
	float maxCoord = (float)(gridDim - 1u);
	float2 g = clamp(uv * maxCoord, 0.0f, maxCoord);
	uint ix = min((uint)floor(g.x), gridDim - 2u);
	uint iy = min((uint)floor(g.y), gridDim - 2u);
	float fx = saturate(g.x - (float)ix);
	float fy = saturate(g.y - (float)iy);

	if (fx >= fy) {
		outCellX = uint3(ix, ix + 1u, ix + 1u);
		outCellY = uint3(iy, iy, iy + 1u);
		outWeights = float3(1.0f - fx, fx - fy, fy);
	} else {
		outCellX = uint3(ix, ix, ix + 1u);
		outCellY = uint3(iy, iy + 1u, iy + 1u);
		outWeights = float3(1.0f - fy, fy - fx, fx);
	}
}

// ============================================================================
// Stereoscopic VR (FRAMEBUFFER_STEREOSCOPIC) & Monoscopic FrameBuffer Helpers
// ----------------------------------------------------------------------------
// Isolates 2-eye FrameBuffer array indexing on Skyrim VR / Open Shaders VR
// forks while compiling to zero-cost direct aliases on monoscopic SE/AE hosts.
// Eye index is passed explicitly via RenderFlags bit 2 (0 = left, 1 = right)
// so callers never silently default to eye 0 in stereo builds.
// ============================================================================
static const uint STREAMLOD_RENDER_FLAG_EYE_RIGHT = 1u << 2;

uint StreamLODGetEyeIndex(uint renderFlags)
{
#if defined(FRAMEBUFFER_STEREOSCOPIC)
	return (renderFlags & STREAMLOD_RENDER_FLAG_EYE_RIGHT) != 0u ? 1u : 0u;
#else
	return 0u;
#endif
}

#if defined(__FRAMEBUFFER_DEPENDENCY_HLSL__)

float4x4 StreamLODCameraViewProj(uint eyeIndex)
{
#	if defined(FRAMEBUFFER_STEREOSCOPIC)
	return FrameBuffer::CameraViewProj[eyeIndex];
#	else
	return FrameBuffer::CameraViewProj;
#	endif
}

float4 StreamLODCameraPosAdjust(uint eyeIndex)
{
#	if defined(FRAMEBUFFER_STEREOSCOPIC)
	return FrameBuffer::CameraPosAdjust[eyeIndex];
#	else
	return FrameBuffer::CameraPosAdjust;
#	endif
}

float4 StreamLODCameraPreviousPosAdjust(uint eyeIndex)
{
#	if defined(FRAMEBUFFER_STEREOSCOPIC)
	return FrameBuffer::CameraPreviousPosAdjust[eyeIndex];
#	else
	return FrameBuffer::CameraPreviousPosAdjust;
#	endif
}

float3 StreamLODWorldToView(float3 vec, bool isPosition, uint eyeIndex)
{
#	if defined(FRAMEBUFFER_STEREOSCOPIC)
	return mul(FrameBuffer::CameraView[eyeIndex], float4(vec, (float)isPosition)).xyz;
#	else
	return FrameBuffer::WorldToView(vec, isPosition);
#	endif
}

// Conservative stereo midpoint camera position for single-dispatch compute culling.
float3 StreamLODStereoMidpointPos()
{
#	if defined(FRAMEBUFFER_STEREOSCOPIC)
	return (FrameBuffer::CameraPosAdjust[0].xyz + FrameBuffer::CameraPosAdjust[1].xyz) * 0.5f;
#	else
	return FrameBuffer::CameraPosAdjust.xyz;
#	endif
}

#endif // __FRAMEBUFFER_DEPENDENCY_HLSL__

#endif // __STREAMLOD_COMMON_HLSLI__
