// ============================================================================
// StreamLOD Milestone 3 — GPU-Instanced 3D Static Object Streaming LOD
// ----------------------------------------------------------------------------
// Renders authored `_lod_0.nif` or QEM-simplified 3D static meshes (mountains,
// cliffs, rocks, castles, forts, bridges, ruins, towers, walls, architecture)
// via per-submesh DrawIndexedInstancedIndirect + vertex pulling, with:
//   - Exact Skyrim 3D Euler XYZ rotation (NiMatrix3::SetEulerAnglesXYZ)
//   - Smooth active 5x5 cell handoff fade-out + stream fade-in dither
//   - Exact zero-ghosting TAA/DLSS/FSR screen-space motion vectors
//   - Screen-space cotangent-frame normal mapping (zero extra vertex storage)
//   - TruePBR RMAOS + Skyrim directional snow slope shading
//   - Full Linear Lighting, Effects11, Terrain Shadows, Cloud Shadows, IBL,
//     Skylighting/SSGI (Deferred G-Buffer), Weather Fog, Exponential Height
//     Fog, Pre-Exposure, Depth Prepass, and Water Reflections.
// ============================================================================

#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "StreamLOD/Common.hlsli"

// Byte-for-byte match with `streamlod::adapter::PackedStaticVertex` (24 bytes).
struct PackedStaticVertex
{
	float3 position;
	uint packedNormal; // Octahedral snorm16x2 (low 16 = octX, high 16 = octY)
	uint packedUv;     // Unorm16x2 decoded via UvMinAndRange
	uint packedColor;  // RGBA8_UNORM (rgb = vertex color, a = snow mask)
};

// Byte-for-byte match with `streamlod::GpuStaticInstanceData` (64 bytes, 16-byte aligned).
// `rotQuat` is precomputed on CPU from exact Skyrim NiMatrix3::SetEulerAnglesXYZ (zero sincos on GPU).
struct GpuStaticInstanceData
{
	float4 posAndScale;  // xyz = absolute world pos, w = uniform scale
	float4 rotQuat;      // xyzw = unit quaternion matching NiMatrix3::SetEulerAnglesXYZ
	uint4 meta;          // x = modelIndex, y = flags, z = extraIndex, w = reserved
	float4 colorAndFade; // rgb = tint, w = fadeParam
};

// Byte-for-byte match with `StreamLOD::RenderParamsCB` (112 bytes).
cbuffer RenderParams : register(b0)
{
	float4 FogNearColorAndValid; // rgb = near fog color, w = fogValid (0/1)
	float4 FogFarColorAndDebug;  // rgb = far fog color, w = debugColorByCell (0/1)
	float4 FogParam;             // x = near/(far-near), y = 1/(far-near), z = fogPower, w = fogMax
	int2 ActiveGridOrigin;
	uint ActiveGridLength;
	uint RenderFlags;            // bit 0 = reverseZ, bit 1 = inReflection
	float4 ImpostorTuning;       // x = alphaCutoff, y = parallaxStrength, z = fadeInDuration, w = sheetResolution
	float4 CrossFadeParams;      // x = fadeStart, y = invFadeWidth, z = fadeEnd, w = unused
	float CurrentTimer;
	uint DitherFrameCount;
	float2 TimingReserved;
};

// Byte-for-byte match with `streamlod::adapter::StaticDrawParamsCB` (128 bytes, 256-byte D3D11.1 slot stride).
// 100% static per (submesh, tier) draw slot for zero-Map D3D11.1 VSSetConstantBuffers1/PSSetConstantBuffers1 binding.
cbuffer StaticDrawParams : register(b1)
{
	uint InstanceOffset;
	uint MaterialFlags;
	float ReadyTime;
	float AlphaTestThreshold;

	float4 ColorScale;           // rgb = PBR colorScale, w = specularLevel (default 0.04)
	float4 RoughnessParams;      // x = roughnessScale, y = roughnessOffset, z = hasRmaos (0/1), w = snowCosThreshold
	float4 EmissiveColorAndMult; // rgb = emissiveColor (sRGB), w = emissiveMultiple (>0 enables emissive)
	float4 UvMinAndRange;        // xy = uvMin, zw = uvRange for unorm16x2 UV decode
	uint BaseVertex;             // Vertex base offset inside Mega-VB slab
	uint TierIndex;              // 0 = Near LOD0, 1 = Mid LOD1, 2 = Ultra-Far LOD2
	float BoundRadius;           // Local framing sphere radius (for smooth pixel-size fade ramp)
	uint TierAvailFlags;         // bit 0 = hasMidLod, bit 1 = hasUltraFarLod
	float4 AnimPivotAndSpeed;    // xyz = baked model-space spin pivot, w = angularSpeedRadPerSec (0 = static)
	float4 AnimAxisAndPad;       // xyz = unit model-space spin axis, w = unused
};

// Byte-for-byte match with `StreamLOD::CellFadeCB` (256 bytes).
cbuffer CellFadeParams : register(b2)
{
	float4 CellFade[16];
};

