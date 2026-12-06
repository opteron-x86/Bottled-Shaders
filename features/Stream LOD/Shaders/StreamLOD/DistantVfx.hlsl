// ============================================================================
// StreamLOD Milestone 5B — Distant VFX Streaming Pass (Waterfalls, Fire, Smoke)
// ----------------------------------------------------------------------------
// Renders qualified distant BSEffectShaderProperty / alpha-blended VFX meshes
// (fxwaterfall*, fxrapids*, fxfire*, fxsmoke*, fxsteamcrack*, vvardenfellplume*)
// with:
//   - GPU UV scrolling from NIF BSEffectShaderPropertyFloatController (+ rules)
//   - Authentic Skyrim Greyscale-to-Palette color & alpha gradient lookup
//   - Scene lighting influence (lit waterfalls/smoke darken at night; unlit fire glows!)
//   - Smooth active 5x5 cell handoff fade + live EnableParent/disabled culling
//   - Weather distance fog + Exponential Height Fog + Pre-Exposure encoding
//   - Depth-tested against opaque world + water (no depth write), alpha & additive buckets
// ============================================================================

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "StreamLOD/Common.hlsli"

// Byte-for-byte match with `streamlod::adapter::DistantVfxVertex` (28 bytes).
struct DistantVfxVertex
{
	float3 position;
	uint packedNormal; // Octahedral snorm16x2
	float2 uv;
	uint packedColor;  // RGBA8_UNORM
};

// Byte-for-byte match with `streamlod::GpuStaticInstanceData` (64 bytes, 16-byte aligned).
struct GpuVfxInstanceData
{
	float4 posAndScale;  // xyz = abs world pos, w = uniform scale
	float4 rotQuat;      // xyzw = unit quaternion matching NiMatrix3::SetEulerAnglesXYZ
	uint4 meta;          // x = modelIndex, y = flags, z = asuint(cellX), w = asuint(cellY)
	float4 colorAndFade; // rgb = tint, w = fadeParam
};

// Byte-for-byte match with `StreamLOD::RenderParamsCB` (112 bytes).
cbuffer RenderParams : register(b0)
{
	float4 FogNearColorAndValid;
	float4 FogFarColorAndDebug;
	float4 FogParam;
	int2 ActiveGridOrigin;
	uint ActiveGridLength;
	uint RenderFlags;
	float4 ImpostorTuning;
	float4 CrossFadeParams;
	float CurrentTimer;
	uint DitherFrameCount;
	float2 TimingReserved;
};

// Byte-for-byte match with `streamlod::adapter::DistantVfxDrawCB` (96 bytes).
cbuffer DistantVfxDrawParams : register(b1)
{
	uint FirstInstance;
	uint MaterialFlags;
	uint ActiveMaskLo;
	uint ActiveMaskHi;

	float4 BaseColor;            // rgba = BSEffectShaderProperty baseColor (sRGB)
	float4 ScrollAndParams;      // xy = uvScrollSpeed (UV/s), z = baseColorScale, w = lightingInfluence [0..1]
	float4 RangeAndFade;         // x = maxDistance, y = minDistance, z = readyTime, w = globalAlphaScale
	float4 FalloffData;          // x = startAngle, y = stopAngle, z = startOpacity, w = stopOpacity
	uint3 CullFlags;             // x = bit0 activeGrid, bit1 checkVis, bit2 reverseZ
	float AlphaTestThreshold;    // NiAlphaProperty alpha-test threshold [0..1]
};

// Byte-for-byte match with `StreamLOD::CellFadeCB` (256 bytes).
cbuffer CellFadeParams : register(b2)
{
	float4 CellFade[16];
};

static const uint kVfxFlagVertexColors     = 1u << 0;
static const uint kVfxFlagDoubleSided      = 1u << 1;
static const uint kVfxFlagAdditive         = 1u << 2;
static const uint kVfxFlagGreyscaleColor   = 1u << 3;
static const uint kVfxFlagGreyscaleAlpha   = 1u << 4;
static const uint kVfxFlagHasGreyscaleTex  = 1u << 5;
static const uint kVfxFlagAlphaTest        = 1u << 6;
static const uint kVfxFlagWaterSurface     = 1u << 7;
static const uint kVfxFlagUseFalloff       = 1u << 8;
static const uint kVfxFlagPureAdditive     = 1u << 9;

static const uint kVfxCullActiveGrid = 1u << 0;
static const uint kVfxCullCheckVis   = 1u << 1;

float3 StreamLODVfxRotateQuat(float3 v, float4 q)
{
	const float3 t = 2.0f * cross(q.xyz, v);
	return v + q.w * t + cross(q.xyz, t);
}

float3 DecodeVfxOctNormal(uint packed)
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

