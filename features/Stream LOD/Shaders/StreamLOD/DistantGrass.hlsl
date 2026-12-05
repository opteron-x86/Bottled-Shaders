// ============================================================================
// StreamLOD Milestone 7 — Hybrid Distant Grass LOD Deferred Renderer
// ----------------------------------------------------------------------------
// Renders all surviving distant grass clumps (both zero-cache GPU procedural
// scatter and optional streamed NGIO `.cgid` cache) in ONE DrawInstancedIndirect
// call (12 vertices = 2 crossed vertical cards per clump, zero vertex buffer!):
//   - Gentle terrain-slope alignment (`fitToSlope`) + root ground sink
//   - Organic travelling-gust wind sway evaluated at BOTH `CurrentTimer` and
//     `PreviousTimer` (`TimingReserved.x`) for zero-ghosting TAA/DLSS motion vectors
//   - Coverage-preserving `TexGrassAtlas` (`Texture2DArray`) alpha-test + IGN
//     screen-door dither near/far fade for seamless GrassOptimizations handoff
//   - Subtle terrain `TexMacroAlbedo` & `VCLR` root/body color integration so
//     distant grass merges invisibly into M2 CDLOD terrain
//   - Soft normal-up foliage shading + optional `#if defined(SNOW_COVER)` tint
//   - Full Bottled-Shaders / Community Shaders Deferred GBuffer parity (`Diffuse`,
//     `MotionVector`, `NormalRoughness`, `Albedo`, `Specular`, `Reflectance`,
//     `Masks`, `Masks2`) + Forward / Water Reflection fallback!
// ============================================================================

#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "StreamLOD/Common.hlsli"

// Byte-for-byte match with `streamlod::adapter::GpuGrassBlade` (32 bytes).
struct GpuGrassBlade
{
	float4 posAndYaw;       // xyz = absolute world pos, w = yawRad
	float scale;            // clump scale multiplier
	uint packedNormalFade;  // byte0=nx, byte1=ny, byte2=brightness(128=1.0), byte3=fade(255=1.0)
	uint speciesAndFlags;   // low16=speciesIndex, high16=flags (bit0=fitToSlope, bit1=fromCache)
	uint packedSeedTint;    // rgb8=VCLR/variation tint, a8=wind phase seed
};

// Byte-for-byte match with `streamlod::adapter::GpuGrassSpeciesMeta` (32 bytes).
struct GpuGrassSpeciesMeta
{
	float meshWidth;
	float meshHeight;
	float minSlopeCos;
	float maxSlopeCos;

	float densityWeight;
	uint atlasSlice;
	uint flags;           // bit0=fitToSlope, bit1=uniformScaling, bit2=underwater, bit3=resident
	uint packedMedianRgb; // rgb8=median vertex color, a8=alphaCutoff*255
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
	float4 ImpostorTuning;
	float4 CrossFadeParams;
	float CurrentTimer;
	uint DitherFrameCount;
	float2 TimingReserved;       // x = PreviousTimer
};

// Byte-for-byte match with `streamlod::adapter::DistantGrassDrawParamsCB` (64 bytes).
cbuffer DistantGrassDrawParams : register(b1)
{
	float2 AtlasWorldMin;
	float2 AtlasInvWorldSize;

	float2 AtlasTexSize;
	float2 AtlasInvTexSize;

	float BladeHeightScale;
	float BladeWidthScale;
	float WindStrength;
	float DefaultAlphaCutoff;

	uint SpeciesCount;
	uint MaxBlades;
	uint GrassFlags; // bit0=hasMacroAlbedo, bit1=hasVertexColor, bit2=reverseZ
	uint Reserved;
};

// Byte-for-byte match with `StreamLOD::CellFadeCB` (256 bytes).
cbuffer CellFadeParams : register(b2)
{
	float4 CellFade[16];
};

static const uint kBladeFlagFitToSlope = 1u << 0;
static const uint kGrassDrawFlagHasMacroAlbedo = 1u << 0;
static const uint kGrassDrawFlagHasVertexColor = 1u << 1;

