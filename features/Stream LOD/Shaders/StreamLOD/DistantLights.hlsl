// ============================================================================
// StreamLOD Milestone 5A — Distant Point-Light Glow Sprites ("Fake Lights")
// ----------------------------------------------------------------------------
// Renders all distant exterior LIGH placements (campfires, lanterns, street
// braziers, torches, city lights) in ONE instanced draw call (`DrawInstanced(6, N)`):
//   - VS-side active-cell 5x5 handoff, live EnableParent/disabled bitset,
//     distance range, and day/night culling (zero pixels rasterized when culled)
//   - Smooth Gaussian pinpoint core + soft atmospheric halo + flicker/pulse
//   - Depth-tested against opaque world + water (no depth write), additive HDR
//   - Weather distance fog + Exponential Height Fog transmittance + Pre-Exposure
// ============================================================================

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "StreamLOD/Common.hlsli"

// Byte-for-byte match with `streamlod::adapter::GpuDistantLightData` (48 bytes, 16-byte aligned).
struct GpuDistantLightData
{
	float4 posAndRadius;      // xyz = absolute world pos, w = LIGH radius
	float4 colorAndIntensity; // rgb = sRGB color [0..1], w = fade * base intensity
	uint4 meta;               // x = instanceFlags, y = lightFlags, z = asuint(cellX), w = asuint(cellY)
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

// Byte-for-byte match with `streamlod::adapter::DistantLightParamsCB` (64 bytes).
cbuffer DistantLightParams : register(b1)
{
	float MaxDistance;
	float MinDistance;
	float NightFactor;       // 0 = bright midday, 1 = dusk/night
	float IntensityScale;    // User intensity multiplier (default 1.0)

	float SizeScale;         // User billboard size multiplier (default 1.0)
	uint ActiveMaskLo;
	uint ActiveMaskHi;
	uint Flags;              // bit 0 = activeGridEnabled, bit 1 = checkVisibilityBits, bit 2 = reverseZ

	float4 Padding0;
	float4 Padding1;
};

// Byte-for-byte match with `StreamLOD::CellFadeCB` (256 bytes).
cbuffer CellFadeParams : register(b2)
{
	float4 CellFade[16];
};

static const uint kLightFlagFlicker  = 1u << 0;
static const uint kLightFlagPulse    = 1u << 1;
static const uint kLightFlagWarmFire = 1u << 2;

static const uint kLightParamActiveGrid = 1u << 0;
static const uint kLightParamCheckVis   = 1u << 1;

struct VS_OUTPUT
{
	float4 Position : SV_POSITION0;
	float2 QuadUV : TEXCOORD0;           // [-1..1] quad space
	float4 ColorAndAlpha : COLOR0;       // rgb = working-space HDR color, a = effective intensity
	float4 WorldAndFog : TEXCOORD1;      // xyz = cam-relative pos (for EHF), w = weather fog transmittance
};

#ifdef VSHADER

StructuredBuffer<GpuDistantLightData> DistantLights : register(t0);
StructuredBuffer<uint> LightVisibilityBits : register(t1);

static const float2 kQuadCorners[6] = {
	float2(-1.0f, -1.0f),
	float2(-1.0f,  1.0f),
	float2( 1.0f,  1.0f),
	float2(-1.0f, -1.0f),
	float2( 1.0f,  1.0f),
	float2( 1.0f, -1.0f)
};

VS_OUTPUT main(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	vsout.Position = float4(0.0f, 0.0f, 0.0f, 0.0f); // Degenerate culled output

	const GpuDistantLightData light = DistantLights[instanceID];

	// 1. Live EnableParent / standalone persistent disabled check
	if ((Flags & kLightParamCheckVis) != 0u &&
		(light.meta.x & STREAMLOD_INST_HAS_ENABLE_PARENT) != 0u) {
		if (!StreamLODIsBitSet(LightVisibilityBits, instanceID)) {
			return vsout;
		}
	}

	// 2. Active 5x5 cell handoff (smooth cell fade + hard attached-cell cull)
	const int2 cellCoord = int2(asint(light.meta.z), asint(light.meta.w));
	float cellFade = 1.0f;
	if ((Flags & kLightParamActiveGrid) != 0u) {
		cellFade = StreamLODLookupCellFade(cellCoord, ActiveGridOrigin, ActiveGridLength, CellFade);
		if (cellFade <= 0.005f) {
			return vsout;
		}
		if (StreamLODIsCellAttached(cellCoord, ActiveGridOrigin, ActiveGridLength, uint2(ActiveMaskLo, ActiveMaskHi)) &&
			cellFade <= 0.01f) {
			return vsout;
		}
	}

	// 3. Day/night modulation: warm campfires stay subtly visible at twilight; street lights sleep at noon
	const bool isWarmFire = (light.meta.y & kLightFlagWarmFire) != 0u;
	const float dayNightVis = isWarmFire ? max(NightFactor, 0.12f * saturate(NightFactor * 3.0f)) : NightFactor;
	if (dayNightVis <= 0.005f || IntensityScale <= 0.001f || SizeScale <= 0.001f) {
		return vsout;
	}

	// 4. Camera distance culling & smooth near/far fades
	const float3 camRelCenter = light.posAndRadius.xyz - StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz;
	const float distSq = dot(camRelCenter, camRelCenter);
	if (distSq > MaxDistance * MaxDistance || distSq < MinDistance * MinDistance) {
		return vsout;
	}
	const float dist = sqrt(max(distSq, 1.0f));
	const float nearFade = smoothstep(MinDistance, MinDistance + 2048.0f, dist);
	const float farFade = 1.0f - smoothstep(MaxDistance * 0.80f, MaxDistance, dist);
	const float distFade = nearFade * farFade;
	if (distFade <= 0.005f) {
		return vsout;
	}

	// 5. Pull sprite slightly toward camera so lantern lights mounted near posts/walls don't z-clip
	const float3 viewDir = camRelCenter / dist;
	const float pullDist = min(dist * 0.015f, 44.0f);
	const float3 biasedCenter = camRelCenter - viewDir * pullDist;

	// 6. Camera-facing billboard quad with gentle angular floor for crisp far-distance visibility
	const float baseHalfSize = clamp(light.posAndRadius.w * 0.15f, 20.0f, 84.0f) * SizeScale;
	const float angularHalfSize = min(dist * 0.00145f, 165.0f) * SizeScale;
	const float halfSize = max(baseHalfSize, angularHalfSize);

	float3 rightWS, upWS;
	StreamLODBuildImpostorBasis(-viewDir, rightWS, upWS);

	const float2 corner = kQuadCorners[vertexID % 6u];
	const float3 vertexCamRel = biasedCenter + (rightWS * corner.x + upWS * corner.y) * halfSize;
	const float4 clipPos = mul(StreamLODCameraViewProj(StreamLODGetEyeIndex(RenderFlags)), float4(vertexCamRel, 1.0f));
	if (clipPos.w <= 0.0f) {
		return vsout;
	}

	// 7. Organic flicker / pulse modulation
	float flicker = 1.0f;
	const float seed = frac(sin(dot(light.posAndRadius.xy, float2(0.0129898f, 0.078233f))) * 43758.5453f) * 6.283185f;
	if ((light.meta.y & kLightFlagFlicker) != 0u) {
		flicker = 0.88f + 0.12f * sin(CurrentTimer * 7.3f + seed) * cos(CurrentTimer * 4.1f + seed * 1.7f);
	} else if ((light.meta.y & kLightFlagPulse) != 0u) {
		flicker = 0.82f + 0.18f * sin(CurrentTimer * 2.5f + seed);
	}

	// 8. Vanilla weather distance fog factor (converted to working transmittance in PS)
	float rawFog = 0.0f;
	if (FogNearColorAndValid.w > 0.5f) {
		const float linRamp = saturate(dist * FogParam.y - FogParam.x);
		rawFog = (linRamp > 0.0f) ? min(FogParam.w, pow(max(linRamp, 1e-6f), FogParam.z)) : 0.0f;
	}

	// Subtle distance boost so pinpoint lights don't vanish under linear attenuation, capped cleanly
	const float distGlowComp = clamp(1.0f + dist * 0.000008f, 1.0f, 1.85f);
	const float effIntensity =
		clamp(light.colorAndIntensity.w, 0.25f, 3.0f) *
		IntensityScale *
		dayNightVis *
		cellFade *
		distFade *
		flicker *
		distGlowComp;

	vsout.Position = clipPos;
	vsout.QuadUV = corner;
	vsout.ColorAndAlpha = float4(saturate(light.colorAndIntensity.rgb), effIntensity);
	vsout.WorldAndFog = float4(camRelCenter, rawFog);
	return vsout;
}

#endif // VSHADER

#ifdef PSHADER

#	if defined(IBL)
#		undef IBL
#	endif
#	include "StreamLOD/HostBridge.hlsli"

#	if defined(EXP_HEIGHT_FOG)
SamplerState LinearSampler : register(s0);
#		define SampColorSampler LinearSampler
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

float4 main(VS_OUTPUT input) : SV_TARGET0
{
	const float r2 = dot(input.QuadUV, input.QuadUV);
	if (r2 >= 1.0f) {
		discard;
	}

	// Bright pinpoint hot core + smooth wide atmospheric halo
	const float edgeFade = 1.0f - r2;
	const float core = exp(-r2 * 14.0f) * edgeFade;
	const float halo = exp(-r2 * 3.0f) * edgeFade * edgeFade;
	const float profile = core * 1.45f + halo * 0.42f;

	float fogTransmittance = 1.0f;
	const float vanillaFog = StreamLODHost::FogFactorToWorking(input.WorldAndFog.w);
#	if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		const float4 screenPos = float4(
			input.Position.xy * FrameBuffer::DynamicResolutionParams2.xy,
			input.Position.z,
			1.0f);
		const float3 fogCol = StreamLODHost::FogColorToWorking(FogFarColorAndDebug.rgb);
		const float4 ehf = ExponentialHeightFog::GetExponentialHeightFog(
			input.WorldAndFog.xyz,
			StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz,
			fogCol,
			screenPos);
		if (!ExponentialHeightFog::ShouldDisableVanillaFog()) {
			fogTransmittance *= (1.0f - saturate(vanillaFog * 0.90f));
		}
		fogTransmittance *= (1.0f - saturate(ehf.w * 0.90f));
	} else {
		fogTransmittance = 1.0f - saturate(vanillaFog * 0.90f);
	}
#	else
	fogTransmittance = 1.0f - saturate(vanillaFog * 0.90f);
#	endif

	// Warm core shift at the very center so bright lanterns have natural golden-white centers
	const float3 baseCol = StreamLODHost::AlbedoToWorking(input.ColorAndAlpha.rgb);
	const float3 coreTint = lerp(baseCol, max(baseCol, float3(1.0f, 0.92f, 0.78f)), saturate(core * 0.65f));
	const float3 radiance = StreamLODSanitizeColor(min(coreTint * (input.ColorAndAlpha.a * profile * fogTransmittance), float3(6.0f, 6.0f, 6.0f)));

	return float4(StreamLODSanitizeColor(StreamLODHost::EncodeScene(radiance)), 0.0f);
}

#endif // PSHADER