// Byte-for-byte match with `streamlod::adapter::StaticFrameParamsCB` (80 bytes).
// Updated once per Render() call for directional snow, tier cross-fade, and smooth pixel/horizon fade.
cbuffer StaticFrameParams : register(b3)
{
	float4 SnowTintAndStr;       // rgb = directional snow sRGB albedo, w = directional snow strength (0..1)
	float4 StaticTierFade;       // x = midDist, y = midHalfBand, z = farDist, w = farHalfBand
	float4 StaticPixelAndDist;   // x = minPixelSize, y = invPixelFadeWidth, z = projScale, w = maxRenderDist (0=unlimited)
	float4 LandmarkTierFade;     // x = lmMidDist, y = lmMidHalfBand, z = lmFarDist, w = lmFarHalfBand
	float4 LandmarkPixelAndDist; // x = lmMinPx, y = lmInvPxFadeWidth, z = projScale, w = lmMaxRenderDist (0=unlimited)
};

static const uint kMatFlagAlphaTest         = 1u << 0;
static const uint kMatFlagVertexColors      = 1u << 1;
static const uint kMatFlagDoubleSided       = 1u << 2;
static const uint kMatFlagTruePbr           = 1u << 3;
static const uint kMatFlagFoliage           = 1u << 4;
static const uint kMatFlagHasNormalMap      = 1u << 5;
static const uint kMatFlagDirectionalSnow   = 1u << 6;
static const uint kMatFlagModelSpaceNorm    = 1u << 7;
static const uint kMatFlagHasGlowMap        = 1u << 8;
static const uint kMatFlagExternalEmittance = 1u << 9;
static const uint kMatFlagHasVertexAlpha    = 1u << 10;

// Optional per-instance directional snow bit in GpuStaticInstanceData::meta.y.
static const uint kStaticInstFlagDirectionalSnow = 1u << 5;

// 6-FMA unit quaternion rotation matching exact Skyrim NiMatrix3::SetEulerAnglesXYZ (zero sincos!).
float3 StreamLODRotateQuat(float3 v, float4 q)
{
	const float3 t = 2.0f * cross(q.xyz, v);
	return v + q.w * t + cross(q.xyz, t);
}

// Rodrigues rotation around a unit axis (used for M5A animated windmills & waterwheels).
float3 StreamLODSpinOffset(float3 r, float3 axis, float s, float c)
{
	return r * c + cross(axis, r) * s + axis * (dot(axis, r) * (1.0f - c));
}

#if defined(DEPTH_NULL_VS)
struct VS_OUTPUT
{
	float4 Position : SV_POSITION0;
};
#elif defined(DEPTH_ONLY)
struct VS_OUTPUT
{
	float4 Position : SV_POSITION0;
	float2 TexCoord : TEXCOORD0;
	float3 FadeParams : TEXCOORD1; // x = combined fade [0..1], y = vtxAlpha, z = signed tier cross-fade dither
};
#else
struct VS_OUTPUT
{
	float4 Position : SV_POSITION0;
	float4 WorldPosition : POSITION1;         // Camera-relative position this frame
	float4 PreviousWorldPosition : POSITION2; // Camera-relative position previous frame
	float3 NormalWS : NORMAL0;
	float2 TexCoord : TEXCOORD0;
	float4 VertexColor : COLOR0;              // rgb = tinted vertex color, a = snow vertex mask / vtxAlpha
#	if !defined(DEFERRED)
	float4 FogData : TEXCOORD1;               // rgb = raw fog color, a = raw fog factor (forward/reflections only)
#	endif
	float2 FadeParams : TEXCOORD2;            // x = combined fade [0..1], y = signed tier cross-fade dither
	nointerpolation uint InstanceFlags : TEXCOORD3;
};
#endif

#ifdef VSHADER

StructuredBuffer<PackedStaticVertex> MeshVertices : register(t0);
StructuredBuffer<GpuStaticInstanceData> StaticInstances : register(t1);
StructuredBuffer<uint> StaticVisibleIndices : register(t2);

