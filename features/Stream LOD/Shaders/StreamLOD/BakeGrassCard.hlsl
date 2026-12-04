// ============================================================================
// StreamLOD Milestone 7 — Offscreen GPU 3D-NIF Orthographic Grass Card Baker
// ----------------------------------------------------------------------------
// Bakes each active `GRAS` species' ACTUAL 3D NIF mesh (exact vertices, real
// UVs including Complex Grass `V=[0..0.5]` & multi-plant sprite sheets, real
// vertex colors, and exact alpha-test) from 2 orthogonal views (0° left half,
// 90° right half) into a 2x supersampled 512x512 target, then resolves + builds
// a midline-isolated, edge-bled, non-bloating mip chain into a 256x256 slice.
// ============================================================================

#if defined(CSHADER)

cbuffer GrassMipGenParams : register(b0)
{
	uint2 SrcSize;
	uint2 DstSize;
	float AlphaScale;   // 1.00 on mip0 2x2 resolve, 1.06 on mips 1..8 (preserves wisps without giant blocks)
	uint ClampHalfFlag; // 1 = isolate left [0..half-1] and right [half..w-1] view halves
	uint EdgeBleedFlag; // 1 = bleed nearest covered RGB into transparent border on mip0
	uint Reserved;
};

Texture2D<float4> TexSrc : register(t0);
RWTexture2D<unorm float4> TexDst : register(u0);

int2 ClampToViewHalf(int2 coord, int minX, int maxX, int maxY)
{
	return int2(clamp(coord.x, minX, maxX), clamp(coord.y, 0, maxY));
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
	if (tid.x >= DstSize.x || tid.y >= DstSize.y) {
		return;
	}

	const int srcW = (int)SrcSize.x;
	const int srcH = (int)SrcSize.y;
	const int maxY = max(srcH - 1, 0);

	int minX = 0;
	int maxX = max(srcW - 1, 0);
	if (ClampHalfFlag != 0u && DstSize.x >= 2u && srcW >= 2) {
		const uint dstHalf = DstSize.x >> 1u;
		const int srcHalf = srcW >> 1;
		if (tid.x < dstHalf) {
			minX = 0;
			maxX = max(srcHalf - 1, 0);
		} else {
			minX = srcHalf;
			maxX = max(srcW - 1, srcHalf);
		}
	}

	const int2 base = int2((int)tid.x * 2, (int)tid.y * 2);

	float3 rgbSum = float3(0.0f, 0.0f, 0.0f);
	float aSum = 0.0f;

	[unroll]
	for (int dy = 0; dy < 2; ++dy) {
		[unroll]
		for (int dx = 0; dx < 2; ++dx) {
			const int2 sc = ClampToViewHalf(base + int2(dx, dy), minX, maxX, maxY);
			const float4 s = TexSrc.Load(int3(sc, 0));
			rgbSum += s.rgb * s.a;
			aSum += s.a;
		}
	}

	if (aSum > 1e-4f) {
		const float3 avgRgb = saturate(rgbSum / aSum);
		const float outAlpha = saturate((aSum * 0.25f) * AlphaScale);
		TexDst[tid.xy] = float4(avgRgb, outAlpha);
		return;
	}

	// Transparent texel: optionally bleed nearest opaque neighbor RGB (within the same view half)
	// so bilinear filtering near alpha-tested blade edges never picks up black fringes.
	float3 bleedRgb = float3(0.0f, 0.0f, 0.0f);
	float bleedW = 0.0f;
	if (EdgeBleedFlag != 0u) {
		[unroll]
		for (int oy = -1; oy <= 2; ++oy) {
			[unroll]
			for (int ox = -1; ox <= 2; ++ox) {
				const int2 sc = ClampToViewHalf(base + int2(ox, oy), minX, maxX, maxY);
				const float4 s = TexSrc.Load(int3(sc, 0));
				if (s.a > 0.01f) {
					bleedRgb += s.rgb * s.a;
					bleedW += s.a;
				}
			}
		}
	}

	const float3 finalRgb = (bleedW > 1e-4f) ? saturate(bleedRgb / bleedW) : float3(0.0f, 0.0f, 0.0f);
	TexDst[tid.xy] = float4(finalRgb, 0.0f);
}

