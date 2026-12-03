// ============================================================================
// StreamLOD Milestone 2 — GPU Runtime Virtual Texture (RVT) Physical Page Baker
// ----------------------------------------------------------------------------
// Renders one landscape quadrant (2048 x 2048 world units, plus seamless tile
// border gutters) into a physical RVT slice MRT:
//   SV_Target0 (R8G8B8A8_UNORM): Baked sRGB Albedo (RGB) + 1.0 (A)
//   SV_Target1 (R8G8B8A8_UNORM): Packed World-Space Normal XY (RG = n*0.5+0.5),
//                                Roughness (B), Ambient Occlusion (A)
//
// Blends all 4 quadrant LTEX layers (Diffuse + Tangent Normal + optional
// TruePBR RMAOS) using `TexSplatWeights`, modulates with `VCLR` vertex colors
// and macro world normal (`VNML`), and adds subtle dual-octave macro breakup
// noise to eliminate open-tundra tiling.
// ============================================================================

// Byte-for-byte match with `streamlod::adapter::TerrainRvtBakeCB` (160 bytes).
cbuffer RvtBakeParams : register(b0)
{
	float2 NdcMin;               // Bottom-left NDC of this quadrant rect inside target slice [-1..1]
	float2 NdcMax;               // Top-right NDC of this quadrant rect inside target slice [-1..1]

	float2 WorldMin;             // Absolute world XY at NdcMin
	float2 WorldSize;            // Absolute world XY span from NdcMin to NdcMax

	float2 AtlasWorldMin;        // (minCell.x * 4096, minCell.y * 4096)
	float2 AtlasInvWorldSize;    // (1 / worldExtentX, 1 / worldExtentY)

	float2 AtlasTexSize;         // (atlas.width, atlas.height)
	float2 AtlasInvTexSize;      // (1 / atlas.width, 1 / atlas.height)

	float2 SplatUvMin;           // Clipped quadrant min texel-center UV in unshared 9x9 TexSplatWeights
	float2 SplatUvMax;           // Clipped quadrant max texel-center UV in unshared 9x9 TexSplatWeights

	float2 SplatTexSize;         // (atlas.splatWidth, atlas.splatHeight) [reserved/layout-compat]
	float2 SplatInvTexSize;      // (1 / atlas.splatWidth, 1 / atlas.splatHeight) [reserved/layout-compat]

	float UvScalePerWorldUnit;   // textureRepeatsPerCell / 4096.0 (default 24.0 / 4096.0)
	float DetailNormalStrength;  // Tangent-space detail normal blend strength (default 0.75)
	float MacroNoiseStrength;    // Subtle tiling breakup amplitude (default 0.06)
	uint LayerFlagsMask;         // bits 0..3: valid, 4..7: isTruePbr, 8..11: hasNormal, 12..15: hasRmaos

	float4 LayerRoughnessScale;  // Per-layer TruePBR roughness scale
	float4 LayerRoughnessOffset; // Per-layer TruePBR roughness offset
	float4 LayerSpecExponent;    // Per-layer vanilla specular exponent (fallback roughness shaping)
};

struct VS_OUTPUT
{
	float4 Position : SV_POSITION0;
	float2 AbsWorldXY : TEXCOORD0;
	float2 QuadUv : TEXCOORD1;
};

#ifdef VSHADER

static const float2 kQuadUv[6] = {
	float2(0.0f, 0.0f),
	float2(1.0f, 0.0f),
	float2(1.0f, 1.0f),
	float2(0.0f, 0.0f),
	float2(1.0f, 1.0f),
	float2(0.0f, 1.0f)
};

VS_OUTPUT main(uint vertexID : SV_VertexID)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	const float2 uv = kQuadUv[vertexID % 6u];

	// Note: D3D11 RTV texture coordinate V=0 is NDC Y=+1 (top) and V=1 is NDC Y=-1 (bottom).
	// `NdcMin` / `NdcMax` are mapped by C++ so UV=(0,0) maps to WorldMin (SW) and UV=(1,1) to
	// WorldMin+WorldSize (NE) with V=0 corresponding to North or South consistently with TerrainClipmap.
	const float2 ndc = lerp(NdcMin, NdcMax, uv);
	vsout.Position = float4(ndc.x, ndc.y, 0.5f, 1.0f);
	vsout.AbsWorldXY = WorldMin + uv * WorldSize;
	vsout.QuadUv = uv;
	return vsout;
}

#endif // VSHADER

#ifdef PSHADER

SamplerState AnisoWrapSampler : register(s0);
SamplerState LinearClampSampler : register(s1);

// 4-layer quadrant LTEX material textures (diffuse, tangent normal, optional TruePBR RMAOS)
Texture2D<float4> TexDiffuse0 : register(t0);
Texture2D<float4> TexDiffuse1 : register(t1);
Texture2D<float4> TexDiffuse2 : register(t2);
Texture2D<float4> TexDiffuse3 : register(t3);