// Shared between DEPTH_ONLY VS and Color VS so Early-Z and Deferred Color produce bit-identical dither masks.
void ComputeStaticDistanceAndTierFade(
	float3 instOriginWorld,
	float scale,
	out float outDistFade,
	out float outTierDither)
{
	const float3 instDv = instOriginWorld - StreamLODStereoMidpointPos();
	const float dist = max(sqrt(dot(instDv, instDv)), 1.0f);
	const bool isLandmark = (TierAvailFlags & 4u) != 0u;
	const float4 pixDist = isLandmark ? LandmarkPixelAndDist : StaticPixelAndDist;
	const float4 tierFade = isLandmark ? LandmarkTierFade : StaticTierFade;

	// 1. Smooth screen-space pixel-size ramp (fades objects cleanly over [minPx .. 1.65*minPx] instead of popping).
	float distFade = 1.0f;
	if (pixDist.x > 0.01f && pixDist.y > 0.0f && pixDist.z > 1.0f && BoundRadius > 0.0f) {
		const float projPx = (BoundRadius * scale / dist) * pixDist.z;
		const float pxT = saturate((projPx - pixDist.x) * pixDist.y);
		distFade *= pxT * pxT * (3.0f - 2.0f * pxT);
	}

	// 2. Smooth horizon distance dissolve over the final 8% of MaxRenderDistance (when finite).
	if (pixDist.w > 1.0f) {
		const float horizonBand = max(pixDist.w * 0.08f, 1024.0f);
		const float hT = saturate((pixDist.w - dist) / horizonBand);
		distFade *= hT * hT * (3.0f - 2.0f * hT);
	}
	outDistFade = distFade;

	// 3. Exact complementary Tier 0 <-> Tier 1 <-> Tier 2 cross-fade (+u outgoing, -(1-u) incoming, 0 outside).
	float tierDither = 0.0f;
	const bool hasMid = (TierAvailFlags & 1u) != 0u;
	const bool hasFar = (TierAvailFlags & 2u) != 0u;
	const float midDist = tierFade.x;
	const float midHalf = tierFade.y;
	const float farDist = tierFade.z;
	const float farHalf = tierFade.w;

	if (hasMid && midDist > 1.0f && midHalf > 1.0f && dist > (midDist - midHalf) && dist < (midDist + midHalf)) {
		const float linU = saturate((dist - (midDist - midHalf)) / (2.0f * midHalf));
		const float u = linU * linU * (3.0f - 2.0f * linU);
		if (TierIndex == 0u) {
			tierDither = u;
		} else if (TierIndex == 1u) {
			tierDither = -(1.0f - u);
		}
	} else if (hasFar && farDist > 1.0f && farHalf > 1.0f && dist > (farDist - farHalf) && dist < (farDist + farHalf)) {
		const float linU = saturate((dist - (farDist - farHalf)) / (2.0f * farHalf));
		const float u = linU * linU * (3.0f - 2.0f * linU);
		const uint lowerTier = hasMid ? 1u : 0u;
		if (TierIndex == lowerTier) {
			tierDither = u;
		} else if (TierIndex == 2u) {
			tierDither = -(1.0f - u);
		}
	}
	outTierDither = tierDither;
}

#	if defined(DEPTH_NULL_VS)

VS_OUTPUT main(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;

	const uint realIdx = StaticVisibleIndices[InstanceOffset + instanceID];
	const GpuStaticInstanceData inst = StaticInstances[realIdx];
	const PackedStaticVertex v = MeshVertices[BaseVertex + vertexID];

	const float scale = max(inst.posAndScale.w, 0.01f);
	float3 meshPos = v.position;
	[branch]
	if (abs(AnimPivotAndSpeed.w) > 1e-4f) {
		float s, c;
		sincos(CurrentTimer * AnimPivotAndSpeed.w, s, c);
		meshPos = AnimPivotAndSpeed.xyz + StreamLODSpinOffset(meshPos - AnimPivotAndSpeed.xyz, AnimAxisAndPad.xyz, s, c);
	}
	const float3 localPos = StreamLODRotateQuat(meshPos * scale, inst.rotQuat);
	const float3 absWorldPos = inst.posAndScale.xyz + localPos;
	const float4 worldPos = float4(absWorldPos - StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz, 1.0f);
	vsout.Position = mul(StreamLODCameraViewProj(StreamLODGetEyeIndex(RenderFlags)), worldPos);
	return vsout;
}

#	elif defined(DEPTH_ONLY)

VS_OUTPUT main(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;

	const uint realIdx = StaticVisibleIndices[InstanceOffset + instanceID];
	const GpuStaticInstanceData inst = StaticInstances[realIdx];
	const PackedStaticVertex v = MeshVertices[BaseVertex + vertexID];

	const float scale = max(inst.posAndScale.w, 0.01f);
	float3 meshPos = v.position;
	[branch]
	if (abs(AnimPivotAndSpeed.w) > 1e-4f) {
		float s, c;
		sincos(CurrentTimer * AnimPivotAndSpeed.w, s, c);
		meshPos = AnimPivotAndSpeed.xyz + StreamLODSpinOffset(meshPos - AnimPivotAndSpeed.xyz, AnimAxisAndPad.xyz, s, c);
	}
	const float3 localPos = StreamLODRotateQuat(meshPos * scale, inst.rotQuat);
	const float3 absWorldPos = inst.posAndScale.xyz + localPos;
	const float4 worldPos = float4(absWorldPos - StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz, 1.0f);

	vsout.Position = mul(StreamLODCameraViewProj(StreamLODGetEyeIndex(RenderFlags)), worldPos);
	vsout.TexCoord = UvMinAndRange.xy +
		float2((float)(v.packedUv & 0xFFFFu), (float)(v.packedUv >> 16u)) * (1.0f / 65535.0f) * UvMinAndRange.zw;

	const float fadeDuration = max(ImpostorTuning.z, 0.01f);
	const float cellFade = StreamLODLookupCellFade(
		StreamLODWorldToCell(inst.posAndScale.xy),
		ActiveGridOrigin,
		ActiveGridLength,
		CellFade);
	float distFade = 1.0f;
	float tierDither = 0.0f;
	ComputeStaticDistanceAndTierFade(inst.posAndScale.xyz, scale, distFade, tierDither);
	const float streamFadeIn =
		saturate(max(0.0f, CurrentTimer - ReadyTime) / fadeDuration) * inst.colorAndFade.w * cellFade * distFade;
	const float vtxAlpha = ((MaterialFlags & kMatFlagHasVertexAlpha) != 0u)
		? ((float)((v.packedColor >> 24u) & 0xFFu) * (1.0f / 255.0f))
		: 1.0f;
	vsout.FadeParams = float3(streamFadeIn, vtxAlpha, tierDither);
	return vsout;
}

