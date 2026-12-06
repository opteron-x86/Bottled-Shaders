// ============================================================================
// StreamLOD Milestone 1a — 360-Degree Octahedral Tree Impostor Renderer
// ----------------------------------------------------------------------------
// Renders ALL visible distant forests across an entire Skyrim worldspace in
// ONE DrawIndexedInstancedIndirect call:
//   - Blends the 3 nearest upper-hemisphere octahedral views from Texture2DArray
//   - Applies depth-map parallax UV correction + per-pixel SV_Depth intersection
//   - Smooth screen-door dither fade-in when newly baked slices become resident
//   - Full Linear Lighting (ENABLE_LL), Effects11, TruePBR, Terrain Shadows,
//     Cloud Shadows, IBL, Skylighting/SSGI (Deferred G-Buffer), Weather Fog,
//     Exponential Height Fog, zero-ghosting Motion Vectors, and Water Reflections.
// ============================================================================

#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "StreamLOD/Common.hlsli"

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
	float4 CrossFadeParams;      // x = fadeStart, y = invFadeWidth (0 if disabled), z = fadeEnd, w = unused
	float CurrentTimer;
	uint DitherFrameCount;
	float2 TimingReserved;
};

// Byte-for-byte match with `StreamLOD::CellFadeCB` (256 bytes).
cbuffer CellFadeParams : register(b2)
{
	float4 CellFade[16];
};

struct VS_OUTPUT
{
	float4 Position : SV_POSITION0;
	float3 CardWorldPos : POSITION1;        // Camera-relative interpolated point on billboard card (current frame)
	float3 PrevCardWorldPos : POSITION2;    // Camera-relative interpolated point on billboard card (previous frame)
	float3 CardPosOS : TEXCOORD0;           // Unit-sphere object-space point on billboard card (zenith-consistent)
	float4 ViewDirAndRadius : TEXCOORD1;    // xyz = object-space view dir (tree->cam), w = worldRadius
	float4 WorldViewAndRotZ : TEXCOORD2;    // xyz = world-space view dir (tree->cam), w = instance rotZ
	float4 FogData : TEXCOORD3;             // rgb = raw weather fog color, a = raw fog factor
	float4 TintAndFade : COLOR0;            // rgb = instance/debug tint, w = dither fade-in [0..1]
	nointerpolation uint4 MetaPacked : TEXCOORD4; // x = sliceIndex, y = gridDim, z = metaFlags, w = unused
	float CrossFadeT : TEXCOORD5;           // Complementary cross-fade factor [0..1] (1 = full impostor)
};

#ifdef VSHADER

StructuredBuffer<GpuInstanceData> Instances : register(t0);
StructuredBuffer<uint> VisibleIndices : register(t1);
StructuredBuffer<GpuImpostorModelMeta> ModelMeta : register(t2);
StructuredBuffer<GpuTree3DModelBucket> Tree3DBuckets : register(t3);