#else // VSHADER / PSHADER

// Byte-for-byte match with `streamlod::NifVertex` (48 bytes).
struct NifBakeVertex
{
	float3 position;
	float3 normal;
	float2 uv;
	float4 color;
};

cbuffer GrassBakeParams : register(b0)
{
	float4 BoundsMinAndCutoff; // xyz = bounds.min, w = alphaCutoff
	float4 BoundsSizeAndFlags; // xyz = max(bounds.max - bounds.min, 1e-3), w = asfloat(flags)
	float4 ViewRightAndHalfW;  // xy = ortho horizontal axis, z = unused, w = halfWidth
	float4 ViewFwdAndHalfD;    // xy = ortho forward axis toward camera, z = pitchTilt, w = halfDepth
	float4 UvScaleOffset;      // xy = uvScale, zw = uvOffset
};

static const uint kGrassBakeFlagAlphaTest = 1u << 0;
static const uint kGrassBakeFlagVertexColors = 1u << 1;

struct VS_OUTPUT
{
	float4 Position : SV_POSITION0;
	float2 TexCoord : TEXCOORD0;
	float4 VertexColor : COLOR0;
};

#	ifdef VSHADER

StructuredBuffer<NifBakeVertex> MeshVertices : register(t0);

VS_OUTPUT main(uint vertexID : SV_VertexID)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	const NifBakeVertex v = MeshVertices[vertexID];

	const float2 centerXY = BoundsMinAndCutoff.xy + BoundsSizeAndFlags.xy * 0.5f;
	const float2 relXY = v.position.xy - centerXY;
	const float relZ = v.position.z - BoundsMinAndCutoff.z;

	const float halfW = max(ViewRightAndHalfW.w, 1e-3f);
	const float sizeZ = max(BoundsSizeAndFlags.z, 1e-3f);
	const float halfD = max(ViewFwdAndHalfD.w, 1e-3f);

	const float ndcX = dot(relXY, ViewRightAndHalfW.xy) / halfW;
	// Anchor clump base flush at ndcY = -1.0 (bottom of card) so grass sits rooted on terrain!
	const float ndcY = -1.0f + 1.96f * (relZ / sizeZ);
	// Standard-Z bake DSV: 0 = nearest (+halfD), 1 = farthest (-halfD).
	const float clipZ = saturate(0.5f - 0.5f * (dot(relXY, ViewFwdAndHalfD.xy) / halfD));

	vsout.Position = float4(ndcX, ndcY, clipZ, 1.0f);
	vsout.TexCoord = v.uv * UvScaleOffset.xy + UvScaleOffset.zw;
	vsout.VertexColor = v.color;
	return vsout;
}

#	endif // VSHADER

#	ifdef PSHADER

SamplerState LinearWrapSampler : register(s0);
Texture2D<float4> TexDiffuse : register(t0);

float4 main(VS_OUTPUT input) : SV_Target0
{
	const uint flags = asuint(BoundsSizeAndFlags.w);
	const bool alphaTest = (flags & kGrassBakeFlagAlphaTest) != 0u;
	const bool useVertexColor = (flags & kGrassBakeFlagVertexColors) != 0u;

	const float4 tex = TexDiffuse.Sample(LinearWrapSampler, input.TexCoord);
	if (alphaTest && tex.a < BoundsMinAndCutoff.w) {
		discard;
	}

	float3 albedo = tex.rgb;
	if (useVertexColor) {
		// Preserve natural root-to-tip shading while preventing pitch-black shadow vertex paint.
		const float3 vc = max(input.VertexColor.rgb, float3(0.18f, 0.18f, 0.18f));
		albedo *= vc;
	}

	return float4(saturate(albedo), 1.0f);
}

#	endif // PSHADER

#endif // CSHADER