#	else

float3 DecodeOctNormal(uint packed)
{
	const int sx = (int)(packed << 16u) >> 16;
	const int sy = (int)packed >> 16;
	const float2 f = clamp(float2((float)sx, (float)sy) * (1.0f / 32767.0f), -1.0f, 1.0f);
	float3 n = float3(f.x, f.y, 1.0f - abs(f.x) - abs(f.y));
	const float t = saturate(-n.z);
	n.x += (n.x >= 0.0f) ? -t : t;
	n.y += (n.y >= 0.0f) ? -t : t;
	return normalize(n);
}

float4 DecodeRgba8(uint packed)
{
	return float4(
		(float)(packed & 0xFFu),
		(float)((packed >> 8u) & 0xFFu),
		(float)((packed >> 16u) & 0xFFu),
		(float)((packed >> 24u) & 0xFFu)) * (1.0f / 255.0f);
}

float3 DebugCellColor(int2 cellCoord)
{
	uint h = (uint)(cellCoord.x * 73856093) ^ (uint)(cellCoord.y * 19349663);
	float r = 0.25f + 0.65f * ((h & 0xFFu) / 255.0f);
	float g = 0.25f + 0.65f * (((h >> 8u) & 0xFFu) / 255.0f);
	float b = 0.25f + 0.65f * (((h >> 16u) & 0xFFu) / 255.0f);
	return float3(r, g, b);
}

VS_OUTPUT main(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;

	const uint realIdx = StaticVisibleIndices[InstanceOffset + instanceID];
	const GpuStaticInstanceData inst = StaticInstances[realIdx];
	const PackedStaticVertex v = MeshVertices[BaseVertex + vertexID];

	const float scale = max(inst.posAndScale.w, 0.01f);
	const float4 q = inst.rotQuat;

	float3 meshPosNow = v.position;
	float3 meshPosPrev = v.position;
	float3 localNormal = DecodeOctNormal(v.packedNormal);
	[branch]
	if (abs(AnimPivotAndSpeed.w) > 1e-4f) {
		const float3 pivot = AnimPivotAndSpeed.xyz;
		const float3 axis = AnimAxisAndPad.xyz;
		const float3 rel = v.position - pivot;
		float sNow, cNow;
		sincos(CurrentTimer * AnimPivotAndSpeed.w, sNow, cNow);
		meshPosNow = pivot + StreamLODSpinOffset(rel, axis, sNow, cNow);
		localNormal = StreamLODSpinOffset(localNormal, axis, sNow, cNow);

		// Exact previous-frame rotation via PreviousTimer (TimingReserved.x) -> zero-ghosting TAA/DLSS motion vectors!
		float sPrev, cPrev;
		sincos(TimingReserved.x * AnimPivotAndSpeed.w, sPrev, cPrev);
		meshPosPrev = pivot + StreamLODSpinOffset(rel, axis, sPrev, cPrev);
	}

	const float3 localPos = StreamLODRotateQuat(meshPosNow * scale, q);
	const float3 prevLocalPos = StreamLODRotateQuat(meshPosPrev * scale, q);
	const float3 rawNormalWS = StreamLODRotateQuat(localNormal, q);
	const float3 normalWS = (dot(rawNormalWS, rawNormalWS) > 1e-6f)
		? normalize(rawNormalWS)
		: float3(0.0f, 0.0f, 1.0f);
	const float3 absWorldPos = inst.posAndScale.xyz + localPos;
	const float3 prevAbsWorldPos = inst.posAndScale.xyz + prevLocalPos;

	const float4 worldPos = float4(absWorldPos - StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz, 1.0f);
	const float4 prevWorldPos = float4(prevAbsWorldPos - StreamLODCameraPreviousPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz, 1.0f);

	vsout.Position = mul(StreamLODCameraViewProj(StreamLODGetEyeIndex(RenderFlags)), worldPos);
	vsout.WorldPosition = worldPos;
	vsout.PreviousWorldPosition = prevWorldPos;
	vsout.NormalWS = normalWS;
	vsout.TexCoord = UvMinAndRange.xy +
		float2((float)(v.packedUv & 0xFFFFu), (float)(v.packedUv >> 16u)) * (1.0f / 65535.0f) * UvMinAndRange.zw;

	const float4 vtxColor = DecodeRgba8(v.packedColor);
	const bool useVCol = (MaterialFlags & kMatFlagVertexColors) != 0u;
	float3 vcol = useVCol ? vtxColor.rgb : float3(1.0f, 1.0f, 1.0f);
	vcol *= inst.colorAndFade.rgb;
	if (FogFarColorAndDebug.w > 0.5f) {
		vcol = DebugCellColor(StreamLODWorldToCell(inst.posAndScale.xy));
	}
	const float snowVertexMask = useVCol ? saturate(vtxColor.a) : 1.0f;
	vsout.VertexColor = float4(saturate(vcol), snowVertexMask);

	const float fadeDuration = max(ImpostorTuning.z, 0.01f);
	const float cellFade = StreamLODLookupCellFade(
		StreamLODWorldToCell(inst.posAndScale.xy),
		ActiveGridOrigin,
		ActiveGridLength,
		CellFade);
	float distFade = 1.0f;
	float tierDither = 0.0f;
	ComputeStaticDistanceAndTierFade(inst.posAndScale.xyz, scale, distFade, tierDither);
	const float streamFadeIn =
		saturate(max(0.0f, CurrentTimer - ReadyTime) / fadeDuration) * inst.colorAndFade.w * cellFade * distFade;
	vsout.FadeParams = float2(streamFadeIn, tierDither);
	vsout.InstanceFlags = inst.meta.y;

#		if !defined(DEFERRED)
	// Match Lighting.hlsl vanilla distance fog formula (forward & water reflections only).
	float fogFactor = 0.0f;
	float3 fogColor = FogFarColorAndDebug.rgb;
	if (FogNearColorAndValid.w > 0.5f) {
		const float dist = length(worldPos.xyz);
		const float linRamp = saturate(dist * FogParam.y - FogParam.x);
		fogFactor = min(FogParam.w, pow(max(linRamp, 1e-6f), FogParam.z));
		if (linRamp <= 0.0f) {
			fogFactor = 0.0f;
		}
		fogColor = lerp(FogNearColorAndValid.rgb, FogFarColorAndDebug.rgb, fogFactor);
	}
	vsout.FogData = float4(fogColor, fogFactor);
#		endif

	return vsout;
}