static const float2 kQuadCorners[4] = {
	float2(-1.0f, -1.0f),
	float2( 1.0f, -1.0f),
	float2(-1.0f,  1.0f),
	float2( 1.0f,  1.0f)
};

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

	const uint realIdx = VisibleIndices[instanceID];
	const GpuInstanceData inst = Instances[realIdx];
	const uint modelIdx = asuint(inst.rotRadiusIdxFlg.z);
	const GpuImpostorModelMeta meta = ModelMeta[modelIdx];

	const float scale = max(inst.posAndScale.w, 0.01f);
	const float rotZ = inst.rotRadiusIdxFlg.x;
	const float worldRadius = max(meta.boundCenterAndRadius.w * scale, 1.0f);

	const float3 absCenter =
		inst.posAndScale.xyz + StreamLODRotateZ(meta.boundCenterAndRadius.xyz * scale, rotZ);

	const float3 centerCamRel = absCenter - StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz;
	const float3 prevCenterCamRel = absCenter - StreamLODCameraPreviousPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz;

	// Direction pointing from tree framing sphere center toward camera.
	const float3 viewDirWS = normalize(-centerCamRel);
	float3 quadRightWS;
	float3 quadUpWS;
	StreamLODBuildImpostorBasis(viewDirWS, quadRightWS, quadUpWS);

	const float2 corner = kQuadCorners[vertexID & 3u];
	const float3 unitCardOffsetWS = quadRightWS * corner.x + quadUpWS * corner.y;
	const float3 cardWorldPos = centerCamRel + unitCardOffsetWS * worldRadius;
	const float3 prevCardWorldPos = prevCenterCamRel + unitCardOffsetWS * worldRadius;

	vsout.Position = mul(StreamLODCameraViewProj(StreamLODGetEyeIndex(RenderFlags)), float4(cardWorldPos, 1.0f));
	vsout.CardWorldPos = cardWorldPos;
	vsout.PrevCardWorldPos = prevCardWorldPos;
	// Rotating the exact world-space unit card offset by -rotZ keeps CardPosOS 100% consistent
	// with the quad basis even directly overhead at the zenith pole.
	vsout.CardPosOS = StreamLODRotateZ(unitCardOffsetWS, -rotZ);

	const float3 viewDirOS = normalize(StreamLODRotateZ(viewDirWS, -rotZ));
	vsout.ViewDirAndRadius = float4(viewDirOS, worldRadius);
	vsout.WorldViewAndRotZ = float4(viewDirWS, rotZ);

	// Smooth fade-in when newly baked tree impostor slice becomes resident + active-cell fade-out.
	const float fadeDuration = max(ImpostorTuning.z, 0.01f);
	const float age = max(0.0f, CurrentTimer - meta.readyTime);
	const float fadeIn = saturate(age / fadeDuration);
	const float cellFade = StreamLODLookupCellFade(
		StreamLODWorldToCell(inst.posAndScale.xy),
		ActiveGridOrigin,
		ActiveGridLength,
		CellFade);

	float3 tint = inst.colorAndFade.rgb;
	if (FogFarColorAndDebug.w > 0.5f) {
		tint = DebugCellColor(StreamLODWorldToCell(inst.posAndScale.xy));
	}
	vsout.TintAndFade = float4(tint, fadeIn * inst.colorAndFade.w * cellFade);
	vsout.MetaPacked = uint4(meta.sliceIndex, meta.gridDim, meta.flags, 0u);

	const float centerDist = length(centerCamRel);
	float crossFadeT = 1.0f;
	if (CrossFadeParams.y > 0.0f) {
		const GpuTree3DModelBucket bucket = Tree3DBuckets[modelIdx];
		if (bucket.bucketIndex != STREAMLOD_INVALID_BUCKET) {
			const float rawCrossFade = saturate((centerDist - CrossFadeParams.x) * CrossFadeParams.y);
			crossFadeT = rawCrossFade * rawCrossFade * (3.0f - 2.0f * rawCrossFade);
		}
	}
	vsout.CrossFadeT = crossFadeT;

	// Vanilla weather distance fog evaluated at tree center.
	float fogFactor = 0.0f;
	float3 fogColor = FogFarColorAndDebug.rgb;
	if (FogNearColorAndValid.w > 0.5f) {
		const float linRamp = saturate(centerDist * FogParam.y - FogParam.x);
		fogFactor = min(FogParam.w, pow(max(linRamp, 1e-6f), FogParam.z));
		if (linRamp <= 0.0f) {
			fogFactor = 0.0f;
		}
		fogColor = lerp(FogNearColorAndValid.rgb, FogFarColorAndDebug.rgb, fogFactor);
	}
	vsout.FogData = float4(fogColor, fogFactor);

	return vsout;
}

#endif // VSHADER

#ifdef PSHADER

SamplerState LinearSampler : register(s0);
Texture2DArray<float4> TexAlbedoArray : register(t0);
Texture2DArray<float4> TexNormalRoughArray : register(t1);
Texture2DArray<float> TexDepthArray : register(t2);

#	if defined(DEPTH_ONLY)