Texture2D<float4> TexNormal0 : register(t4);
Texture2D<float4> TexNormal1 : register(t5);
Texture2D<float4> TexNormal2 : register(t6);
Texture2D<float4> TexNormal3 : register(t7);

Texture2D<float4> TexRmaos0 : register(t8);
Texture2D<float4> TexRmaos1 : register(t9);
Texture2D<float4> TexRmaos2 : register(t10);
Texture2D<float4> TexRmaos3 : register(t11);

// Worldspace terrain atlas maps
Texture2D<float4> TexSplatWeights : register(t12);
Texture2D<float4> TexVertexColor : register(t13);
Texture2D<float2> TexWorldNormal : register(t14);

struct PS_OUTPUT
{
	float4 Albedo : SV_Target0;
	float4 NormalRoughnessAO : SV_Target1;
};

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

float3 UnpackWorldNormalRG(float2 rg)
{
	const float2 xy = rg * 2.0f - 1.0f;
	const float nz = sqrt(saturate(1.0f - dot(xy, xy)));
	return normalize(float3(xy.x, xy.y, max(nz, 0.05f)));
}

float3 UnpackTangentNormal(float4 nSample, bool hasNormal)
{
	if (!hasNormal) {
		return float3(0.0f, 0.0f, 1.0f);
	}
	const float2 xy = nSample.xy * 2.0f - 1.0f;
	const float z = sqrt(saturate(1.0f - dot(xy, xy)));
	return normalize(float3(xy.x, xy.y, max(z, 0.05f)));
}

void EvaluateLayer(
	float4 diffSample,
	float4 normSample,
	float4 rmaosSample,
	uint layerIdx,
	float roughScale,
	float roughOffset,
	float specExp,
	out float3 outAlbedo,
	out float3 outNormalTS,
	out float outRoughness,
	out float outAO)
{
	const bool isTruePbr = ((LayerFlagsMask >> (4u + layerIdx)) & 1u) != 0u;
	const bool hasNormal = ((LayerFlagsMask >> (8u + layerIdx)) & 1u) != 0u;
	const bool hasRmaos = ((LayerFlagsMask >> (12u + layerIdx)) & 1u) != 0u;

	outAlbedo = diffSample.rgb;
	outNormalTS = UnpackTangentNormal(normSample, hasNormal);

	if (isTruePbr && hasRmaos) {
		outRoughness = saturate(rmaosSample.r * roughScale + roughOffset);
		outAO = lerp(0.55f, 1.0f, saturate(rmaosSample.b));
	} else {
		// Vanilla Skyrim landscape textures store specular mask in normal map alpha.
		const float specMask = hasNormal ? saturate(normSample.a) : 0.1f;
		const float expFactor = saturate(specExp / 80.0f);
		outRoughness = saturate(lerp(0.94f, 0.45f, specMask * (0.5f + 0.5f * expFactor)));
		outAO = 1.0f;
	}
}