#	endif // DEPTH_NULL_VS / DEPTH_ONLY / COLOR

#endif // VSHADER

#ifdef PSHADER

SamplerState AnisoWrapSampler : register(s0);
SamplerState LinearSampler : register(s1);
Texture2D<float4> TexDiffuse : register(t0);
Texture2D<float4> TexNormal : register(t1);
Texture2D<float4> TexRmaos : register(t2);
Texture2D<float4> TexGlow : register(t3);

#	if defined(DEPTH_ONLY)

void main(VS_OUTPUT input)
{
	// Compute screen-space UV gradients unconditionally before any discard/branch (0 FXC warnings).
	const float2 duv1 = ddx(input.TexCoord);
	const float2 duv2 = ddy(input.TexCoord);

	const bool alphaTest = (MaterialFlags & kMatFlagAlphaTest) != 0u;
	[branch]
	if (alphaTest) {
		float texAlpha = TexDiffuse.SampleGrad(AnisoWrapSampler, input.TexCoord, duv1, duv2).a;
		if ((MaterialFlags & kMatFlagHasVertexAlpha) != 0u) {
			texAlpha *= input.FadeParams.y;
		}
		if (texAlpha < AlphaTestThreshold) {
			discard;
		}
	}

	const float streamFadeIn = input.FadeParams.x;
	const float tierDither = input.FadeParams.z;
	if (streamFadeIn < 0.995f || abs(tierDither) > 0.001f) {
		const float noise = Random::InterleavedGradientNoise(input.Position.xy, DitherFrameCount);
		if (tierDither > 0.001f && noise < tierDither) {
			discard;
		} else if (tierDither < -0.001f && noise >= (1.0f + tierDither)) {
			discard;
		}
		if (streamFadeIn < 0.995f && streamFadeIn < noise) {
			discard;
		}
	}
}

#	else

#		if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#			undef IBL
#		endif

#		if defined(IBL)
#			include "IBL/IBL.hlsli"
#		endif

#		if !defined(SampColorSampler)
#			define SampColorSampler LinearSampler
#		endif

#		if defined(SNOW_COVER)
#			define BASIC_SNOW_COVER
#			include "SnowCover/SnowCover.hlsli"
#			define STREAMLOD_USE_SNOW_COVER 1
#		endif

#		include "StreamLOD/HostBridge.hlsli"

#		if defined(EXP_HEIGHT_FOG)
#			include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#		endif

#		include "Common/ShadowSampling.hlsli"

// Screen-space cotangent-frame normal perturbation (Schuler 2013) matching Skyrim's (+U, +V, +N)
// tangent-space normal maps with zero extra per-vertex tangent storage.
float3 PerturbNormalWS(float3 N, float3 dp1, float3 dp2, float2 duv1, float2 duv2, float3 mapN)
{
	const float3 dp2perp = cross(dp2, N);
	const float3 dp1perp = cross(N, dp1);
	const float3 T = dp2perp * duv1.x + dp1perp * duv2.x;
	const float3 B = dp2perp * duv1.y + dp1perp * duv2.y;

	const float maxSq = max(dot(T, T), dot(B, B));
	if (maxSq <= 1e-10f) {
		return N;
	}
	const float invScale = rsqrt(maxSq);
	const float3x3 tbn = float3x3(T * invScale, B * invScale, N);
	return StreamLODSafeNormalize(mul(mapN, tbn), N);
}