void SampleOctahedralDepthOnly(
	uint sliceIndex,
	uint gridDim,
	uint cellX,
	uint cellY,
	float3 cardPosOS,
	float3 liveViewDirOS,
	float parallaxStrength,
	float halfTexel,
	float mipLevel,
	out float outAlpha,
	out float outDepth01)
{
	const float3 cellFwdOS = StreamLODHemiOctahedralGridDir(cellX, cellY, gridDim);
	float3 cellRightOS;
	float3 cellUpOS;
	StreamLODBuildImpostorBasis(cellFwdOS, cellRightOS, cellUpOS);

	float2 localUv = float2(
		dot(cardPosOS, cellRightOS) * 0.5f + 0.5f,
		0.5f - dot(cardPosOS, cellUpOS) * 0.5f);

	const float invGrid = 1.0f / (float)gridDim;
	const float2 tileMin = float2((float)cellX, (float)cellY) * invGrid + halfTexel;
	const float2 tileMax = float2((float)(cellX + 1u), (float)(cellY + 1u)) * invGrid - halfTexel;

	float2 uv0 = clamp((float2((float)cellX, (float)cellY) + saturate(localUv)) * invGrid, tileMin, tileMax);
	float d0 = TexDepthArray.SampleLevel(LinearSampler, float3(uv0, (float)sliceIndex), mipLevel);

	const float depthFromPlane = (d0 - 0.5f) * 2.0f;
	const float3 viewDelta = liveViewDirOS - cellFwdOS;
	float2 parallaxUv = float2(
		dot(viewDelta, cellRightOS),
		-dot(viewDelta, cellUpOS)) * (depthFromPlane * 0.5f * parallaxStrength);

	float2 uvFinal = clamp((float2((float)cellX, (float)cellY) + saturate(localUv + parallaxUv)) * invGrid, tileMin, tileMax);

	outAlpha = TexAlbedoArray.SampleLevel(LinearSampler, float3(uvFinal, (float)sliceIndex), mipLevel).a;
	outDepth01 = TexDepthArray.SampleLevel(LinearSampler, float3(uvFinal, (float)sliceIndex), mipLevel);
}

float main(VS_OUTPUT input) : SV_Depth
{
	const uint sliceIndex = input.MetaPacked.x;
	const uint gridDim = max(input.MetaPacked.y, 1u);
	const float sheetRes = max(ImpostorTuning.w, 64.0f);

	const float cellTexels = sheetRes / (float)gridDim;
	const float maxSafeMip = max(0.0f, floor(log2(max(cellTexels * 0.25f, 1.0f))));
	const float dCardX = length(ddx(input.CardPosOS)) * (0.5f * cellTexels);
	const float dCardY = length(ddy(input.CardPosOS)) * (0.5f * cellTexels);
	const float mipLevel = clamp(log2(max(max(dCardX, dCardY), 1e-4f)) + SharedData::MipBias, 0.0f, maxSafeMip);
	const float halfTexel = min((0.5f * exp2(mipLevel)) / sheetRes, 0.45f / (float)gridDim);

	if (input.TintAndFade.w < 0.995f || input.CrossFadeT < 0.999f) {
		const float noise = Random::InterleavedGradientNoise(input.Position.xy, DitherFrameCount);
		if (input.CrossFadeT < 0.999f && noise >= input.CrossFadeT) {
			discard;
		}
		if (input.TintAndFade.w < 0.995f && input.TintAndFade.w < noise) {
			discard;
		}
	}

	const float3 viewDirOS = StreamLODSafeNormalize(input.ViewDirAndRadius.xyz, float3(0.0f, 1.0f, 0.0f));
	const float3 viewDirWS = StreamLODSafeNormalize(input.WorldViewAndRotZ.xyz, float3(0.0f, 1.0f, 0.0f));
	const float worldRadius = input.ViewDirAndRadius.w;
	const float3 cardPosOS = input.CardPosOS;

	uint3 cellX;
	uint3 cellY;
	float3 weights;
	StreamLODSampleHemiOctahedralGrid(viewDirOS, gridDim, cellX, cellY, weights);

	const float parallaxStrength = ImpostorTuning.y;

	float accumAlpha = 0.0f;
	float accumDepth01 = 0.0f;
	float colorWeightSum = 0.0f;

	[unroll]
	for (uint k = 0u; k < 3u; ++k) {
		const float w = weights[k];
		if (w > 1e-4f) {
			float al;
			float dp;
			SampleOctahedralDepthOnly(
				sliceIndex, gridDim, cellX[k], cellY[k],
				cardPosOS, viewDirOS, parallaxStrength, halfTexel, mipLevel,
				al, dp);

			accumAlpha += al * w;
			const float cw = w * max(al, 1e-3f);
			accumDepth01 += dp * cw;
			colorWeightSum += cw;
		}
	}

	const float alphaCutoff = max(ImpostorTuning.x, 0.05f);
	if (accumAlpha < alphaCutoff) {
		discard;
	}

	const float depth01 = saturate(accumDepth01 / max(colorWeightSum, 1e-4f));
	const float signedOffset = (depth01 * 2.0f - 1.0f) * worldRadius;
	const float3 pixelWorldPos = input.CardWorldPos + viewDirWS * signedOffset;
	const float4 pixelClip = mul(StreamLODCameraViewProj(StreamLODGetEyeIndex(RenderFlags)), float4(pixelWorldPos, 1.0f));
	return saturate(pixelClip.z / max(pixelClip.w, 1e-4f));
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
	float Depth : SV_Depth;
};