float4 DecodeVfxRgba8(uint packed)
{
	return float4(
		(float)(packed & 0xFFu),
		(float)((packed >> 8u) & 0xFFu),
		(float)((packed >> 16u) & 0xFFu),
		(float)((packed >> 24u) & 0xFFu)) * (1.0f / 255.0f);
}

struct VS_OUTPUT
{
	float4 Position : SV_POSITION0;
	float2 TexCoord : TEXCOORD0;
	float4 VertexColor : COLOR0;
	float4 WorldAndFade : TEXCOORD1; // xyz = cam-relative pos, w = effective fade [0..1]
	float4 FogData : TEXCOORD2;      // rgb = raw fog color, a = raw fog factor
	float3 AbsWorldAndFalloff : TEXCOORD3; // xy = exact world XY for active-cell clip, z = Fresnel falloff [0..1]
};

#ifdef VSHADER

StructuredBuffer<DistantVfxVertex> VfxVertices : register(t0);
StructuredBuffer<GpuVfxInstanceData> VfxInstances : register(t1);
StructuredBuffer<uint> VfxVisibilityBits : register(t2);

VS_OUTPUT main(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	vsout.Position = float4(0.0f, 0.0f, 0.0f, 0.0f);

	const uint instIdx = FirstInstance + instanceID;
	const GpuVfxInstanceData inst = VfxInstances[instIdx];

	// 1. Live EnableParent / standalone persistent disabled check
	if ((CullFlags.x & kVfxCullCheckVis) != 0u &&
		(inst.meta.y & STREAMLOD_INST_HAS_ENABLE_PARENT) != 0u) {
		if (!StreamLODIsBitSet(VfxVisibilityBits, instIdx)) {
			return vsout;
		}
	}

	// 2. Active 5x5 cell handoff fade + hard attached-cell cull
	const int2 cellCoord = int2(asint(inst.meta.z), asint(inst.meta.w));
	float cellFade = 1.0f;
	if ((CullFlags.x & kVfxCullActiveGrid) != 0u) {
		cellFade = StreamLODLookupCellFade(cellCoord, ActiveGridOrigin, ActiveGridLength, CellFade);
		if (cellFade <= 0.005f) {
			return vsout;
		}
		if (StreamLODIsCellAttached(cellCoord, ActiveGridOrigin, ActiveGridLength, uint2(ActiveMaskLo, ActiveMaskHi)) &&
			cellFade <= 0.01f) {
			return vsout;
		}
	}

	// 3. Distance range & smooth near/far fades
	// Flat horizontal river rapids/foam (kVfxFlagWaterSurface) extend up to 2800u across water surfaces,
	// so keep them cleanly beyond the active 5x5 live river ring while letting distant waterfalls stay closer.
	const bool isWaterSurface = (MaterialFlags & kVfxFlagWaterSurface) != 0u;
	const float3 instCamRel = inst.posAndScale.xyz - StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz;
	const float distSq = dot(instCamRel, instCamRel);
	const float maxDist = RangeAndFade.x;
	const float minDist = isWaterSurface ? max(RangeAndFade.y, 8192.0f) : RangeAndFade.y;
	if (distSq > maxDist * maxDist || distSq < minDist * minDist) {
		return vsout;
	}
	const float dist = sqrt(max(distSq, 1.0f));
	const float nearFadeBand = isWaterSurface ? 3072.0f : 1536.0f;
	const float nearFade = smoothstep(minDist, minDist + nearFadeBand, dist);
	const float farFade = 1.0f - smoothstep(maxDist * 0.82f, maxDist, dist);
	const float fadeDuration = max(ImpostorTuning.z, 0.01f);
	const float streamFade = saturate(max(0.0f, CurrentTimer - RangeAndFade.z) / fadeDuration);
	const float effFade = cellFade * nearFade * farFade * streamFade * inst.colorAndFade.w * RangeAndFade.w;
	if (effFade <= 0.005f) {
		return vsout;
	}

	const DistantVfxVertex v = VfxVertices[vertexID];
	const float scale = max(inst.posAndScale.w, 0.01f);
	const float3 localPos = StreamLODVfxRotateQuat(v.position * scale, inst.rotQuat);
	const float3 absWorldPos = inst.posAndScale.xyz + localPos;
	float3 camRelPos = instCamRel + localPos;
	if (isWaterSurface) {
		// Lift flat horizontal river foam slightly above animated river water waves and bias gently
		// toward camera to eliminate Z-fighting flicker without affecting vertical waterfalls.
		const float3 viewDir = StreamLODSafeNormalize(camRelPos, float3(0.0f, 1.0f, 0.0f));
		camRelPos.z += 8.0f + min(dist * 0.0012f, 16.0f);
		camRelPos -= viewDir * min(dist * 0.002f, 12.0f);
	}

	vsout.Position = mul(StreamLODCameraViewProj(StreamLODGetEyeIndex(RenderFlags)), float4(camRelPos, 1.0f));
	vsout.TexCoord = v.uv + ScrollAndParams.xy * CurrentTimer;

	// Authentic Skyrim Effect.hlsl Fresnel silhouette falloff (softens flame/smoke cone edges).
	float falloffAlpha = 1.0f;
	if ((MaterialFlags & kVfxFlagUseFalloff) != 0u) {
		const float3 localNormal = DecodeVfxOctNormal(v.packedNormal);
		const float3 worldNormal = StreamLODSafeNormalize(StreamLODVfxRotateQuat(localNormal, inst.rotQuat), float3(0.0f, 0.0f, 1.0f));
		const float3 toCamera = StreamLODSafeNormalize(-camRelPos, float3(0.0f, 0.0f, 1.0f));
		const float wDotN = abs(dot(worldNormal, toCamera));
		const float denom = FalloffData.y - FalloffData.x;
		const float f = (abs(denom) > 1e-5f) ? saturate((wDotN - FalloffData.x) / denom) : 0.0f;
		const float fSmooth = f * f * (3.0f - 2.0f * f);
		falloffAlpha = lerp(FalloffData.z, FalloffData.w, fSmooth);
	}

	const float4 vc = ((MaterialFlags & kVfxFlagVertexColors) != 0u)
		? DecodeVfxRgba8(v.packedColor)
		: float4(1.0f, 1.0f, 1.0f, 1.0f);
	vsout.VertexColor = float4(vc.rgb * inst.colorAndFade.rgb, vc.a);
	vsout.WorldAndFade = float4(camRelPos, effFade);
	vsout.AbsWorldAndFalloff = float3(absWorldPos.xy, saturate(falloffAlpha));

	// Vanilla weather distance fog
	float fogFactor = 0.0f;
	float3 fogColor = FogFarColorAndDebug.rgb;
	if (FogNearColorAndValid.w > 0.5f) {
		const float linRamp = saturate(dist * FogParam.y - FogParam.x);
		fogFactor = (linRamp > 0.0f) ? min(FogParam.w, pow(max(linRamp, 1e-6f), FogParam.z)) : 0.0f;
		fogColor = lerp(FogNearColorAndValid.rgb, FogFarColorAndDebug.rgb, fogFactor);
	}
	vsout.FogData = float4(fogColor, fogFactor);
	return vsout;
}

