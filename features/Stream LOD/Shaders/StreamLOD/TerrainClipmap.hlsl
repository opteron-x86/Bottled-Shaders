// ============================================================================
// StreamLOD Milestone 2 — GPU Terrain Geometry Clipmap (CDLOD) + RVT Renderer
// ----------------------------------------------------------------------------
// Renders seamless, crack-free distant terrain across an entire Skyrim
// worldspace in <= 7 draw calls using nested concentric CDLOD clipmap rings:
//   - Snap-to-2x-spacing ring origins eliminate vertex swimming during motion
//   - Continuous camera-distance XY vertex morphing across each ring's outer
//     band collapses odd vertices smoothly onto the next coarser ring's lattice
//     for ZERO T-junction cracks and ZERO snapping pop
//   - Pulls 16-bit world height (VHGT), packed world normal (VNML), and VCLR
//     vertex colors (+ landValid alpha) directly from the stitched WorldTerrainAtlas
//   - Samples the GPU-baked Runtime Virtual Texture (RVT) page cache with
//     analytic world-space gradients (SampleGrad) for seamless tile borders and
//     instant Frame-1 VCLR fallback while tiles stream/bake
//   - Active 5x5 loaded-cell Minkowski cutout + smooth dither fade-out via
//     CellFadeCB (b2) + subtle interior skirt depression for ZERO cracks and
//     ZERO Z-fighting against loaded TESObjectLAND
//   - Optional distant ocean/water plane pass where terrain < defaultWaterHeight
//   - 100% host parity: DEPTH_ONLY prepass, 8-target DEFERRED G-Buffer (zero
//     double-fog), Forward / Water Reflections (weather + Exponential Height Fog),
//     Linear Lighting, Effects11, Terrain Shadows, Cloud Shadows, IBL,
//     Pre-Exposure, and zero-ghosting TAA/DLSS/FSR Motion Vectors.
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
	float4 ImpostorTuning;       // unused by M2 terrain; preserves exact 112-byte CB layout
	float4 CrossFadeParams;      // unused by M2 terrain
	float CurrentTimer;
	uint DitherFrameCount;
	float2 TimingReserved;
};

// Byte-for-byte match with `streamlod::adapter::TerrainParamsCB` (208 bytes).
cbuffer TerrainParams : register(b1)
{
	float2 RingOrigin;             // Snapped world XY origin of this ring (multiple of 2 * RingSpacing)
	float RingSpacing;             // Vertex spacing in world units (baseSpacing * 2^level)
	float EnableMorph;             // 1.0 for rings 0..numLevels-2, 0.0 for outermost ring

	uint GridSize;                 // N (default 128, even multiple of 4)
	float HalfGridSize;            // N * 0.5
	float MorphStart;              // Chebyshev distance from camera where morph begins
	float InvMorphRange;           // 1.0 / (MorphEnd - MorphStart)

	float2 AtlasWorldMin;          // (minCell.x * 4096, minCell.y * 4096)
	float2 AtlasInvWorldSize;      // (1 / worldExtentX, 1 / worldExtentY)

	float2 AtlasTexSize;           // (atlas.width, atlas.height)
	float2 AtlasInvTexSize;        // (1 / atlas.width, 1 / atlas.height)

	float MinHeight;               // atlas.minHeight
	float HeightRange;             // max(1.0, atlas.maxHeight - atlas.minHeight)
	float DefaultLandHeight;       // atlas.defaultLandHeight
	float DefaultWaterHeight;      // atlas.defaultWaterHeight

	uint ActiveMaskLo;             // ActiveCellGrid::MaskLo()
	uint ActiveMaskHi;             // ActiveCellGrid::MaskHi()
	uint TerrainFlags;             // bit0=activeCutout, bit1=waterPass, bit2=enableRvt, bit3=enableDistantWater, bit4=enableNearRvt, bit5=hasOcean
	float ActiveCellMargin;        // Conservative inward overlap margin inside active cells (~64 units)

	float2 RvtWorldOrigin;         // World XY origin of Far RVT virtual tile (0, 0)
	float RvtInvTileWorldSize;     // 1.0 / farTileWorldSize
	float RvtUvPerWorldUnit;       // (farRes - 2*gutter) / (farRes * farTileWorldSize)

	uint RvtGridWidth;             // Far RVT virtual indirection texture width
	uint RvtGridHeight;            // Far RVT virtual indirection texture height
	float RvtInnerUvScale;         // (farRes - 2*gutter) / farRes
	float RvtInnerUvBias;          // gutter / farRes

	float RvtFadeStart;            // Camera XY distance where Far RVT begins blending to VCLR horizon
	float RvtInvFadeWidth;         // 1.0 / (RvtFadeEnd - RvtFadeStart)
	float MacroNoiseStrength;      // Subtle procedural noise amplitude for distant tiling breakup
	float ActiveCellSkirtDepress;  // Gentle Z depression inside active cells to prevent Z-fighting

	uint RingLevel;                // 0..7 (for morphed heightmap mip selection & optional debug tint)
	float MaxRenderDistance;       // Outer clip radius
	float MicroDetailStrength;     // World-space cliff crag & snow micro-grain normal/albedo/roughness strength
	float HeightmapMaxMip;         // Highest mip level available in TexHeightmap (0..4)

	float2 NearRvtWorldOrigin;     // World XY origin of Near RVT virtual cell (0, 0)
	float NearRvtInvTileWorldSize; // 1.0 / 4096.0
	float NearRvtUvPerWorldUnit;   // (nearRes - 2*gutter) / (nearRes * 4096.0)

	uint NearRvtGridWidth;         // Near RVT indirection texture width (cellsX)
	uint NearRvtGridHeight;        // Near RVT indirection texture height (cellsY)
	float NearRvtInnerUvScale;     // (nearRes - 2*gutter) / nearRes
	float NearRvtInnerUvBias;      // gutter / nearRes

	float NearRvtFadeStart;        // Camera XY distance where Near RVT begins cross-fading into Far RVT
	float NearRvtInvFadeWidth;     // 1.0 / (NearRvtFadeEnd - NearRvtFadeStart)
	float2 NearRvtReserved;
};