void SampleOctahedralView(
	uint sliceIndex,
	uint gridDim,
	uint cellX,
	uint cellY,
	float3 cardPosOS,
	float3 liveViewDirOS,
	float parallaxStrength,
	float halfTexel,
	float mipLevel,
	out float4 outAlbedoAlpha,
	out float4 outNormalRough,
	out float outDepth01)
{
	const float3 cellFwdOS = StreamLODHemiOctahedralGridDir(cellX, cellY, gridDim);
	float3 cellRightOS;
	float3 cellUpOS;
	StreamLODBuildImpostorBasis(cellFwdOS, cellRightOS, cellUpOS);

	// Project current card point onto this baked view's orthographic plane [-1, 1] -> [0, 1].
	float2 localUv = float2(
		dot(cardPosOS, cellRightOS) * 0.5f + 0.5f,
		0.5f - dot(cardPosOS, cellUpOS) * 0.5f);

	const float invGrid = 1.0f / (float)gridDim;
	const float2 tileMin = float2((float)cellX, (float)cellY) * invGrid + halfTexel;
	const float2 tileMax = float2((float)(cellX + 1u), (float)(cellY + 1u)) * invGrid - halfTexel;

	float2 uv0 = clamp((float2((float)cellX, (float)cellY) + saturate(localUv)) * invGrid, tileMin, tileMax);
	float d0 = TexDepthArray.SampleLevel(LinearSampler, float3(uv0, (float)sliceIndex), mipLevel);

	// 1-step ray parallax offset using stored sphere depth offset so adjacent views align seamlessly.
	const float depthFromPlane = (d0 - 0.5f) * 2.0f; // [-1, 1] along cellFwdOS
	const float3 viewDelta = liveViewDirOS - cellFwdOS;
	float2 parallaxUv = float2(
		dot(viewDelta, cellRightOS),
		-dot(viewDelta, cellUpOS)) * (depthFromPlane * 0.5f * parallaxStrength);

	float2 uvFinal = clamp((float2((float)cellX, (float)cellY) + saturate(localUv + parallaxUv)) * invGrid, tileMin, tileMax);

	outAlbedoAlpha = TexAlbedoArray.SampleLevel(LinearSampler, float3(uvFinal, (float)sliceIndex), mipLevel);
	outNormalRough = TexNormalRoughArray.SampleLevel(LinearSampler, float3(uvFinal, (float)sliceIndex), mipLevel);
	outDepth01 = TexDepthArray.SampleLevel(LinearSampler, float3(uvFinal, (float)sliceIndex), mipLevel);
}