PS_OUTPUT main(VS_OUTPUT input)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;

	const float2 normAtlas = (input.AbsWorldXY - AtlasWorldMin) * AtlasInvWorldSize;
	const float2 atlasUV = (saturate(normAtlas) * (AtlasTexSize - 1.0f) + 0.5f) * AtlasInvTexSize;

	// Each quadrant owns an unshared 9x9 splat texel block; interpolate directly between
	// the clipped quadrant's exact texel-center UV bounds [SplatUvMin..SplatUvMax].
	const float2 splatUV = lerp(SplatUvMin, SplatUvMax, input.QuadUv);

	// Skyrim landscape UV convention: +U = East (+X), +V = South (-Y).
	const float2 texUV = float2(input.AbsWorldXY.x, -input.AbsWorldXY.y) * UvScalePerWorldUnit;

	// Sample all textures unconditionally (hardware computes exact anisotropic/trilinear mips).
	const float4 d0 = TexDiffuse0.Sample(AnisoWrapSampler, texUV);
	const float4 d1 = TexDiffuse1.Sample(AnisoWrapSampler, texUV);
	const float4 d2 = TexDiffuse2.Sample(AnisoWrapSampler, texUV);
	const float4 d3 = TexDiffuse3.Sample(AnisoWrapSampler, texUV);

	const float4 n0 = TexNormal0.Sample(AnisoWrapSampler, texUV);
	const float4 n1 = TexNormal1.Sample(AnisoWrapSampler, texUV);
	const float4 n2 = TexNormal2.Sample(AnisoWrapSampler, texUV);
	const float4 n3 = TexNormal3.Sample(AnisoWrapSampler, texUV);

	const float4 r0 = TexRmaos0.Sample(AnisoWrapSampler, texUV);
	const float4 r1 = TexRmaos1.Sample(AnisoWrapSampler, texUV);
	const float4 r2 = TexRmaos2.Sample(AnisoWrapSampler, texUV);
	const float4 r3 = TexRmaos3.Sample(AnisoWrapSampler, texUV);

	float4 w = TexSplatWeights.Sample(LinearClampSampler, splatUV);
	const float4 vclr = TexVertexColor.Sample(LinearClampSampler, atlasUV);
	const float2 macroNormalRG = TexWorldNormal.Sample(LinearClampSampler, atlasUV);

	// Mask weights to valid material slots and re-normalize safely (zero-black-hole guarantee).
	const float4 validMask = float4(
		(float)((LayerFlagsMask >> 0u) & 1u),
		(float)((LayerFlagsMask >> 1u) & 1u),
		(float)((LayerFlagsMask >> 2u) & 1u),
		(float)((LayerFlagsMask >> 3u) & 1u));
	w *= validMask;
	const float wSum = w.x + w.y + w.z + w.w;
	if (wSum > 1e-4f) {
		w /= wSum;
	} else if (validMask.x > 0.5f) {
		w = float4(1.0f, 0.0f, 0.0f, 0.0f);
	} else if (validMask.y > 0.5f) {
		w = float4(0.0f, 1.0f, 0.0f, 0.0f);
	} else if (validMask.z > 0.5f) {
		w = float4(0.0f, 0.0f, 1.0f, 0.0f);
	} else {
		w = float4(0.0f, 0.0f, 0.0f, 1.0f);
	}

	float3 alb0, alb1, alb2, alb3;
	float3 nts0, nts1, nts2, nts3;
	float rough0, rough1, rough2, rough3;
	float ao0, ao1, ao2, ao3;

	EvaluateLayer(d0, n0, r0, 0u, LayerRoughnessScale.x, LayerRoughnessOffset.x, LayerSpecExponent.x, alb0, nts0, rough0, ao0);
	EvaluateLayer(d1, n1, r1, 1u, LayerRoughnessScale.y, LayerRoughnessOffset.y, LayerSpecExponent.y, alb1, nts1, rough1, ao1);
	EvaluateLayer(d2, n2, r2, 2u, LayerRoughnessScale.z, LayerRoughnessOffset.z, LayerSpecExponent.z, alb2, nts2, rough2, ao2);
	EvaluateLayer(d3, n3, r3, 3u, LayerRoughnessScale.w, LayerRoughnessOffset.w, LayerSpecExponent.w, alb3, nts3, rough3, ao3);

	float3 blendedAlbedo = alb0 * w.x + alb1 * w.y + alb2 * w.z + alb3 * w.w;
	const float3 blendedNts = normalize(nts0 * w.x + nts1 * w.y + nts2 * w.z + nts3 * w.w);
	const float blendedRough = rough0 * w.x + rough1 * w.y + rough2 * w.z + rough3 * w.w;
	const float blendedAO = ao0 * w.x + ao1 * w.y + ao2 * w.z + ao3 * w.w;

	// Modulate with Skyrim VCLR vertex colors and subtle dual-octave macro breakup noise.
	const float nCoarse = ValueNoise2D(input.AbsWorldXY * 0.00035f);
	const float nFine = ValueNoise2D(input.AbsWorldXY * 0.0016f);
	const float macroMod = 1.0f + ((nCoarse * 0.65f + nFine * 0.35f) * 2.0f - 1.0f) * MacroNoiseStrength;
	blendedAlbedo = saturate(blendedAlbedo * vclr.rgb * macroMod);

	// Combine tangent-space detail normal with macro VNML world normal in Skyrim's
	// East (+X) / North (+Y) / Up (+Z) basis (where +V = South = -Y).
	const float3 macroN = UnpackWorldNormalRG(macroNormalRG);
	const float3 rawTangent = float3(macroN.z, 0.0f, -macroN.x);
	const float3 tangent = (dot(rawTangent, rawTangent) > 1e-5f)
		? normalize(rawTangent)
		: float3(1.0f, 0.0f, 0.0f);
	const float3 south = -normalize(cross(macroN, tangent));

	float3 worldN = normalize(
		tangent * (blendedNts.x * DetailNormalStrength) +
		south * (blendedNts.y * DetailNormalStrength) +
		macroN * max(0.05f, blendedNts.z));
	worldN.z = max(worldN.z, 0.05f);
	worldN = normalize(worldN);

	psout.Albedo = float4(blendedAlbedo, 1.0f);
	psout.NormalRoughnessAO = float4(worldN.xy * 0.5f + 0.5f, saturate(blendedRough), saturate(blendedAO));
	return psout;
}

#endif // PSHADER