// Byte-for-byte match with `StreamLOD::CellFadeCB` (256 bytes).
cbuffer CellFadeParams : register(b2)
{
	float4 CellFade[16];
};

static const uint kTerrainFlagActiveCellCutout = 1u << 0;
static const uint kTerrainFlagWaterPass = 1u << 1;
static const uint kTerrainFlagEnableRvt = 1u << 2;
static const uint kTerrainFlagEnableDistantWater = 1u << 3;
static const uint kTerrainFlagEnableNearRvt = 1u << 4;
static const uint kTerrainFlagHasOcean = 1u << 5;
static const uint kTerrainFlagEnableMacroAtlas = 1u << 6;
static const uint kRvtInvalidSlice = 0xFFFFu;

struct VS_OUTPUT
{
	float4 Position : SV_POSITION0;
	float4 WorldPosition : POSITION1;         // Camera-relative position this frame
	float4 PreviousWorldPosition : POSITION2; // Camera-relative position previous frame
	float2 AbsWorldXY : TEXCOORD0;            // Exact continuous absolute world XY
	float4 FogData : TEXCOORD1;               // rgb = raw fog color, a = raw fog factor
	float2 RawHeightAndValid : TEXCOORD2;     // x = decoded world height, y = landValid [0..1]
};

// Looks up smooth active-cell visibility [0..1] (1 = visible / outside active 5x5 grid,
// 0 = fully attached & faded out), respecting both ActiveMaskLoHi and CellFadeCB.
float EvaluateCellVisibility(float2 absWorldXY)
{
	if ((TerrainFlags & kTerrainFlagActiveCellCutout) == 0u || ActiveGridLength == 0u) {
		return 1.0f;
	}
	const int2 cellCoord = StreamLODWorldToCell(absWorldXY);
	const uint2 maskLoHi = uint2(ActiveMaskLo, ActiveMaskHi);
	if (StreamLODIsCellAttached(cellCoord, ActiveGridOrigin, ActiveGridLength, maskLoHi)) {
		return 0.0f;
	}
	return StreamLODLookupCellFade(cellCoord, ActiveGridOrigin, ActiveGridLength, CellFade);
}

// Conservative Minkowski erosion of the active 5x5 grid by `margin` world units:
// returns 1.0 outside the active grid AND within `margin` units inside its border
// (forming a seamless overlap skirt under loaded TESObjectLAND), ramping smoothly
// 1 -> 0 deeper inside attached cells as they stream in.
float EvaluateConservativeActiveCutout(float2 absWorldXY, float margin)
{
	if ((TerrainFlags & kTerrainFlagActiveCellCutout) == 0u || ActiveGridLength == 0u) {
		return 1.0f;
	}
	const float m = max(margin, 0.0f);
	if (m <= 0.5f) {
		return EvaluateCellVisibility(absWorldXY);
	}
	const float f00 = EvaluateCellVisibility(absWorldXY + float2(-m, -m));
	const float f10 = EvaluateCellVisibility(absWorldXY + float2( m, -m));
	const float f01 = EvaluateCellVisibility(absWorldXY + float2(-m,  m));
	const float f11 = EvaluateCellVisibility(absWorldXY + float2( m,  m));
	return max(max(f00, f10), max(f01, f11));
}

float2 WorldToAtlasUV(float2 absWorldXY, out bool inAtlas)
{
	const float2 norm = (absWorldXY - AtlasWorldMin) * AtlasInvWorldSize;
	inAtlas = all(norm >= 0.0f) && all(norm <= 1.0f);
	return (saturate(norm) * (AtlasTexSize - 1.0f) + 0.5f) * AtlasInvTexSize;
}

float3 UnpackWorldNormalRG(float2 rg)
{
	const float2 xy = rg * 2.0f - 1.0f;
	const float nz = sqrt(saturate(1.0f - dot(xy, xy)));
	const float3 n = float3(xy.x, xy.y, max(nz, 0.05f));
	return normalize(n);
}

#ifdef VSHADER

SamplerState LinearClampSampler : register(s0);
Texture2D<unorm float> TexHeightmap : register(t0);
Texture2D<float4> TexVertexColor : register(t2);