struct VS_OUTPUT
{
	float4 Position : SV_POSITION0;
	float4 WorldPosition : POSITION1;         // Camera-relative position this frame
	float4 PreviousWorldPosition : POSITION2; // Camera-relative position previous frame
	float3 NormalWS : NORMAL0;                // Soft upward-biased shading normal
	float2 TexCoord : TEXCOORD0;              // Grass card UV
	float2 AtlasUV : TEXCOORD1;               // Macro albedo / VCLR UV in [0..1]
	float4 TintAndFade : COLOR0;              // rgb = species+blade tint, a = smooth fade [0..1]
	float4 FogData : TEXCOORD2;               // rgb = raw fog color, a = raw fog factor
	float4 CardMeta : TEXCOORD3;              // x = atlasSlice, y = heightT [0..1], z = alphaCutoff, w = vclrAtlasU/valid
};

#ifdef VSHADER

StructuredBuffer<GpuGrassBlade> Blades : register(t0);
StructuredBuffer<GpuGrassSpeciesMeta> GrassSpeciesMeta : register(t1);

// 2 crossed vertical cards = 4 triangles = 12 vertices (zero vertex buffer!).
static const float2 kCardCornerPos[6] = {
	float2(-0.5f, 0.0f),
	float2( 0.5f, 0.0f),
	float2( 0.5f, 1.0f),
	float2(-0.5f, 0.0f),
	float2( 0.5f, 1.0f),
	float2(-0.5f, 1.0f)
};

static const float2 kCardCornerUV[6] = {
	float2(0.0f, 1.0f),
	float2(1.0f, 1.0f),
	float2(1.0f, 0.0f),
	float2(0.0f, 1.0f),
	float2(1.0f, 0.0f),
	float2(0.0f, 0.0f)
};

float4 UnpackRgba8(uint packed)
{
	return float4(
		(float)(packed & 0xFFu),
		(float)((packed >> 8u) & 0xFFu),
		(float)((packed >> 16u) & 0xFFu),
		(float)((packed >> 24u) & 0xFFu)) * (1.0f / 255.0f);
}

float3 ComputeGrassWindOffset(
	float2 worldXY,
	float seedPhase,
	float heightT,
	float windStrength,
	float timeSec)
{
	if (windStrength <= 0.001f || heightT <= 0.001f) {
		return float3(0.0f, 0.0f, 0.0f);
	}
	// Travelling gust wave across world XY + per-clump flutter harmonic (root locked at 0).
	const float gustPhase = dot(worldXY, float2(0.0042f, 0.0029f)) + timeSec * 1.65f + seedPhase * 0.35f;
	const float flutterPhase = timeSec * 3.1f + seedPhase;
	const float primary = sin(gustPhase) * 0.72f + sin(gustPhase * 2.13f + 1.1f) * 0.28f;
	const float secondary = cos(flutterPhase) * 0.35f;
	const float bend = heightT * heightT;
	const float amp = windStrength * 7.5f * bend;
	return float3(
		(primary * 0.85f + secondary * 0.25f) * amp,
		(primary * 0.52f - secondary * 0.30f) * amp,
		-abs(primary) * 0.14f * amp);
}