#endif // VSHADER

#ifdef PSHADER

SamplerState LinearWrapSampler : register(s0);
SamplerState LinearClampSampler : register(s1);
Texture2D<float4> TexSource : register(t0);
Texture2D<float4> TexGreyscale : register(t1);

#	if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#		undef IBL
#	endif

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	include "StreamLOD/HostBridge.hlsli"

#	if defined(EXP_HEIGHT_FOG)
#		define SampColorSampler LinearClampSampler
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

float4 main(VS_OUTPUT input) : SV_TARGET0
{
	// Sample textures unconditionally before any conditional discard so FXC emits 0 gradient warnings.
	const float4 srcTex = TexSource.Sample(LinearWrapSampler, input.TexCoord);
	const float baseColorScale = ScrollAndParams.z;
	const float lightingInfluence = saturate(ScrollAndParams.w);
	const bool isAdditive = (MaterialFlags & kVfxFlagAdditive) != 0u;
	const bool isPureAdditive = (MaterialFlags & kVfxFlagPureAdditive) != 0u;
	const bool hasGreyTex = (MaterialFlags & kVfxFlagHasGreyscaleTex) != 0u;
	const bool greyToColor = hasGreyTex && ((MaterialFlags & kVfxFlagGreyscaleColor) != 0u);
	const bool greyToAlpha = hasGreyTex && ((MaterialFlags & kVfxFlagGreyscaleAlpha) != 0u);

	// Exact Effect.hlsl:843-913 alpha & greyscale-palette lookup:
	// when GreyscaleToAlpha is set, ignore srcTex.a before sampling TexGreyscale(srcTex.a, vtx*base*falloff).
	const float falloffAlpha = saturate(input.AbsWorldAndFalloff.z);
	const float baseAndVtxAlpha = input.VertexColor.a * BaseColor.a * falloffAlpha;
	float alpha = greyToAlpha ? baseAndVtxAlpha : (srcTex.a * baseAndVtxAlpha);
	if (greyToAlpha) {
		alpha = TexGreyscale.SampleLevel(LinearClampSampler, float2(srcTex.a, saturate(alpha)), 0.0f).a;
	}
	float3 palSrgb = float3(1.0f, 1.0f, 1.0f);
	if (greyToColor) {
		const float palV = saturate(BaseColor.r * input.VertexColor.r);
		palSrgb = TexGreyscale.SampleLevel(LinearClampSampler, float2(srcTex.g, palV), 0.0f).rgb;
	}

	// Test material alpha against real NiAlphaProperty threshold BEFORE distance/cell fade
	// so fading flames & rapids dissolve smoothly instead of popping!
	if ((MaterialFlags & kVfxFlagAlphaTest) != 0u && alpha < AlphaTestThreshold) {
		discard;
	}
	if (isPureAdditive) {
		// ONE + ONE blend ignores texture alpha; modulate solely by vertex/base/falloff/distance fade.
		alpha = baseAndVtxAlpha;
	}

	// Exact per-pixel active-cell cutout: prevents large river-rapids sheets (up to 2800u long)
	// whose origin cell lies outside the active grid from overlapping live Skyrim river foam!
	float pixelCellFade = 1.0f;
	if ((CullFlags.x & kVfxCullActiveGrid) != 0u) {
		const int2 pixCell = StreamLODWorldToCell(input.AbsWorldAndFalloff.xy);
		pixelCellFade = StreamLODLookupCellFade(pixCell, ActiveGridOrigin, ActiveGridLength, CellFade);
		if (StreamLODIsCellAttached(pixCell, ActiveGridOrigin, ActiveGridLength, uint2(ActiveMaskLo, ActiveMaskHi)) &&
			pixelCellFade <= 0.01f) {
			pixelCellFade = 0.0f;
		}
	}

	alpha *= input.WorldAndFade.w * pixelCellFade;

	if (alpha <= 0.004f) {
		discard;
	}

	float3 color;
	if (greyToColor) {
		color = StreamLODHost::AlbedoToWorking(palSrgb) * baseColorScale;
	} else {
		const float3 srgb = srcTex.rgb * BaseColor.rgb * input.VertexColor.rgb;
		color = StreamLODHost::AlbedoToWorking(saturate(srgb)) * baseColorScale;
	}

	// Scene lighting modulation for waterfalls/rapids/smoke (unlit fire has lightingInfluence ~ 0)
	if (lightingInfluence > 0.001f) {
		const float3 upNormal = float3(0.0f, 0.0f, 1.0f);
		const float3 dirLight = StreamLODHost::EvaluateDirectionalLightColor();
		const float3 ambient = StreamLODHost::EvaluateAmbientColor(upNormal, input.WorldAndFade.xyz);
		const float ndl = saturate(dot(upNormal, StreamLODSafeNormalize(SharedData::DirLightDirection.xyz, upNormal)) * 0.65f + 0.35f);
		const float3 sceneLight = ambient + dirLight * ndl;
		color = lerp(color, color * sceneLight, lightingInfluence);
	}

	// Weather distance fog + Exponential Height Fog attenuation
	const float3 fogColor = StreamLODHost::FogColorToWorking(input.FogData.rgb);
	const float fogFactor = StreamLODHost::FogFactorToWorking(input.FogData.a);
#	if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		const float4 screenPos = float4(
			input.Position.xy * FrameBuffer::DynamicResolutionParams2.xy,
			input.Position.z,
			1.0f);
		const float4 ehf = ExponentialHeightFog::GetExponentialHeightFog(
			input.WorldAndFade.xyz,
			StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz,
			fogColor,
			screenPos);
		if (!ExponentialHeightFog::ShouldDisableVanillaFog()) {
			if (isAdditive) {
				color *= (1.0f - saturate(fogFactor * 0.90f));
			} else {
				color = lerp(color, fogColor, fogFactor);
				alpha *= (1.0f - saturate(fogFactor * 0.55f));
			}
		}
		if (isAdditive) {
			color *= (1.0f - saturate(ehf.w * 0.90f));
		} else {
			color = lerp(color, ehf.rgb, ehf.w);
			alpha *= (1.0f - saturate(ehf.w * 0.55f));
		}
	} else {
		if (isAdditive) {
			color *= (1.0f - saturate(fogFactor * 0.90f));
		} else {
			color = lerp(color, fogColor, fogFactor);
			alpha *= (1.0f - saturate(fogFactor * 0.55f));
		}
	}
#	else
	if (isAdditive) {
		color *= (1.0f - saturate(fogFactor * 0.90f));
	} else {
		color = lerp(color, fogColor, fogFactor);
		alpha *= (1.0f - saturate(fogFactor * 0.55f));
	}
#	endif

	const float3 encoded = StreamLODSanitizeColor(StreamLODHost::EncodeScene(StreamLODSanitizeColor(min(color, float3(8.0f, 8.0f, 8.0f)))));
	return float4(encoded, saturate(StreamLODSanitizeScalar(alpha, 0.0f)));
}

#endif // PSHADER