VS_OUTPUT main(uint vertexID : SV_VertexID)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;

	const uint stride = GridSize + 1u;
	const uint vx = vertexID % stride;
	const uint vy = vertexID / stride;

	// RingOrigin is snapped to 2 * RingSpacing on CPU, guaranteeing exact parity match
	// between local (vx, vy) and the next coarser ring's lattice.
	const float2 baseXY = RingOrigin + float2((float)vx - HalfGridSize, (float)vy - HalfGridSize) * RingSpacing;

	// Continuous camera-distance CDLOD morphing across the outer 25% band:
	// - Inner hole vertices strictly satisfy distCam < MorphStart -> morphFactor == 0
	// - Outer edge vertices strictly satisfy distCam > MorphEnd   -> morphFactor == 1
	//   collapsing every odd boundary vertex onto an even neighbor on Ring L+1's lattice!
	const float2 camXY = StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xy;
	const float distCam = max(abs(baseXY.x - camXY.x), abs(baseXY.y - camXY.y));
	const float morphFactor = saturate((distCam - MorphStart) * InvMorphRange) * EnableMorph;

	const float2 oddMask = float2((float)(vx & 1u), (float)(vy & 1u));
	const float2 worldXY = baseXY - oddMask * (morphFactor * RingSpacing);

	bool inAtlas = false;
	const float2 atlasUV = WorldToAtlasUV(worldXY, inAtlas);

	// Crack-free ring-morphed land-aware heightmap mip selection:
	//   Ring 0 (128u):  mip 0.0 -> 0.0 (exact 1:1 VHGT)
	//   Ring L (L>=1):  mip (L-1) -> L across morph band (outer edge matches Ring L+1 inner edge bit-for-bit!)
	const float baseHeightMip = max(0.0f, (float)RingLevel - 1.0f);
	const float nextHeightMip = (RingLevel > 0u) ? (float)RingLevel : 0.0f;
	const float heightMip = min(HeightmapMaxMip, lerp(baseHeightMip, nextHeightMip, morphFactor));

	const float hNorm = TexHeightmap.SampleLevel(LinearClampSampler, atlasUV, heightMip);
	const float4 vclr = TexVertexColor.SampleLevel(LinearClampSampler, atlasUV, 0.0f);
	const float rawZ = inAtlas ? (MinHeight + hNorm * HeightRange) : DefaultLandHeight;
	const float landValid = inAtlas ? vclr.a : 0.0f;

	const bool isWaterPass = (TerrainFlags & kTerrainFlagWaterPass) != 0u;
	float finalZ = rawZ;
	if (isWaterPass) {
		finalZ = DefaultWaterHeight;
	} else if ((TerrainFlags & kTerrainFlagActiveCellCutout) != 0u && ActiveGridLength > 0u) {
		// Vertices strictly inside attached active cells dip gently beneath loaded TESObjectLAND
		// so the 96-unit overlap margin seals steep cliffs with zero Z-fighting while boundary
		// vertices stay at exact VHGT height.
		const float vVis = EvaluateConservativeActiveCutout(worldXY, 32.0f);
		finalZ -= (1.0f - vVis) * ActiveCellSkirtDepress;
	}

	const float3 absWorldPos = float3(worldXY.x, worldXY.y, finalZ);
	const float4 worldPos = float4(absWorldPos - StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz, 1.0f);
	const float4 prevWorldPos = float4(absWorldPos - StreamLODCameraPreviousPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz, 1.0f);

	vsout.Position = mul(StreamLODCameraViewProj(StreamLODGetEyeIndex(RenderFlags)), worldPos);

	// Match Bethesda's native BSLLODLandscape (Lighting.hlsl) and BSWaterShader (Water.hlsl)
	// distant clip-Z depth bias beyond 70,000u (ramping 0 -> 0.5 across 70k..80k): prevents
	// distant mountain static meshes (especially sculpted ERM peaks) from being Z-eaten by
	// underlying VHGT terrain peaks while preserving exact depth parity with distant water.
	if (vsout.Position.w > 0.0f) {
		const bool reverseZ = (RenderFlags & 1u) != 0u;
		const float stdClipZ = reverseZ ? (vsout.Position.w - vsout.Position.z) : vsout.Position.z;
		const float lodDepthBias = saturate(1e-4f * max(0.0f, stdClipZ - 70000.0f)) * 0.5f;
		if (lodDepthBias > 0.0f) {
			if (reverseZ) {
				if (vsout.Position.z > 0.0f) {
					vsout.Position.z = max(vsout.Position.z - lodDepthBias, vsout.Position.w * 1e-6f);
				}
			} else {
				if (vsout.Position.z < vsout.Position.w) {
					vsout.Position.z = min(vsout.Position.z + lodDepthBias, vsout.Position.w * (1.0f - 1e-6f));
				}
			}
		}
	}

	vsout.WorldPosition = worldPos;
	vsout.PreviousWorldPosition = prevWorldPos;
	vsout.AbsWorldXY = worldXY;
	vsout.RawHeightAndValid = float2(rawZ, landValid);

	// Match Lighting.hlsl vanilla distance fog formula.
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

	return vsout;
}

#endif // VSHADER

#ifdef PSHADER

SamplerState LinearSampler : register(s0);
Texture2D<unorm float> TexHeightmap : register(t0);
Texture2D<float2> TexWorldNormal : register(t1);
Texture2D<float4> TexVertexColor : register(t2);
Texture2D<uint> TexRvtIndirection : register(t3);
Texture2DArray<float4> TexRvtAlbedo : register(t4);
Texture2DArray<float4> TexRvtNormalRough : register(t5);
Texture2D<uint> TexNearRvtIndirection : register(t6);
Texture2DArray<float4> TexNearRvtAlbedo : register(t7);
Texture2DArray<float4> TexNearRvtNormalRough : register(t8);
Texture2D<float4> TexMacroAlbedo : register(t9);
Texture2D<float4> TexMacroNormalRough : register(t10);

// Lightweight 2D value noise for subtle distant macro breakup, distant ocean ripples,
// and analytical-gradient steep-slope/snow micro-detail.
float Hash21(float2 p)
{
	float3 p3 = frac(float3(p.xyx) * 0.1031f);
	p3 += dot(p3, p3.yzx + 33.33f);
	return frac((p3.x + p3.y) * p3.z);
}