struct PS_OUTPUT
{
	float4 Diffuse : SV_Target0;
#		if defined(DEFERRED)
	float2 MotionVector : SV_Target1;
	float4 NormalRoughness : SV_Target2;
	float4 Albedo : SV_Target3;
	float4 Specular : SV_Target4;
	float4 Reflectance : SV_Target5;
	float4 Masks : SV_Target6;
	float4 Masks2 : SV_Target7;
#		endif
};

PS_OUTPUT main(VS_OUTPUT input, bool isFrontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;

	// Compute screen-space derivatives unconditionally BEFORE any discard or wave-uniform branch
	// so SampleGrad has 0 FXC gradient warnings while skipping unused Normal/RMAOS/Glow fetches.
	const float3 dp1 = ddx(input.WorldPosition.xyz);
	const float3 dp2 = ddy(input.WorldPosition.xyz);
	const float2 duv1 = ddx(input.TexCoord);
	const float2 duv2 = ddy(input.TexCoord);

	const float4 tex = TexDiffuse.SampleGrad(AnisoWrapSampler, input.TexCoord, duv1, duv2);

	const bool alphaTest = (MaterialFlags & kMatFlagAlphaTest) != 0u;
	if (alphaTest) {
		float alphaVal = tex.a;
		if ((MaterialFlags & kMatFlagHasVertexAlpha) != 0u) {
			alphaVal *= input.VertexColor.a;
		}
		if (alphaVal < AlphaTestThreshold) {
			discard;
		}
	}

	// Screen-door dither for stream fade-in, active-cell handoff, pixel-size ramp, and complementary tier cross-fade.
	// Bit-identical to DEPTH_ONLY pass for Early-Z parity.
	const float streamFadeIn = input.FadeParams.x;
	const float tierDither = input.FadeParams.y;
	if (streamFadeIn < 0.995f || abs(tierDither) > 0.001f) {
		const float noise = Random::InterleavedGradientNoise(input.Position.xy, DitherFrameCount);
		if (tierDither > 0.001f && noise < tierDither) {
			discard;
		} else if (tierDither < -0.001f && noise >= (1.0f + tierDither)) {
			discard;
		}
		if (streamFadeIn < 0.995f && streamFadeIn < noise) {
			discard;
		}
	}

	float3 geoNormalWS = (dot(input.NormalWS, input.NormalWS) > 1e-6f)
		? normalize(input.NormalWS)
		: float3(0.0f, 0.0f, 1.0f);
	if ((MaterialFlags & kMatFlagDoubleSided) != 0u && !isFrontFace) {
		geoNormalWS = -geoNormalWS;
	}
	float3 normalWS = geoNormalWS;

	const bool hasNormalMap = (MaterialFlags & kMatFlagHasNormalMap) != 0u &&
	                          (MaterialFlags & kMatFlagModelSpaceNorm) == 0u;
	float roughness = 0.85f;
	[branch]
	if (hasNormalMap) {
		const float4 normalSample = TexNormal.SampleGrad(AnisoWrapSampler, input.TexCoord, duv1, duv2);
		// Reconstruct tangent-space Z so both 2-channel BC5 and 3-channel BC1/BC3/BC7 normal maps work cleanly.
		const float2 nxy = normalSample.rg * 2.0f - 1.0f;
		const float nz = sqrt(saturate(1.0f - dot(nxy, nxy)));
		const float3 perturbed = PerturbNormalWS(geoNormalWS, dp1, dp2, duv1, duv2, float3(nxy, nz));
		if (dot(perturbed, perturbed) > 1e-6f) {
			const float3 cand = normalize(perturbed);
			// Guard against degenerate UV derivatives flipping normals behind the surface on distant roofs/ruins.
			normalWS = (dot(cand, geoNormalWS) > 0.05f) ? cand : geoNormalWS;
		}
		roughness = lerp(0.90f, 0.58f, saturate(normalSample.a));
	}

	float3 rawAlbedo = saturate(tex.rgb * ColorScale.rgb * input.VertexColor.rgb);

	float metallic = 0.0f;
	float ao = 1.0f;
	[branch]
	if (RoughnessParams.z > 0.5f) {
		const float4 rmaos = TexRmaos.SampleGrad(AnisoWrapSampler, input.TexCoord, duv1, duv2);
		roughness = saturate(rmaos.r * RoughnessParams.x + RoughnessParams.y);
		metallic = saturate(rmaos.g);
		ao = lerp(0.60f, 1.0f, saturate(rmaos.b));
	}

	// Directional snow mask for snowy Skyrim mountains, cliffs, rocks, and northern architecture.
	// Strictly requires genuinely upward-facing normals (matching MATO falloffBias ~ 0.6-0.7) so
	// vertical walls (normalWS.z <= 0.35) NEVER receive white snow even when STAT DNAM maxAngle is 80-120 deg!
	float snowMask = 0.0f;
	const bool hasDirSnow = ((MaterialFlags & kMatFlagDirectionalSnow) != 0u) ||
	                        ((input.InstanceFlags & kStaticInstFlagDirectionalSnow) != 0u);
	if (hasDirSnow && SnowTintAndStr.w > 0.001f) {
		const float snowCosThreshold = clamp(RoughnessParams.w, 0.58f, 0.95f);
		const float upward = saturate(normalWS.z);
		const float slopeFactor = upward * saturate(input.VertexColor.a);
		snowMask =
			smoothstep(snowCosThreshold - 0.10f, min(0.99f, snowCosThreshold + 0.15f), slopeFactor) *
			smoothstep(0.35f, 0.55f, upward) *
			SnowTintAndStr.w;
	}

	float3 objWorkingAlbedo = StreamLODHost::AlbedoToWorking(rawAlbedo);
#		if defined(LOD_BLENDING)
	objWorkingAlbedo = pow(max(abs(objWorkingAlbedo), float3(1e-5f, 1e-5f, 1e-5f)), max(SharedData::lodBlendingSettings.LODObjectGamma, 0.01f)) *
		SharedData::lodBlendingSettings.LODObjectBrightness;
#		endif
	float3 workingAlbedo = objWorkingAlbedo;

	const bool isFoliage = ((MaterialFlags & kMatFlagFoliage) != 0u) || alphaTest;
	const bool debugCellMode = (FogFarColorAndDebug.w > 0.5f);
	const float viewDist = length(input.WorldPosition.xyz);
	const float3 absWorldPos = input.WorldPosition.xyz + StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz;

	// M6 host parity: upgraded BDS / Simplicity of Snow projected snow + live SnowCover accumulation.
	if (!debugCellMode) {
		if (isFoliage && !hasDirSnow) {
			StreamLODHost::ApplyDistantTreeSnowCover(
				input.WorldPosition.xyz,
				normalWS,
				viewDist,
				workingAlbedo,
				roughness,
			StreamLODGetEyeIndex(RenderFlags));
		} else {
			const float appliedSnow = StreamLODHost::ApplyDistantStaticSnowCover(
				input.WorldPosition.xyz,
				absWorldPos,
				normalWS,
				viewDist,
				hasDirSnow,
				snowMask,
				workingAlbedo,
				normalWS,
				roughness,
				SnowTintAndStr.rgb);
			metallic = lerp(metallic, 0.0f, appliedSnow);
		}
	}

	workingAlbedo *= ao;
	float3 baseAlbedo = workingAlbedo * (1.0f - metallic * 0.75f);
	float3 f0 = lerp(ColorScale.www, workingAlbedo, metallic);

	// M6 host parity: open-sky weather rain wetness on roofs, cliffs, roads, bridges, and ruins.
	if (!debugCellMode && !isFoliage) {
		StreamLODHost::ApplyDistantWetness(
			input.WorldPosition.xyz,
			normalWS,
			viewDist,
			baseAlbedo,
			roughness,
			f0);
	}

	const float3 sunDir = StreamLODSafeNormalize(SharedData::DirLightDirection.xyz, float3(0.0f, 0.0f, 1.0f));
	const float ndotl = isFoliage
		? saturate((dot(normalWS, sunDir) + 0.25f) / 1.25f)
		: saturate(dot(normalWS, sunDir));
	const float worldShadow = ShadowSampling::GetWorldShadow(
		input.WorldPosition.xyz,
		StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz);

	const float3 dirLightColor = StreamLODHost::EvaluateDirectionalLightColor();
	float sunFogAtten = 1.0f;
#		if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		sunFogAtten = ExponentialHeightFog::GetSunlightFogAttenuation(
			input.WorldPosition.xyz,
			StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz);
	}
