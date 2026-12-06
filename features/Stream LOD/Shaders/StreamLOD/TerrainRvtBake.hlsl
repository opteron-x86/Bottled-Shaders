// ============================================================================
// StreamLOD Milestone 2 — GPU Runtime Virtual Texture (RVT) Physical Page Baker
// ----------------------------------------------------------------------------
// Renders one landscape quadrant (2048 x 2048 world units, plus seamless tile
// border gutters) into a physical RVT slice MRT:
//   SV_Target0 (R8G8B8A8_UNORM): Pure blended sRGB Albedo (RGB) + TruePBR weight (A)
//                                (VCLR is applied live in TerrainClipmap.hlsl so
//                                DisableTerrainVertexColors & TruePBR VertexAOStrength
//                                match active cells without rebaking RVT!)
//   SV_Target1 (R8G8B8A8_UNORM): Packed World-Space Normal XY (RG = n*0.5+0.5),
//                                Roughness (B), Ambient Occlusion (A)
//
// Blends all 4 quadrant LTEX layers (Diffuse + Tangent Normal + optional
// TruePBR RMAOS) using `TexSplatWeights`, optionally applying Deliot & Heitz
// 2-tap height-aware stochastic UV breakup (bit 16 of LayerFlagsMask, matching
// Terrain Variation at 0.00 ms per-frame cost), macro world normal (`VNML`),
// and subtle dual-octave macro breakup noise.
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
	uint LayerFlagsMask;         // bits 0..3: valid, 4..7: isTruePbr, 8..11: hasNormal, 12..15: hasRmaos, 16: stochasticTiling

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

// Deliot & Heitz 2-tap skewed hex-lattice stochastic UV offsets (matching TerrainVariation.hlsli).
// Uses analytic ddx/ddy gradients via SampleGrad so mip selection stays 100% seamless across hex edges.
static const float kStochasticHeightInfluence = 0.3f;
static const float kStochasticLatticeScale = 0.75f;
static const float kStochasticWrapPeriod = 4096.0f;
static const float kStochasticTapSwapFade = 0.1f;
static const float kStochasticDominanceGuard = 0.02f;

struct StochasticTapOffsets
{
	float2 offset1;
	float2 offset2;
	float tap1Weight;
};

float2 HashStochastic2D(float2 s)
{
	s = frac(s * float2(1271.5151f, 3337.8237f));
	s += dot(s, s.yx + 19.19f);
	return frac((s.xx + s.yy) * s.yx);
}

float2 WrapStochasticCell(float2 cell)
{
	return cell - kStochasticWrapPeriod * floor(cell / kStochasticWrapPeriod);
}

StochasticTapOffsets ComputeStochasticOffsets(float2 uv)
{
	const float2x2 skewMat = float2x2(1.0f, 0.0f, -0.57735027f, 1.15470054f);
	const float2 skewUV = mul(skewMat, uv * kStochasticLatticeScale);
	const float2 vxID = floor(skewUV);
	const float2 f = frac(skewUV);
	const float bz = 1.0f - f.x - f.y;

	float2 c0Cell, c1Cell, c2Cell;
	float c0W, c1W, c2W;
	if (bz > 0.0f) {
		c0Cell = vxID;
		c0W = bz;
		c1Cell = vxID + float2(0.0f, 1.0f);
		c1W = f.y;
		c2Cell = vxID + float2(1.0f, 0.0f);
		c2W = f.x;
	} else {
		c0Cell = vxID + 1.0f;
		c0W = -bz;
		c1Cell = vxID + float2(1.0f, 0.0f);
		c1W = 1.0f - f.y;
		c2Cell = vxID + float2(0.0f, 1.0f);
		c2W = 1.0f - f.x;
	}

	if (c1W > c0W) {
		float2 tc = c0Cell; c0Cell = c1Cell; c1Cell = tc;
		float tw = c0W; c0W = c1W; c1W = tw;
	}
	if (c2W > c0W) {
		float2 tc = c0Cell; c0Cell = c2Cell; c2Cell = tc;
		float tw = c0W; c0W = c2W; c2W = tw;
	}
	if (c2W > c1W) {
		float2 tc = c1Cell; c1Cell = c2Cell; c2Cell = tc;
		float tw = c1W; c1W = c2W; c2W = tw;
	}

	float w1 = saturate(c0W);
	w1 *= w1;
	float w2 = saturate(c1W);
	w2 *= w2;
	const float rankFade = smoothstep(0.0f, kStochasticTapSwapFade, c1W - c2W);
	const float dominanceGuard = smoothstep(0.0f, kStochasticDominanceGuard, c0W - c1W);
	w2 *= lerp(1.0f, rankFade, dominanceGuard);

	StochasticTapOffsets o;
	o.offset1 = HashStochastic2D(WrapStochasticCell(c0Cell));
	o.offset2 = HashStochastic2D(WrapStochasticCell(c1Cell));
	o.tap1Weight = w1 / max(w1 + w2, 1e-6f);
	return o;
}