PS_OUTPUT main(VS_OUTPUT input)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;

	const uint sliceIndex = input.MetaPacked.x;
	const uint gridDim = max(input.MetaPacked.y, 1u);
	const float sheetRes = max(ImpostorTuning.w, 64.0f);

	// Compute continuous mip level from CardPosOS derivatives before any conditional discard:
	// avoids both FXC gradient-in-flow-control warnings and 2x2-quad mip-drop seams at view boundaries.
	// Clamp mipLevel so each octahedral cell stays >= 4x4 texels (1 dedicated BC3 block) and scale
	// halfTexel by exp2(mipLevel) so distant trees never bleed across adjacent octahedral views.
	const float cellTexels = sheetRes / (float)gridDim;
	const float maxSafeMip = max(0.0f, floor(log2(max(cellTexels * 0.25f, 1.0f))));
	const float dCardX = length(ddx(input.CardPosOS)) * (0.5f * cellTexels);
	const float dCardY = length(ddy(input.CardPosOS)) * (0.5f * cellTexels);
	const float mipLevel = clamp(log2(max(max(dCardX, dCardY), 1e-4f)) + SharedData::MipBias, 0.0f, maxSafeMip);
	const float halfTexel = min((0.5f * exp2(mipLevel)) / sheetRes, 0.45f / (float)gridDim);

	// Screen-door dither fade-in for newly streamed/baked slices, active-cell fade-out,
	// and complementary 3D <-> impostor cross-fade.
	if (input.TintAndFade.w < 0.995f || input.CrossFadeT < 0.999f) {
		const float noise = Random::InterleavedGradientNoise(input.Position.xy, DitherFrameCount);
		if (input.CrossFadeT < 0.999f && noise >= input.CrossFadeT) {
			discard;
		}
		if (input.TintAndFade.w < 0.995f && input.TintAndFade.w < noise) {
			discard;
		}
	}

	const float3 viewDirOS = StreamLODSafeNormalize(input.ViewDirAndRadius.xyz, float3(0.0f, 1.0f, 0.0f));
	const float3 viewDirWS = StreamLODSafeNormalize(input.WorldViewAndRotZ.xyz, float3(0.0f, 1.0f, 0.0f));
	const float rotZ = input.WorldViewAndRotZ.w;
	const float worldRadius = input.ViewDirAndRadius.w;

	// Object-space unit-sphere coordinates on the camera-facing impostor card (from VS).
	const float3 cardPosOS = input.CardPosOS;

	uint3 cellX;
	uint3 cellY;
	float3 weights;
	StreamLODSampleHemiOctahedralGrid(viewDirOS, gridDim, cellX, cellY, weights);

	const float parallaxStrength = ImpostorTuning.y;

	float3 accumAlbedo = 0.0f;
	float accumAlpha = 0.0f;
	float3 accumNormalOS = 0.0f;
	float accumRoughness = 0.0f;
	float accumDepth01 = 0.0f;
	float colorWeightSum = 0.0f;

	[unroll]
	for (uint k = 0u; k < 3u; ++k) {
		const float w = weights[k];
		if (w > 1e-4f) {
			float4 al;
			float4 nr;
			float dp;
			SampleOctahedralView(
				sliceIndex, gridDim, cellX[k], cellY[k],
				cardPosOS, viewDirOS, parallaxStrength, halfTexel, mipLevel,
				al, nr, dp);

			accumAlpha += al.a * w;
			const float cw = w * max(al.a, 1e-3f);
			accumAlbedo += al.rgb * cw;
			accumNormalOS += (nr.rgb * 2.0f - 1.0f) * cw;
			accumRoughness += nr.a * cw;
			accumDepth01 += dp * cw;
			colorWeightSum += cw;
		}
	}

	const float alphaCutoff = max(ImpostorTuning.x, 0.05f);
	if (accumAlpha < alphaCutoff) {
		discard;
	}

	const float invCw = 1.0f / max(colorWeightSum, 1e-4f);
	const float3 rawAlbedo = saturate((accumAlbedo * invCw) * input.TintAndFade.rgb);
	const float3 rawNormalOS = accumNormalOS * invCw;
	const float3 normalOS = (dot(rawNormalOS, rawNormalOS) > 1e-6f)
		? normalize(rawNormalOS)
		: float3(0.0f, 0.0f, 1.0f);
	float roughness = saturate(accumRoughness * invCw);
	const float depth01 = saturate(accumDepth01 * invCw);

	// Reconstruct true 3D surface position along view ray inside the framing sphere.
	const float signedOffset = (depth01 * 2.0f - 1.0f) * worldRadius;
	const float3 pixelWorldPos = input.CardWorldPos + viewDirWS * signedOffset;
	const float3 pixelPrevWorldPos = input.PrevCardWorldPos + viewDirWS * signedOffset;

	const float4 pixelClip = mul(StreamLODCameraViewProj(StreamLODGetEyeIndex(RenderFlags)), float4(pixelWorldPos, 1.0f));
	psout.Depth = saturate(pixelClip.z / max(pixelClip.w, 1e-4f));

	const float3 normalWS = StreamLODSafeNormalize(StreamLODRotateZ(normalOS, rotZ), float3(0.0f, 0.0f, 1.0f));
	float3 baseAlbedo = StreamLODHost::AlbedoToWorking(rawAlbedo);

	// M6 host parity: seasonal foliage tint & SnowCover canopy accumulation matching Tree3D & DistantTree.hlsl.
	if (FogFarColorAndDebug.w <= 0.5f) {
		const float viewDist = length(pixelWorldPos);
		StreamLODHost::ApplyDistantTreeSnowCover(
			pixelWorldPos,
			normalWS,
			viewDist,
			baseAlbedo,
			roughness,
			StreamLODGetEyeIndex(RenderFlags));
	}

	// Soft wrapped Lambert for foliage canopies + TerrainShadows / CloudShadows.
	const float3 sunDir = StreamLODSafeNormalize(SharedData::DirLightDirection.xyz, float3(0.0f, 0.0f, 1.0f));
	const float ndotl = saturate((dot(normalWS, sunDir) + 0.25f) / 1.25f);
	const float worldShadow = ShadowSampling::GetWorldShadow(
		pixelWorldPos,
		StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz);

	float3 directLight = StreamLODHost::EvaluateDirectionalLightColor() * ndotl * worldShadow;