VS_OUTPUT main(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	vsout.Position = float4(0.0f, 0.0f, 0.0f, 0.0f);

	if (instanceID >= MaxBlades) {
		return vsout;
	}

	const GpuGrassBlade blade = Blades[instanceID];
	const float4 nf = UnpackRgba8(blade.packedNormalFade);
	const float fade = nf.w;
	if (fade <= 0.01f) {
		return vsout;
	}

	const uint speciesIdx = blade.speciesAndFlags & 0xFFFFu;
	const uint bladeFlags = (blade.speciesAndFlags >> 16u) & 0xFFFFu;

	float meshW = 48.0f;
	float meshH = 42.0f;
	uint atlasSlice = 0u;
	float3 speciesMedianRgb = float3(1.0f, 1.0f, 1.0f);
	float alphaCutoff = DefaultAlphaCutoff;
	bool fitToSlope = (bladeFlags & kBladeFlagFitToSlope) != 0u;

	if (speciesIdx < SpeciesCount) {
		const GpuGrassSpeciesMeta sp = GrassSpeciesMeta[speciesIdx];
		meshW = max(sp.meshWidth, 8.0f);
		meshH = max(sp.meshHeight, 8.0f);
		atlasSlice = sp.atlasSlice;
		const float4 med = UnpackRgba8(sp.packedMedianRgb);
		speciesMedianRgb = med.rgb;
		alphaCutoff = clamp(med.a, 0.20f, 0.65f);
		fitToSlope = fitToSlope || ((sp.flags & 1u) != 0u);
	}

	// Reconstruct terrain world normal from packed RG8.
	const float2 nxy = nf.xy * 2.0f - 1.0f;
	const float nz = sqrt(saturate(1.0f - dot(nxy, nxy)));
	const float3 terrainNormal = normalize(float3(nxy.x, nxy.y, max(nz, 0.05f)));

	// Gentle slope alignment so grass hugs rolling hills naturally without tipping flat on cliffs.
	const float3 upAxis = fitToSlope
		? normalize(lerp(float3(0.0f, 0.0f, 1.0f), terrainNormal, 0.55f))
		: float3(0.0f, 0.0f, 1.0f);

	const uint cardIdx = (vertexID / 6u) & 1u;
	const uint cornerIdx = vertexID % 6u;
	const float2 localCorner = kCardCornerPos[cornerIdx];
	const float2 rawUv = kCardCornerUV[cornerIdx];
	// Each baked 256x256 species slice packs 2 orthogonal 3D-NIF views side-by-side:
	//   cardIdx 0 -> left half  U=[0.01..0.49] (0 deg front silhouette)
	//   cardIdx 1 -> right half U=[0.51..0.99] (90 deg side silhouette)
	const float2 uv = float2(
		(cardIdx == 0u) ? lerp(0.01f, 0.49f, rawUv.x) : lerp(0.51f, 0.99f, rawUv.x),
		rawUv.y);

	const float yaw = blade.posAndYaw.w + (float)cardIdx * 1.5707963f;
	float sYaw, cYaw;
	sincos(yaw, sYaw, cYaw);

	// Project horizontal yaw vector onto the slope-aligned tangent plane.
	const float3 rawRight = float3(cYaw, sYaw, 0.0f);
	const float3 orthoRight = rawRight - upAxis * dot(rawRight, upAxis);
	const float rLenSq = dot(orthoRight, orthoRight);
	const float3 rightAxis = (rLenSq > 1e-5f) ? (orthoRight * rsqrt(rLenSq)) : float3(1.0f, 0.0f, 0.0f);

	// True 1:1 NIF world dimensions (never bloat small grass/flowers into giant blocks!).
	const float bladeScale = clamp(blade.scale, 0.25f, 1.8f);
	const float clumpWidth = clamp(meshW, 14.0f, 140.0f) * bladeScale * BladeWidthScale;
	const float clumpHeight = clamp(meshH, 10.0f, 110.0f) * bladeScale * BladeHeightScale * lerp(0.75f, 1.0f, fade);

	// Slight root sink (-3u) prevents floating grass on convex CDLOD terrain ridges.
	const float3 basePos = blade.posAndYaw.xyz - upAxis * 3.0f;
	const float3 staticOffset = rightAxis * (localCorner.x * clumpWidth) + upAxis * (localCorner.y * clumpHeight);

	const float4 seedTint = UnpackRgba8(blade.packedSeedTint);
	const float seedPhase = seedTint.a * 6.2831853f;
	const float prevTimer = (TimingReserved.x > 0.0f) ? TimingReserved.x : CurrentTimer;

	const float3 windNow = ComputeGrassWindOffset(blade.posAndYaw.xy, seedPhase, localCorner.y, WindStrength, CurrentTimer);
	const float3 windPrev = ComputeGrassWindOffset(blade.posAndYaw.xy, seedPhase, localCorner.y, WindStrength, prevTimer);

	const float3 absWorldNow = basePos + staticOffset + windNow;
	const float3 absWorldPrev = basePos + staticOffset + windPrev;

	const float4 worldPos = float4(absWorldNow - StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz, 1.0f);
	const float4 prevWorldPos = float4(absWorldPrev - StreamLODCameraPreviousPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz, 1.0f);

	// Soft upward-biased foliage normal for organic illumination (avoids harsh flat-card lighting).
	const float3 cardFace = normalize(cross(rightAxis, upAxis));
	const float3 softNormal = normalize(lerp(terrainNormal, normalize(float3(0.0f, 0.0f, 1.0f) + cardFace * 0.22f), 0.55f));

	const float brightness = clamp(nf.z * 2.0f, 0.35f, 1.65f);
	const float3 combinedTint = saturate(speciesMedianRgb * seedTint.rgb * brightness);

	const float2 atlasNorm = (blade.posAndYaw.xy - AtlasWorldMin) * AtlasInvWorldSize;
	const bool inAtlas = all(atlasNorm >= 0.0f) && all(atlasNorm <= 1.0f);

	vsout.Position = mul(StreamLODCameraViewProj(StreamLODGetEyeIndex(RenderFlags)), worldPos);
	vsout.WorldPosition = worldPos;
	vsout.PreviousWorldPosition = prevWorldPos;
	vsout.NormalWS = softNormal;
	vsout.TexCoord = uv;
	vsout.AtlasUV = saturate(atlasNorm);
	vsout.TintAndFade = float4(combinedTint, fade);
	vsout.CardMeta = float4((float)atlasSlice, localCorner.y, alphaCutoff, inAtlas ? 1.0f : 0.0f);

	// Vanilla weather distance fog (consumed by forward / water-reflection passes).
	float fogFactor = 0.0f;
	float3 fogColor = FogFarColorAndDebug.rgb;
	if (FogNearColorAndValid.w > 0.5f) {
		const float dist = length(worldPos.xyz);
		const float linRamp = saturate(dist * FogParam.y - FogParam.x);
		fogFactor = (linRamp > 0.0f) ? min(FogParam.w, pow(max(linRamp, 1e-6f), FogParam.z)) : 0.0f;
		fogColor = lerp(FogNearColorAndValid.rgb, FogFarColorAndDebug.rgb, fogFactor);
	}
	vsout.FogData = float4(fogColor, fogFactor);
	return vsout;
}