#		endif

	const float3 directLight = dirLightColor * ndotl * worldShadow * sunFogAtten;
	const float3 ambientLight = StreamLODHost::EvaluateAmbientColor(normalWS, input.WorldPosition.xyz);
	float3 litColor = (directLight + ambientLight) * baseAlbedo;

	// Lightweight GGX direct sunlight specular so metallic Dwemer domes and roofs catch sunlight naturally.
	const float3 viewDir = StreamLODSafeNormalize(-input.WorldPosition.xyz, float3(0.0f, 0.0f, 1.0f));
	const float3 halfVec = StreamLODSafeNormalize(sunDir + viewDir, normalWS);
	const float ndoth = saturate(dot(normalWS, halfVec));
	const float ndotv = max(dot(normalWS, viewDir), 0.001f);
	const float vdoth = saturate(dot(viewDir, halfVec));
	const float r2 = max(roughness * roughness, 0.04f);
	const float a2 = r2 * r2;
	const float dDenom = ndoth * ndoth * (a2 - 1.0f) + 1.0f;
	const float ggxD = a2 / (3.14159265f * max(dDenom * dDenom, 1e-5f));
	const float kSpec = ((roughness + 1.0f) * (roughness + 1.0f)) * 0.125f;
	const float ggxVis = 0.25f / max((ndotv * (1.0f - kSpec) + kSpec) * (ndotl * (1.0f - kSpec) + kSpec), 1e-5f);
	const float3 fresnel = f0 + (1.0f - f0) * pow(saturate(1.0f - vdoth), 5.0f);
	const float3 directSpecular = isFoliage
		? float3(0.0f, 0.0f, 0.0f)
		: StreamLODSanitizeColor(dirLightColor * worldShadow * sunFogAtten * (ggxD * ggxVis * ndotl) * fresnel);

	// Real opaque GlowMap / OwnEmit window & rune emissive lighting (wave-uniform branch skips TexGlow on ~97% of pixels).
	[branch]
	if (EmissiveColorAndMult.w > 0.0001f) {
		const bool hasGlowMap = (MaterialFlags & kMatFlagHasGlowMap) != 0u;
		float3 glowSample = float3(1.0f, 1.0f, 1.0f);
		[branch]
		if (hasGlowMap) {
			const float3 glowTex = TexGlow.SampleGrad(AnisoWrapSampler, input.TexCoord, duv1, duv2).rgb;
			glowSample = StreamLODHost::AlbedoToWorking(glowTex);
		}
		const float3 emitTint = StreamLODHost::AlbedoToWorking(saturate(EmissiveColorAndMult.rgb));
		float emitScale = min(EmissiveColorAndMult.w, 4.0f);
		if ((MaterialFlags & kMatFlagExternalEmittance) != 0u) {
			// External-emittance city windows brighten naturally at dusk/night and stay subtle in midday sun.
			const float sunLum = dot(dirLightColor, float3(0.2126f, 0.7152f, 0.0722f));
			const float nightFactor = saturate(1.0f - sunLum * 0.45f);
			emitScale *= lerp(0.20f, 1.0f, nightFactor);
		}
		litColor += glowSample * emitTint * emitScale;
	}