float ValueNoise2D(float2 p)
{
	const float2 i = floor(p);
	const float2 f = frac(p);
	const float2 u = f * f * (3.0f - 2.0f * f);

	const float a = Hash21(i + float2(0.0f, 0.0f));
	const float b = Hash21(i + float2(1.0f, 0.0f));
	const float c = Hash21(i + float2(0.0f, 1.0f));
	const float d = Hash21(i + float2(1.0f, 1.0f));
	return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

// Returns float3(value [0..1], dN/dx, dN/dy) in one smooth analytic pass (zero finite-difference artifacts).
float3 ValueNoise2DGrad(float2 p)
{
	const float2 i = floor(p);
	const float2 f = frac(p);
	const float2 u = f * f * (3.0f - 2.0f * f);
	const float2 du = 6.0f * f * (1.0f - f);

	const float a = Hash21(i + float2(0.0f, 0.0f));
	const float b = Hash21(i + float2(1.0f, 0.0f));
	const float c = Hash21(i + float2(0.0f, 1.0f));
	const float d = Hash21(i + float2(1.0f, 1.0f));

	const float k0 = a;
	const float k1 = b - a;
	const float k2 = c - a;
	const float k3 = a - b - c + d;

	const float val = k0 + k1 * u.x + k2 * u.y + k3 * u.x * u.y;
	const float2 grad = du * float2(k1 + k3 * u.y, k2 + k3 * u.x);
	return float3(val, grad.x, grad.y);
}

float3 DebugTerrainColor(int2 cellCoord, uint ringLevel)
{
	uint h = (uint)(cellCoord.x * 73856093) ^ (uint)(cellCoord.y * 19349663);
	float3 cellCol = float3(
		0.25f + 0.55f * ((h & 0xFFu) / 255.0f),
		0.25f + 0.55f * (((h >> 8u) & 0xFFu) / 255.0f),
		0.25f + 0.55f * (((h >> 16u) & 0xFFu) / 255.0f));
	static const float3 kRingTints[7] = {
		float3(1.0f, 0.45f, 0.45f),
		float3(1.0f, 0.85f, 0.35f),
		float3(0.45f, 1.0f, 0.45f),
		float3(0.35f, 0.90f, 1.0f),
		float3(0.45f, 0.55f, 1.0f),
		float3(0.90f, 0.45f, 1.0f),
		float3(1.0f, 0.70f, 0.85f)
	};
	return lerp(cellCol, kRingTints[min(ringLevel, 6u)], 0.35f);
}

#	if defined(DEPTH_ONLY)

void main(VS_OUTPUT input)
{
	// Sample atlas maps unconditionally before any discard so FXC emits 0 gradient warnings.
	bool inAtlas = false;
	const float2 atlasUV = WorldToAtlasUV(input.AbsWorldXY, inAtlas);
	const float hNorm = TexHeightmap.Sample(LinearSampler, atlasUV);
	const float4 vclr = TexVertexColor.Sample(LinearSampler, atlasUV);

	const float rawZ = inAtlas ? (MinHeight + hNorm * HeightRange) : DefaultLandHeight;
	const float landValid = inAtlas ? vclr.a : 0.0f;

	const bool isWaterPass = (TerrainFlags & kTerrainFlagWaterPass) != 0u;
	const bool distantWaterEnabled = (TerrainFlags & kTerrainFlagEnableDistantWater) != 0u;
	const bool hasOcean = (TerrainFlags & kTerrainFlagHasOcean) != 0u;

	const float camDist = length(input.WorldPosition.xyz);
	if (MaxRenderDistance > 1.0f && camDist > MaxRenderDistance) {
		discard;
	}

	if (isWaterPass) {
		if (!distantWaterEnabled || !inAtlas || (landValid >= 0.1f && rawZ >= DefaultWaterHeight + 2.0f)) {
			discard;
		}
	} else {
		// In ocean worldspaces, preserve missing-LAND interior ocean cells at DefaultLandHeight
		// so native translucent BSWaterShader never refracts empty sky/fog through a hole.
		if (landValid < 0.1f && !(inAtlas && hasOcean)) {
			discard;
		}
	}

	const float activeVis = EvaluateConservativeActiveCutout(input.AbsWorldXY, ActiveCellMargin);
	if (activeVis <= 0.005f) {
		discard;
	}
	if (activeVis < 0.995f) {
		const float noise = Random::InterleavedGradientNoise(input.Position.xy, DitherFrameCount);
		if (activeVis < noise) {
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

PS_OUTPUT main(VS_OUTPUT input)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;

	// Compute continuous world-space gradients and sample world-atlas maps unconditionally
	// BEFORE any discard or divergent branch so FXC emits 0 gradient warnings.
	const float2 ddxWorld = ddx(input.AbsWorldXY);
	const float2 ddyWorld = ddy(input.AbsWorldXY);

	bool inAtlas = false;
	const float2 atlasUV = WorldToAtlasUV(input.AbsWorldXY, inAtlas);
	const float hNorm = TexHeightmap.Sample(LinearSampler, atlasUV);
	const float2 nRG = TexWorldNormal.Sample(LinearSampler, atlasUV);
	const float4 vclr = TexVertexColor.Sample(LinearSampler, atlasUV);

	const float rawZ = inAtlas ? (MinHeight + hNorm * HeightRange) : DefaultLandHeight;
	const float landValid = inAtlas ? vclr.a : 0.0f;

	const bool isWaterPass = (TerrainFlags & kTerrainFlagWaterPass) != 0u;
	const bool distantWaterEnabled = (TerrainFlags & kTerrainFlagEnableDistantWater) != 0u;
	const bool hasOcean = (TerrainFlags & kTerrainFlagHasOcean) != 0u;

	const float camDist = length(input.WorldPosition.xyz);
	if (MaxRenderDistance > 1.0f && camDist > MaxRenderDistance) {
		discard;
	}

	if (isWaterPass) {
		if (!distantWaterEnabled || !inAtlas || (landValid >= 0.1f && rawZ >= DefaultWaterHeight + 2.0f)) {
			discard;
		}
	} else {
		// In ocean worldspaces, preserve missing-LAND interior ocean cells at DefaultLandHeight
		// so native translucent BSWaterShader never refracts empty sky/fog through a hole.
		if (landValid < 0.1f && !(inAtlas && hasOcean)) {
			discard;
		}
	}

	// Active 5x5 loaded-cell cutout + smooth screen-door dither fade-out (bit-identical to DEPTH_ONLY).
	const float activeVis = EvaluateConservativeActiveCutout(input.AbsWorldXY, ActiveCellMargin);
	if (activeVis <= 0.005f) {
		discard;
	}
	if (activeVis < 0.995f) {
		const float noise = Random::InterleavedGradientNoise(input.Position.xy, DitherFrameCount);
		if (activeVis < noise) {
			discard;
		}
	}

	const float3 sunDir = StreamLODSafeNormalize(SharedData::DirLightDirection.xyz, float3(0.0f, 0.0f, 1.0f));
	const float worldShadow = ShadowSampling::GetWorldShadow(
		input.WorldPosition.xyz,
		StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz);
	float3 dirLightColor = StreamLODHost::EvaluateDirectionalLightColor() * worldShadow;

#		if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		dirLightColor *= ExponentialHeightFog::GetSunlightFogAttenuation(
			input.WorldPosition.xyz,
			StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz);
	}
#		endif

	float3 normalWS = float3(0.0f, 0.0f, 1.0f);
	float3 baseAlbedo = float3(0.2f, 0.2f, 0.2f);
	float roughness = 0.88f;
	float ao = 1.0f;
	float3 ambientLight = float3(0.0f, 0.0f, 0.0f);
	float3 litColor = float3(0.0f, 0.0f, 0.0f);
	float3 reflectance = float3(0.0f, 0.0f, 0.0f);
	float3 directSpecular = float3(0.0f, 0.0f, 0.0f);

	if (isWaterPass) {
		// Distant Nordic ocean / lake plane shading with animated ripples, depth absorption,
		// Fresnel sky reflection, and sun specular glint.
		const float waterDepth = max(0.0f, DefaultWaterHeight - rawZ);
		const float depthT = saturate(waterDepth / 450.0f);

		const float t = SharedData::Timer * 0.35f;
		const float2 p1 = input.AbsWorldXY * 0.0022f + float2(t, t * 0.6f);
		const float2 p2 = input.AbsWorldXY * 0.0051f + float2(-t * 0.7f, t * 0.85f);
		const float w0 = ValueNoise2D(p1) + 0.5f * ValueNoise2D(p2);
		const float wx = ValueNoise2D(p1 + float2(0.08f, 0.0f)) + 0.5f * ValueNoise2D(p2 + float2(0.08f, 0.0f));
		const float wy = ValueNoise2D(p1 + float2(0.0f, 0.08f)) + 0.5f * ValueNoise2D(p2 + float2(0.0f, 0.08f));
		const float waveAmp = lerp(0.10f, 0.03f, saturate(camDist / 80000.0f));
		normalWS = normalize(float3((w0 - wx) * waveAmp * 8.0f, (w0 - wy) * waveAmp * 8.0f, 1.0f));

		const float3 viewDir = normalize(-input.WorldPosition.xyz);
		const float ndotv = max(dot(normalWS, viewDir), 0.0f);
		const float fresnel = 0.02f + 0.98f * pow(saturate(1.0f - ndotv), 5.0f);

		const float3 shallowSrgb = float3(0.11f, 0.17f, 0.18f);
		const float3 deepSrgb = float3(0.025f, 0.055f, 0.085f);
		const float3 waterSrgb = lerp(shallowSrgb, deepSrgb, depthT);
		baseAlbedo = StreamLODHost::AlbedoToWorking(waterSrgb);

		const float ndotl = saturate(dot(normalWS, sunDir));
		ambientLight = StreamLODHost::EvaluateAmbientColor(normalWS, input.WorldPosition.xyz);
		const float3 waterBody = (dirLightColor * ndotl + ambientLight) * baseAlbedo;

		const float3 reflDir = reflect(-viewDir, normalWS);
		const float3 skyNormal = normalize(float3(reflDir.xy, max(reflDir.z, 0.15f)));
		const float3 skyReflect = StreamLODHost::EvaluateAmbientColor(skyNormal, input.WorldPosition.xyz);

		const float3 halfVec = normalize(sunDir + viewDir);
		const float spec = pow(saturate(dot(normalWS, halfVec)), 96.0f) * 0.55f;
		const float3 sunSpec = dirLightColor * spec;

		litColor = lerp(waterBody, skyReflect, fresnel * 0.85f) + sunSpec;
		roughness = 0.08f;
		reflectance = float3(0.04f, 0.04f, 0.04f);
	} else {
		// Clean neutral Frame-1 pre-bake fallback (NO fake altitude snow! Real LTEX/TruePBR textures
		// cover 100% of the continent via the 3-tier Near RVT -> Far RVT -> Global Macro Atlas cascade).
		const float camDistXY = length(input.WorldPosition.xy);
		normalWS = (inAtlas && landValid >= 0.1f) ? UnpackWorldNormalRG(nRG) : float3(0.0f, 0.0f, 1.0f);

		const float nCoarse = ValueNoise2D(input.AbsWorldXY * 0.00025f);
		const float nFine = ValueNoise2D(input.AbsWorldXY * 0.00125f);
		const float macroMod = 1.0f + ((nCoarse * 0.65f + nFine * 0.35f) * 2.0f - 1.0f) * MacroNoiseStrength;

		const float submergedT = hasOcean ? saturate((DefaultWaterHeight - rawZ) / 300.0f) : 0.0f;
		const float slopeRock = saturate((0.84f - normalWS.z) * 3.0f);
		float3 earthBase = lerp(float3(0.24f, 0.22f, 0.18f), float3(0.26f, 0.26f, 0.27f), slopeRock);
		earthBase = lerp(earthBase, float3(0.05f, 0.08f, 0.10f), submergedT);
		float3 vclrTint = vclr.rgb;
#		if defined(LOD_BLENDING)
		if (SharedData::lodBlendingSettings.DisableTerrainVertexColors) {
			vclrTint = float3(1.0f, 1.0f, 1.0f);
		}
#		endif
		float3 rawAlbedo = (landValid < 0.1f)
			? float3(0.05f, 0.08f, 0.10f)
			: saturate(earthBase * macroMod);
		float pbrWeight = 0.0f;

		// 3-Tier Cascaded GPU Terrain Texturing with analytic SampleGrad (0.00 ms horizon fade-out):
		//   Tier 0 (Near RVT):         1x1 cell  (4096u) @ 256/512px -> 8-16u/texel (~22k radius)
		//   Tier 1 (Far/Mid RVT):      2x2 cells (8192u) @ 256px     -> 32u/texel   (~66k-94k radius)
		//   Tier 2 (Global Macro):     100% worldspace   @ 2k/4k px  -> ~192u/texel (0..524,288u+, ZERO fade-out!)
		//   Evaluated top-down to skip lower-tier texture reads wherever a higher tier has 100% coverage.
		if (landValid >= 0.1f) {
			bool hasNearSample = false;
			float nearWeight = 0.0f;
			float3 nearAlbedo = rawAlbedo;
			float3 nearNormalWS = normalWS;
			float nearRoughness = roughness;
			float nearAO = ao;
			float nearPbrWeight = 0.0f;

			if ((TerrainFlags & kTerrainFlagEnableNearRvt) != 0u &&
				NearRvtGridWidth > 0u && NearRvtGridHeight > 0u) {
				const float nearFade = (NearRvtInvFadeWidth > 0.0f)
					? saturate(1.0f - (camDistXY - NearRvtFadeStart) * NearRvtInvFadeWidth)
					: 1.0f;
				if (nearFade > 0.001f) {
					const float2 nearTileFloat = (input.AbsWorldXY - NearRvtWorldOrigin) * NearRvtInvTileWorldSize;
					const int2 nearTileCoord = int2(floor(nearTileFloat));
					if (nearTileCoord.x >= 0 && nearTileCoord.y >= 0 &&
						(uint)nearTileCoord.x < NearRvtGridWidth && (uint)nearTileCoord.y < NearRvtGridHeight) {
						const uint nearSlice = TexNearRvtIndirection.Load(int3(nearTileCoord, 0));
						if (nearSlice != kRvtInvalidSlice) {
							const float2 nearFrac = saturate(nearTileFloat - float2(nearTileCoord));
							const float2 nearSliceUV = nearFrac * NearRvtInnerUvScale + NearRvtInnerUvBias;
							const float2 nearDdxUV = ddxWorld * NearRvtUvPerWorldUnit;
							const float2 nearDdyUV = ddyWorld * NearRvtUvPerWorldUnit;

							const float4 nAlb = TexNearRvtAlbedo.SampleGrad(
								LinearSampler,
								float3(nearSliceUV, (float)nearSlice),
								nearDdxUV,
								nearDdyUV);
							const float4 nNR = TexNearRvtNormalRough.SampleGrad(
								LinearSampler,
								float3(nearSliceUV, (float)nearSlice),
								nearDdxUV,
								nearDdyUV);

							nearAlbedo = nAlb.rgb;
							nearPbrWeight = saturate(nAlb.a);
							nearNormalWS = UnpackWorldNormalRG(nNR.rg);
							nearRoughness = saturate(nNR.b);
							nearAO = max(saturate(nNR.a), 0.25f);
							nearWeight = nearFade;
							hasNearSample = true;
						}
					}
				}
			}

			bool hasFarSample = false;
			float farWeight = 0.0f;
			float3 farAlbedo = rawAlbedo;
			float3 farNormalWS = normalWS;
			float farRoughness = roughness;
			float farAO = ao;
			float farPbrWeight = 0.0f;

			if ((!hasNearSample || nearWeight < 0.999f) &&
				(TerrainFlags & kTerrainFlagEnableRvt) != 0u &&
				RvtGridWidth > 0u && RvtGridHeight > 0u) {
				const float farFade = (RvtInvFadeWidth > 0.0f)
					? saturate(1.0f - (camDistXY - RvtFadeStart) * RvtInvFadeWidth)
					: 1.0f;
				if (farFade > 0.001f) {
					const float2 tileFloat = (input.AbsWorldXY - RvtWorldOrigin) * RvtInvTileWorldSize;
					const int2 tileCoord = int2(floor(tileFloat));
					if (tileCoord.x >= 0 && tileCoord.y >= 0 &&
						(uint)tileCoord.x < RvtGridWidth && (uint)tileCoord.y < RvtGridHeight) {
						const uint sliceIndex = TexRvtIndirection.Load(int3(tileCoord, 0));
						if (sliceIndex != kRvtInvalidSlice) {
							const float2 tileFrac = saturate(tileFloat - float2(tileCoord));
							const float2 sliceUV = tileFrac * RvtInnerUvScale + RvtInnerUvBias;
							const float2 ddxUV = ddxWorld * RvtUvPerWorldUnit;
							const float2 ddyUV = ddyWorld * RvtUvPerWorldUnit;

							const float4 rvtAlb = TexRvtAlbedo.SampleGrad(
								LinearSampler,
								float3(sliceUV, (float)sliceIndex),
								ddxUV,
								ddyUV);
							const float4 rvtNR = TexRvtNormalRough.SampleGrad(
								LinearSampler,
								float3(sliceUV, (float)sliceIndex),
								ddxUV,
								ddyUV);

							farAlbedo = rvtAlb.rgb;
							farPbrWeight = saturate(rvtAlb.a);
							farNormalWS = UnpackWorldNormalRG(rvtNR.rg);
							farRoughness = saturate(rvtNR.b);
							farAO = max(saturate(rvtNR.a), 0.25f);
							farWeight = farFade;
							hasFarSample = true;
						}
					}
				}
			}

			// Tier 2: Whole-Worldspace Global Macro Atlas (sampled only where Near+Far don't cover 100%).
			const float baseNeed = (1.0f - nearWeight) * (1.0f - farWeight);
			if (baseNeed > 0.001f && (TerrainFlags & kTerrainFlagEnableMacroAtlas) != 0u && inAtlas) {
				const float2 macroUV = saturate((input.AbsWorldXY - AtlasWorldMin) * AtlasInvWorldSize);
				const float2 macroDdx = ddxWorld * AtlasInvWorldSize;
				const float2 macroDdy = ddyWorld * AtlasInvWorldSize;

				const float4 mAlb = TexMacroAlbedo.SampleGrad(LinearSampler, macroUV, macroDdx, macroDdy);
				const float4 mNR = TexMacroNormalRough.SampleGrad(LinearSampler, macroUV, macroDdx, macroDdy);
				// Baked chunks always write AO >= 0.25; cleared unbaked chunks have alpha == 0.0.
				const float macroValid = smoothstep(0.04f, 0.22f, mNR.a);
				if (macroValid > 0.001f) {
					const float3 mNormalWS = UnpackWorldNormalRG(mNR.rg);
					rawAlbedo = lerp(rawAlbedo, mAlb.rgb, macroValid);
					pbrWeight = lerp(pbrWeight, saturate(mAlb.a), macroValid);
					normalWS = normalize(lerp(normalWS, mNormalWS, macroValid));
					roughness = lerp(roughness, saturate(mNR.b), macroValid);
					ao = lerp(ao, max(saturate(mNR.a), 0.25f), macroValid);
				}
			}

			// Composite Tier 1 (Far RVT) and Tier 0 (Near RVT) cleanly over Tier 2 Macro Atlas.
			if (hasFarSample) {
				rawAlbedo = lerp(rawAlbedo, farAlbedo, farWeight);
				pbrWeight = lerp(pbrWeight, farPbrWeight, farWeight);
				normalWS = normalize(lerp(normalWS, farNormalWS, farWeight));
				roughness = lerp(roughness, farRoughness, farWeight);
				ao = lerp(ao, farAO, farWeight);
			}
			if (hasNearSample) {
				rawAlbedo = lerp(rawAlbedo, nearAlbedo, nearWeight);
				pbrWeight = lerp(pbrWeight, nearPbrWeight, nearWeight);
				normalWS = normalize(lerp(normalWS, nearNormalWS, nearWeight));
				roughness = lerp(roughness, nearRoughness, nearWeight);
				ao = lerp(ao, nearAO, nearWeight);
			}

			// Dual-frequency world-XYZ procedural steep-slope cliff crag & snow micro-grain breakup:
			// prevents vertical UV stretching on steep mountain slopes and gives sunlit snow crests
			// crisp tactile relief, smoothly Nyquist-attenuated with distance & pixel footprint.
			const float aboveWaterMask = hasOcean ? saturate((rawZ - DefaultWaterHeight + 32.0f) / 96.0f) : 1.0f;
			const float microStrength = MicroDetailStrength * aboveWaterMask;
			if (microStrength > 0.001f && camDist < 120000.0f) {
				const float pixelFootprint = max(length(ddxWorld), length(ddyWorld));
				const float fadeMed = saturate(1.0f - (camDist - 24000.0f) / 96000.0f) *
					saturate(1.0f - pixelFootprint / 400.0f);
				const float fadeFine = saturate(1.0f - (camDist - 10000.0f) / 18000.0f) *
					saturate(1.0f - pixelFootprint / 48.0f);

				if (fadeMed > 0.001f) {
					const float steepness = saturate((0.88f - normalWS.z) / 0.45f);
					const float minCh = min(rawAlbedo.r, min(rawAlbedo.g, rawAlbedo.b));
					const float snowiness = saturate((minCh - 0.48f) / 0.25f) *
						saturate(1.0f - abs(rawAlbedo.r - rawAlbedo.b) * 3.0f);

					// Octave 1 (~140u crags + height-modulated cliff strata for zero vertical stretching)
					const float2 pMed = input.AbsWorldXY * 0.0072f + float2(rawZ * 0.0048f, -rawZ * 0.0036f);
					const float3 gMed = ValueNoise2DGrad(pMed);
					const float diagCoord = dot(input.AbsWorldXY, float2(0.7071f, 0.7071f));
					const float3 gStrata = ValueNoise2DGrad(float2(diagCoord * 0.0045f, rawZ * 0.016f));

					// Octave 2 (~34u fine scree & snow micro-grain)
					float3 gFine = float3(0.5f, 0.0f, 0.0f);
					if (fadeFine > 0.001f) {
						const float2 pFine = input.AbsWorldXY * 0.029f + float2(-rawZ * 0.018f, rawZ * 0.021f);
						gFine = ValueNoise2DGrad(pFine);
					}

					const float detailMed = (gMed.x * 2.0f - 1.0f) * 0.65f + (gStrata.x * 2.0f - 1.0f) * 0.35f * steepness;
					const float detailFine = (gFine.x * 2.0f - 1.0f) * fadeFine;
					const float combinedVal = detailMed * fadeMed + detailFine * 0.55f;

					// Project horizontal & vertical strata gradient orthogonally onto terrain tangent plane.
					const float rockNormalAmp = lerp(0.10f, 0.48f, steepness);
					const float snowNormalAmp = lerp(0.14f, 0.24f, steepness) * snowiness;
					const float totalNormalAmp = (rockNormalAmp + snowNormalAmp) * microStrength;

					const float2 gradXY = gMed.yz * (0.65f * fadeMed) + gFine.yz * (0.45f * fadeFine);
					const float strataGradZ = gStrata.z * (0.55f * steepness * fadeMed);
					const float3 rawPert = float3(gradXY.x, gradXY.y, strataGradZ);
					const float3 tangentPert = rawPert - normalWS * dot(rawPert, normalWS);
					normalWS = normalize(normalWS + tangentPert * totalNormalAmp);
					normalWS.z = max(normalWS.z, 0.05f);
					normalWS = normalize(normalWS);

					// Subtle crevice/ridge albedo contrast on cliffs & crystalline roughness breakup on snow.
					const float albedoAmp = (0.04f + 0.09f * steepness - 0.03f * snowiness) * microStrength;
					rawAlbedo = saturate(rawAlbedo * (1.0f + combinedVal * albedoAmp));
					const float roughDelta = (detailFine * (0.06f + 0.08f * snowiness) - detailMed * 0.04f * steepness * fadeMed) * microStrength;
					roughness = saturate(roughness + roughDelta);
				}
			}
		}

		const bool debugCellMode = (FogFarColorAndDebug.w > 0.5f);
		if (debugCellMode) {
			rawAlbedo = DebugTerrainColor(StreamLODWorldToCell(input.AbsWorldXY), RingLevel);
		}

		// Match active Lighting.hlsl terrain albedo & VCLR decode per pixel across TruePBR and non-PBR layers:
		//   - Non-PBR: DiffuseToWorking(rawAlbedo) * SRGBToWorking(vclr / max(r, g, b))
		//   - TruePBR: SRGBToWorking(rawAlbedo) * PBRVertexColorToLinear(vclr) with TruePBR VertexAOStrength
		//   - RMAOS AO attenuates ambient/indirect light only (never crushing direct sunlight).
		const float3 vanillaBase = StreamLODHost::AlbedoToWorking(rawAlbedo);
		if (debugCellMode) {
			baseAlbedo = vanillaBase;
		} else {
			const float3 pbrBase = StreamLODHost::PbrAlbedoToWorking(rawAlbedo);

			const float vMax = max(max(vclrTint.r, vclrTint.g), vclrTint.b);
			const float3 normVclr = (vMax > 1e-4f) ? (vclrTint / vMax) : float3(1.0f, 1.0f, 1.0f);
			const float3 nonPbrVC = StreamLODHost::VertexColorToWorking(normVclr);
			const float3 nonPbrAlbedo = vanillaBase * nonPbrVC;

#		if defined(STREAMLOD_HOST_CS_COLOR_MANAGEMENT) && defined(TRUE_PBR)
			float3 pbrVC = ColorManagement::PBRVertexColorToLinear(vclrTint);
			const float pbrVAO = max(max(pbrVC.x, pbrVC.y), pbrVC.z);
			pbrVC = (pbrVAO == 0.0f)
				? float3(1.0f, 1.0f, 1.0f)
				: pbrVC * lerp(1.0f / max(pbrVAO, 0.001f), 1.0f, SharedData::truePBRSettings.VertexAOStrength);
			pbrVC = Color::LinearSRGBToWorking(pbrVC);
			const float3 pbrAlbedo = Color::LinearToPBRMaterial(Color::PBRMaterialToLinear(pbrBase) * pbrVC);
#		else
			const float3 pbrAlbedo = pbrBase * nonPbrVC;
#		endif

			baseAlbedo = lerp(nonPbrAlbedo, pbrAlbedo, pbrWeight);
		}

#		if defined(LOD_BLENDING)
		baseAlbedo = pow(max(abs(baseAlbedo), float3(1e-5f, 1e-5f, 1e-5f)), max(SharedData::lodBlendingSettings.LODTerrainGamma, 0.01f)) *
			SharedData::lodBlendingSettings.LODTerrainBrightness;
#		endif

		// M6 host parity: live seasonal/blizzard SnowCover + open-sky weather rain wetness.
		if (!debugCellMode && landValid >= 0.1f) {
			const float3 absTerrainPos = float3(input.AbsWorldXY.x, input.AbsWorldXY.y, rawZ);
			StreamLODHost::ApplyDistantTerrainSnowCover(
				input.WorldPosition.xyz,
				absTerrainPos,
				normalWS,
				camDist,
				baseAlbedo,
				normalWS,
				roughness);
			StreamLODHost::ApplyDistantWetness(
				input.WorldPosition.xyz,
				normalWS,
				camDist,
				baseAlbedo,
				roughness,
				reflectance);
		}

		const float ndotl = saturate(dot(normalWS, sunDir));
		ambientLight = StreamLODHost::EvaluateAmbientColor(normalWS, input.WorldPosition.xyz);
		litColor = (dirLightColor * ndotl + ambientLight * ao) * baseAlbedo;

		// Lightweight GGX wet-film sunlight sheen when rain wetness is active (zero ALU when dry).
		if (reflectance.r > 0.001f && ndotl > 0.001f) {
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
			const float3 fresnel = reflectance + (1.0f - reflectance) * pow(saturate(1.0f - vdoth), 5.0f);
			directSpecular = StreamLODSanitizeColor(dirLightColor * (ggxD * ggxVis * ndotl) * fresnel);
		}
	}

#		if !defined(DEFERRED)
	litColor += directSpecular;
	// Forward / water-reflection pass applies weather fog + Exponential Height Fog directly.
	// Deferred passes intentionally omit fog here (matching Lighting.hlsl) because the host's
	// post-deferred atmospheric pass applies fog once using depth (preventing double-fog!).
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
	psout.Specular = float4(StreamLODSanitizeColor(StreamLODHost::EncodeScene(StreamLODSanitizeColor(directSpecular))), 1.0f);
	psout.Reflectance = float4(StreamLODSanitizeColor(reflectance), 1.0f);

	const float3 ambientContribution = StreamLODSanitizeColor(ambientLight * ao * baseAlbedo);
	const float masksZ = StreamLODSanitizeScalar(Color::RGBToYCoCg(ambientContribution).x, 0.0f);
	psout.Masks = float4(0.0f, 0.0f, masksZ, 1.0f);
	psout.Masks2 = float4(0.0f, 0.0f, 0.0f, 1.0f);
#		endif

	return psout;
}

#	endif // DEPTH_ONLY

#endif // PSHADER