#endif // VSHADER

#ifdef PSHADER

SamplerState AnisoClampSampler : register(s0);
SamplerState LinearSampler : register(s1);

Texture2DArray<float4> TexGrassAtlas : register(t0);
Texture2D<float4> TexMacroAlbedo : register(t1);
Texture2D<float4> TexVertexColor : register(t2);

#	if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#		undef IBL
#	endif

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	include "StreamLOD/HostBridge.hlsli"

#	if defined(EXP_HEIGHT_FOG)
#		define SampColorSampler LinearSampler
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

#	include "Common/ShadowSampling.hlsli"

struct PS_OUTPUT
{
	float4 Diffuse : SV_Target0;
#	if defined(DEFERRED)
	float2 MotionVector : SV_Target1;
	float4 NormalRoughness : SV_Target2;
	float4 Albedo : SV_Target3;
	float4 Specular : SV_Target4;
	float4 Reflectance : SV_Target5;
	float4 Masks : SV_Target6;
	float4 Masks2 : SV_Target7;
#	endif
};

PS_OUTPUT main(VS_OUTPUT input)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;

	// Sample all textures unconditionally BEFORE any discard so d3dcompiler emits 0 gradient warnings.
	const float4 grassTex = TexGrassAtlas.Sample(AnisoClampSampler, float3(input.TexCoord, input.CardMeta.x));
	const float4 macroSample = TexMacroAlbedo.Sample(LinearSampler, input.AtlasUV);
	const float2 vclrUV = (input.AtlasUV * (AtlasTexSize - 1.0f) + 0.5f) * AtlasInvTexSize;
	const float4 vclrSample = TexVertexColor.Sample(LinearSampler, vclrUV);

	const float alphaCutoff = max(input.CardMeta.z, 0.20f);
	if (grassTex.a < alphaCutoff) {
		discard;
	}

	// Smooth IGN screen-door dither fade across near handoff [MinDistance..MinDistance+FadeWidth] and far horizon.
	const float fade = input.TintAndFade.a;
	if (fade < 0.995f) {
		const float noise = Random::InterleavedGradientNoise(input.Position.xy, DitherFrameCount);
		if (fade < noise) {
			discard;
		}
	}

	const float heightT = saturate(input.CardMeta.y);
	const bool inAtlas = input.CardMeta.w > 0.5f;
	const float viewDist = length(input.WorldPosition.xyz);
	const float distT = saturate((viewDist - 6000.0f) / 14000.0f);

	float3 rawAlbedo = saturate(grassTex.rgb * input.TintAndFade.rgb);

	// Softly mute high-chroma distant flower/tip pixels at far range so sub-pixel blooms average
	// naturally into tundra/meadow turf instead of popping as neon confetti.
	const float rawLum = dot(rawAlbedo, float3(0.2126f, 0.7152f, 0.0722f));
	rawAlbedo = lerp(rawAlbedo, float3(rawLum, rawLum, rawLum), distT * 0.35f);

	// Blend smoothly with M2 terrain macro albedo + VCLR so distant grass merges seamlessly into terrain.
	float3 terrainColor = float3(1.0f, 1.0f, 1.0f);
	bool hasTerrainColor = false;
	if (inAtlas && (GrassFlags & kGrassDrawFlagHasMacroAlbedo) != 0u) {
		const float macroLum = dot(macroSample.rgb, float3(0.2126f, 0.7152f, 0.0722f));
		if (macroLum > 0.015f) {
			terrainColor = macroSample.rgb;
			hasTerrainColor = true;
		}
	}
	if (inAtlas && (GrassFlags & kGrassDrawFlagHasVertexColor) != 0u) {
		float3 vclrTint = vclrSample.rgb;
#	if defined(LOD_BLENDING)
		if (SharedData::lodBlendingSettings.DisableTerrainVertexColors) {
			vclrTint = float3(1.0f, 1.0f, 1.0f);
		}
#	endif
		const float vMax = max(max(vclrTint.r, vclrTint.g), vclrTint.b);
		const float3 normVclr = (vMax > 1e-4f) ? (vclrTint / vMax) : float3(1.0f, 1.0f, 1.0f);
		terrainColor = hasTerrainColor ? saturate(terrainColor * lerp(float3(1.0f, 1.0f, 1.0f), normVclr, 0.5f)) : vclrTint;
		hasTerrainColor = true;
	}
	if (hasTerrainColor) {
		// Progressive terrain harmonization: match baked species near active edge, melt cleanly into M2 turf far away.
		const float terrainBlend = lerp(0.26f, 0.68f, distT) * lerp(1.0f, 0.60f, heightT);
		rawAlbedo = lerp(rawAlbedo, saturate(terrainColor * 1.04f), terrainBlend);
	}

	// Ground-contact root AO darkening transitioning to natural blade tips.
	const float rootAO = lerp(0.60f, 1.0f, smoothstep(0.0f, 0.80f, heightT));

	float3 normalWS = StreamLODSafeNormalize(input.NormalWS, float3(0.0f, 0.0f, 1.0f));
	normalWS = StreamLODSafeNormalize(lerp(normalWS, float3(0.0f, 0.0f, 1.0f), 0.35f), float3(0.0f, 0.0f, 1.0f));

	float roughness = 0.88f;
	float3 reflectance = float3(0.02f, 0.02f, 0.02f);
	float3 baseAlbedo = StreamLODHost::AlbedoToWorking(rawAlbedo) * rootAO;