#		if !defined(DEFERRED)
	litColor += directSpecular;

	// Forward / water-reflection pass applies weather fog + Exponential Height Fog directly.
	// Deferred passes intentionally omit fog here (matching Lighting.hlsl) because the host's
	// post-deferred ViewAtmosphere / ISSAOComposite pass applies atmospheric fog once using depth.
	const float3 fogColor = StreamLODHost::FogColorToWorking(input.FogData.rgb);
	const float fogFactor = StreamLODHost::FogFactorToWorking(input.FogData.a);

#			if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		const bool inReflection = (RenderFlags & 2u) != 0u;
		const float4 screenPos = float4(
			input.Position.xy * FrameBuffer::DynamicResolutionParams2.xy,
			input.Position.z,
			1.0f);
		const float4 expFog = inReflection
			? ExponentialHeightFog::GetExponentialHeightFogNoVolumetric(
				input.WorldPosition.xyz, StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz, fogColor, screenPos)
			: ExponentialHeightFog::GetExponentialHeightFog(
				input.WorldPosition.xyz, StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz, fogColor, screenPos);

		if (!ExponentialHeightFog::ShouldDisableVanillaFog()) {
			litColor = lerp(litColor, fogColor, fogFactor);
		}
		litColor = lerp(litColor, expFog.rgb, expFog.w);
	} else {
		litColor = lerp(litColor, fogColor, fogFactor);
	}
#			else
	litColor = lerp(litColor, fogColor, fogFactor);
#			endif
#		endif

	psout.Diffuse = float4(StreamLODSanitizeColor(StreamLODHost::EncodeScene(StreamLODSanitizeColor(litColor))), 1.0f);

#		if defined(DEFERRED)
	psout.MotionVector = StreamLODSanitizeFloat2(MotionBlur::GetSSMotionVector(
		input.WorldPosition,
		input.PreviousWorldPosition));

	const float3 normalVS = StreamLODSafeNormalize(StreamLODWorldToView(normalWS, false, StreamLODGetEyeIndex(RenderFlags)), float3(0.0f, 0.0f, -1.0f));
	psout.NormalRoughness = float4(StreamLODSanitizeFloat2(GBuffer::EncodeNormal(normalVS)), saturate(1.0f - roughness), 1.0f);
	psout.Albedo = float4(StreamLODSanitizeColor(baseAlbedo), 1.0f);
	psout.Specular = float4(StreamLODSanitizeColor(StreamLODHost::EncodeScene(directSpecular)), 1.0f);
	psout.Reflectance = float4(StreamLODSanitizeColor(f0), 1.0f);

	const float3 ambientContribution = StreamLODSanitizeColor(ambientLight * baseAlbedo);
	const float masksZ = StreamLODSanitizeScalar(Color::RGBToYCoCg(ambientContribution).x, 0.0f);
	psout.Masks = float4(0.0f, 0.0f, masksZ, 1.0f);
	psout.Masks2 = float4(0.0f, 0.0f, 0.0f, 1.0f);
#		endif

	return psout;
}

#	endif // DEPTH_ONLY

#endif // PSHADER