void SampleAndEvaluateLayer(
	Texture2D<float4> texDiff,
	Texture2D<float4> texNorm,
	Texture2D<float4> texRmaos,
	float2 texUV,
	float2 ddxUv,
	float2 ddyUv,
	bool useStochastic,
	StochasticTapOffsets st,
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

	float4 diffSample;
	float4 normSample = float4(0.5f, 0.5f, 1.0f, 0.0f);
	float4 rmaosSample = float4(0.85f, 0.0f, 1.0f, 0.04f);

	if (useStochastic) {
		const float4 d1 = texDiff.SampleGrad(AnisoWrapSampler, texUV + st.offset1, ddxUv, ddyUv);
		const float4 d2 = texDiff.SampleGrad(AnisoWrapSampler, texUV + st.offset2, ddxUv, ddyUv);
		const float h1 = lerp(dot(d1.rgb, float3(0.2125f, 0.7154f, 0.0721f)), d1.a, step(0.001f, d1.a));
		const float h2 = lerp(dot(d2.rgb, float3(0.2125f, 0.7154f, 0.0721f)), d2.a, step(0.001f, d2.a));
		const float bw1 = st.tap1Weight * (1.0f + kStochasticHeightInfluence * h1);
		const float bw2 = (1.0f - st.tap1Weight) * (1.0f + kStochasticHeightInfluence * h2);
		const float tap1 = bw1 / max(bw1 + bw2, 1e-6f);
		diffSample = lerp(d2, d1, tap1);

		if (hasNormal) {
			const float4 n1 = texNorm.SampleGrad(AnisoWrapSampler, texUV + st.offset1, ddxUv, ddyUv);
			const float4 n2 = texNorm.SampleGrad(AnisoWrapSampler, texUV + st.offset2, ddxUv, ddyUv);
			normSample = lerp(n2, n1, tap1);
		}
		if (isTruePbr && hasRmaos) {
			const float4 r1 = texRmaos.SampleGrad(AnisoWrapSampler, texUV + st.offset1, ddxUv, ddyUv);
			const float4 r2 = texRmaos.SampleGrad(AnisoWrapSampler, texUV + st.offset2, ddxUv, ddyUv);
			rmaosSample = lerp(r2, r1, tap1);
		}
	} else {
		diffSample = texDiff.SampleGrad(AnisoWrapSampler, texUV, ddxUv, ddyUv);
		if (hasNormal) {
			normSample = texNorm.SampleGrad(AnisoWrapSampler, texUV, ddxUv, ddyUv);
		}
		if (isTruePbr && hasRmaos) {
			rmaosSample = texRmaos.SampleGrad(AnisoWrapSampler, texUV, ddxUv, ddyUv);
		}
	}

	outAlbedo = diffSample.rgb;
	outNormalTS = UnpackTangentNormal(normSample, hasNormal);

	if (isTruePbr && hasRmaos) {
		outRoughness = saturate(rmaosSample.r * roughScale + roughOffset);
		// Store raw RMAOS AO (floor 0.25 so corrupt black AO maps never crush ambient);
		// TerrainClipmap.hlsl applies AO to ambient/indirect light only, matching Lighting.hlsl.
		outAO = max(saturate(rmaosSample.b), 0.25f);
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
	// Compute analytic UV derivatives unconditionally before any stochastic offset or layer branch.
	const float2 texUV = float2(input.AbsWorldXY.x, -input.AbsWorldXY.y) * UvScalePerWorldUnit;
	const float2 ddxUv = ddx(texUV);
	const float2 ddyUv = ddy(texUV);

	float4 w = TexSplatWeights.Sample(LinearClampSampler, splatUV);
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

	const bool useStochastic = ((LayerFlagsMask >> 16u) & 1u) != 0u;
	StochasticTapOffsets st = (StochasticTapOffsets)0;
	if (useStochastic) {
		st = ComputeStochasticOffsets(texUV);
	}

	float3 blendedAlbedo = float3(0.0f, 0.0f, 0.0f);
	float3 blendedNts = float3(0.0f, 0.0f, 0.0f);
	float blendedRough = 0.0f;
	float blendedAO = 0.0f;

	[branch] if (w.x > 1e-4f) {
		float3 alb; float3 nts; float rgh; float ao;
		SampleAndEvaluateLayer(TexDiffuse0, TexNormal0, TexRmaos0, texUV, ddxUv, ddyUv, useStochastic, st, 0u,
			LayerRoughnessScale.x, LayerRoughnessOffset.x, LayerSpecExponent.x, alb, nts, rgh, ao);
		blendedAlbedo += alb * w.x;
		blendedNts += nts * w.x;
		blendedRough += rgh * w.x;
		blendedAO += ao * w.x;
	}
	[branch] if (w.y > 1e-4f) {
		float3 alb; float3 nts; float rgh; float ao;
		SampleAndEvaluateLayer(TexDiffuse1, TexNormal1, TexRmaos1, texUV, ddxUv, ddyUv, useStochastic, st, 1u,
			LayerRoughnessScale.y, LayerRoughnessOffset.y, LayerSpecExponent.y, alb, nts, rgh, ao);
		blendedAlbedo += alb * w.y;
		blendedNts += nts * w.y;
		blendedRough += rgh * w.y;
		blendedAO += ao * w.y;
	}
	[branch] if (w.z > 1e-4f) {
		float3 alb; float3 nts; float rgh; float ao;
		SampleAndEvaluateLayer(TexDiffuse2, TexNormal2, TexRmaos2, texUV, ddxUv, ddyUv, useStochastic, st, 2u,
			LayerRoughnessScale.z, LayerRoughnessOffset.z, LayerSpecExponent.z, alb, nts, rgh, ao);
		blendedAlbedo += alb * w.z;
		blendedNts += nts * w.z;
		blendedRough += rgh * w.z;
		blendedAO += ao * w.z;
	}
	[branch] if (w.w > 1e-4f) {
		float3 alb; float3 nts; float rgh; float ao;
		SampleAndEvaluateLayer(TexDiffuse3, TexNormal3, TexRmaos3, texUV, ddxUv, ddyUv, useStochastic, st, 3u,
			LayerRoughnessScale.w, LayerRoughnessOffset.w, LayerSpecExponent.w, alb, nts, rgh, ao);
		blendedAlbedo += alb * w.w;
		blendedNts += nts * w.w;
		blendedRough += rgh * w.w;
		blendedAO += ao * w.w;
	}

	const float ntsLenSq = dot(blendedNts, blendedNts);
	blendedNts = (ntsLenSq > 1e-6f) ? (blendedNts * rsqrt(ntsLenSq)) : float3(0.0f, 0.0f, 1.0f);

	// Subtle dual-octave macro breakup noise (keep VCLR live in TerrainClipmap.hlsl for exact active parity).
	const float nCoarse = ValueNoise2D(input.AbsWorldXY * 0.00035f);
	const float nFine = ValueNoise2D(input.AbsWorldXY * 0.0016f);
	const float macroMod = 1.0f + ((nCoarse * 0.65f + nFine * 0.35f) * 2.0f - 1.0f) * MacroNoiseStrength;
	blendedAlbedo = saturate(blendedAlbedo * macroMod);

	// Pack exact splat-weighted TruePBR layer fraction in Albedo.a so TerrainClipmap.hlsl matches
	// active Lighting.hlsl's exact TruePBR vs non-PBR albedo & VCLR decode per pixel.
	const float4 pbrMask = float4(
		(float)((LayerFlagsMask >> 4u) & 1u),
		(float)((LayerFlagsMask >> 5u) & 1u),
		(float)((LayerFlagsMask >> 6u) & 1u),
		(float)((LayerFlagsMask >> 7u) & 1u));
	const float pbrWeight = saturate(dot(w, pbrMask));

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

	psout.Albedo = float4(blendedAlbedo, pbrWeight);
	psout.NormalRoughnessAO = float4(worldN.xy * 0.5f + 0.5f, saturate(blendedRough), saturate(blendedAO));
	return psout;
}

#endif // PSHADER