#	if defined(SNOW_COVER)
	// Optional Bottled-Shaders seasonal/weather snow cover tint (100% safe if SNOW_COVER is undefined).
	if (SharedData::snowCoverSettings.EnableSnowCover) {
		const float3 absPos = input.WorldPosition.xyz + StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz;
		const float envMult = (absPos.z - SharedData::snowCoverSettings.SnowHeightOffset +
			SharedData::snowCoverSettings.SeasonalAltitude) / max(SharedData::snowCoverSettings.BlendSmoothness, 1.0f);
		const float fadeStart = SharedData::snowCoverSettings.WeatherFadeStart;
		const float fadeEnd = max(fadeStart + 1.0f, SharedData::snowCoverSettings.WeatherFadeEnd);
		const float weatherRange = 1.0f - smoothstep(fadeStart, fadeEnd, viewDist);
		const float weatherMult = weatherRange * saturate(SharedData::snowCoverSettings.TimeSnowing) *
			max(500.0f, SharedData::snowCoverSettings.SnowingDensity) * 0.002f;
		const float snowAmount = saturate(SharedData::snowCoverSettings.MainTint.a * saturate(envMult) + weatherMult) *
			smoothstep(SharedData::snowCoverSettings.minAngle, SharedData::snowCoverSettings.maxAngle, max(normalWS.z, 0.72f)) *
			lerp(0.35f, 0.75f, heightT);
		if (snowAmount > 0.01f) {
			const float3 snowWorking = StreamLODHost::AlbedoToWorking(saturate(SharedData::snowCoverSettings.MainTint.rgb * 0.88f));
			baseAlbedo = lerp(baseAlbedo, snowWorking, snowAmount);
			roughness = lerp(roughness, 0.70f, snowAmount);
		}
	}