#		if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		directLight *= ExponentialHeightFog::GetSunlightFogAttenuation(
			pixelWorldPos,
			StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz);
	}
#		endif

	const float3 ambientLight = StreamLODHost::EvaluateAmbientColor(normalWS, pixelWorldPos);
	float3 litColor = (directLight + ambientLight) * baseAlbedo;

#		if !defined(DEFERRED)
	// Forward / water-reflection pass applies weather fog + Exponential Height Fog directly.
	// Deferred passes intentionally omit fog here (matching Lighting.hlsl) so ViewAtmosphere /
	// ISSAOComposite applies atmospheric fog once post-deferred without double-fogging.
	const float3 fogColor = StreamLODHost::FogColorToWorking(input.FogData.rgb);
	const float fogFactor = StreamLODHost::FogFactorToWorking(input.FogData.a);

#			if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		const bool inReflection = (RenderFlags & 2u) != 0u;
		const float4 screenPos = float4(
			input.Position.xy * FrameBuffer::DynamicResolutionParams2.xy,
			psout.Depth,
			1.0f);
		const float4 expFog = inReflection
			? ExponentialHeightFog::GetExponentialHeightFogNoVolumetric(
				pixelWorldPos, StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz, fogColor, screenPos)
			: ExponentialHeightFog::GetExponentialHeightFog(
				pixelWorldPos, StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz, fogColor, screenPos);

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
		float4(pixelWorldPos, 1.0f),
		float4(pixelPrevWorldPos, 1.0f)));

	const float3 normalVS = StreamLODSafeNormalize(StreamLODWorldToView(normalWS, false, StreamLODGetEyeIndex(RenderFlags)), float3(0.0f, 0.0f, -1.0f));
	psout.NormalRoughness = float4(StreamLODSanitizeFloat2(GBuffer::EncodeNormal(normalVS)), saturate(1.0f - roughness), 1.0f);
	psout.Albedo = float4(StreamLODSanitizeColor(baseAlbedo), 1.0f);
	psout.Specular = float4(0.0f, 0.0f, 0.0f, 1.0f);
	psout.Reflectance = float4(0.0f, 0.0f, 0.0f, 1.0f);

	const float3 ambientContribution = StreamLODSanitizeColor(ambientLight * baseAlbedo);
	const float masksZ = StreamLODSanitizeScalar(Color::RGBToYCoCg(ambientContribution).x, 0.0f);
	psout.Masks = float4(0.0f, 0.0f, masksZ, 1.0f);
	psout.Masks2 = float4(0.0f, 0.0f, 0.0f, 1.0f);
#		endif

	return psout;
}

#	endif // DEPTH_ONLY

#endif // PSHADER