#	endif

	// Optional Bottled-Shaders WetnessEffects rain parity (no-op when WETNESS_EFFECTS is undefined or dry).
	StreamLODHost::ApplyDistantWetness(
		input.WorldPosition.xyz,
		normalWS,
		viewDist,
		baseAlbedo,
		roughness,
		reflectance);

	// Soft wrapped foliage Lambert + subtle sunlit translucency on blade tips.
	const float3 sunDir = StreamLODSafeNormalize(SharedData::DirLightDirection.xyz, float3(0.0f, 0.0f, 1.0f));
	const float3 viewDir = StreamLODSafeNormalize(-input.WorldPosition.xyz, float3(0.0f, 1.0f, 0.0f));
	const float ndotl = saturate((dot(normalWS, sunDir) + 0.35f) / 1.35f);
	const float backlit = pow(saturate(dot(-viewDir, sunDir)), 3.0f) * 0.22f * heightT;
	const float worldShadow = ShadowSampling::GetWorldShadow(
		input.WorldPosition.xyz,
		StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz);

	float3 directLight = StreamLODHost::EvaluateDirectionalLightColor() * (ndotl + backlit) * worldShadow;

#	if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		directLight *= ExponentialHeightFog::GetSunlightFogAttenuation(
			input.WorldPosition.xyz,
			StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz);
	}
#	endif

	const float3 ambientLight = StreamLODHost::EvaluateAmbientColor(normalWS, input.WorldPosition.xyz);
	float3 litColor = (directLight + ambientLight) * baseAlbedo;

#	if !defined(DEFERRED)
	// Forward / water-reflection pass applies weather fog + Exponential Height Fog directly.
	const float3 fogColor = StreamLODHost::FogColorToWorking(input.FogData.rgb);
	const float fogFactor = StreamLODHost::FogFactorToWorking(input.FogData.a);

#		if defined(EXP_HEIGHT_FOG)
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
#		else
	litColor = lerp(litColor, fogColor, fogFactor);
#		endif
#	endif

	psout.Diffuse = float4(StreamLODSanitizeColor(StreamLODHost::EncodeScene(StreamLODSanitizeColor(litColor))), 1.0f);

#	if defined(DEFERRED)
	psout.MotionVector = StreamLODSanitizeFloat2(MotionBlur::GetSSMotionVector(
		input.WorldPosition,
		input.PreviousWorldPosition));

	const float3 normalVS = StreamLODSafeNormalize(StreamLODWorldToView(normalWS, false, StreamLODGetEyeIndex(RenderFlags)), float3(0.0f, 0.0f, -1.0f));
	psout.NormalRoughness = float4(StreamLODSanitizeFloat2(GBuffer::EncodeNormal(normalVS)), saturate(1.0f - roughness), 1.0f);
	psout.Albedo = float4(StreamLODSanitizeColor(baseAlbedo), 1.0f);
	psout.Specular = float4(0.0f, 0.0f, 0.0f, 1.0f);
	psout.Reflectance = float4(StreamLODSanitizeColor(reflectance), 1.0f);

	const float3 ambientContribution = StreamLODSanitizeColor(ambientLight * baseAlbedo);
	const float masksZ = StreamLODSanitizeScalar(Color::RGBToYCoCg(ambientContribution).x, 0.0f);
	psout.Masks = float4(0.0f, 0.0f, masksZ, 1.0f);
	psout.Masks2 = float4(0.0f, 0.0f, 0.0f, 1.0f);
#	endif

	return psout;
}

#endif // PSHADER
