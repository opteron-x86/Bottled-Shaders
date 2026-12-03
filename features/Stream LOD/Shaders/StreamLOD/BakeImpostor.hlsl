// ============================================================================
// StreamLOD Milestone 1a — Offscreen Octahedral Impostor Baker (VS + PS 5.0)
// ----------------------------------------------------------------------------
// Renders a unique tree NIF submesh from one orthographic hemi-octahedral view
// cell into three offscreen render targets:
//   RT0 (R8G8B8A8_UNORM): Albedo (RGB, PBR colorScale applied) + Alpha (A)
//   RT1 (R8G8B8A8_UNORM): Object-Space Normal (RGB = n*0.5+0.5) + Roughness (A)
//   RT2 (R8_UNORM):       Normalized sphere depth offset (1 = front, 0.5 = mid, 0 = back)
// ============================================================================

// Byte-for-byte match with `streamlod::NifVertex` (48 bytes).
struct NifBakeVertex
{
	float3 position;
	float3 normal;
	float2 uv;
	float4 color;
};

cbuffer BakeParams : register(b0)
{
	float4 SphereCenterAndRadius; // xyz = local framing sphere center, w = radius
	float4 ViewRight;             // xyz = ortho right axis
	float4 ViewUp;                // xyz = ortho up axis
	float4 ViewForward;           // xyz = direction from tree center toward bake camera
	float4 ColorScaleAndCutoff;   // rgb = PBR colorScale, w = alphaCutoff
	float4 RoughnessAndFlags;     // x = roughnessScale, y = roughnessOffset, z = asfloat(flags), w = unused
};

static const uint kBakeFlagAlphaTest = 1u << 0;
static const uint kBakeFlagVertexColors = 1u << 1;
static const uint kBakeFlagHasRmaos = 1u << 2;
static const uint kBakeFlagDoubleSided = 1u << 3;

struct VS_OUTPUT
{
	float4 Position : SV_POSITION0;
	float3 NormalOS : NORMAL0;
	float2 TexCoord : TEXCOORD0;
	float4 VertexColor : COLOR0;
	float SphereDepth01 : TEXCOORD1; // 1 = front (+R toward camera), 0 = back (-R)
};

#ifdef VSHADER

StructuredBuffer<NifBakeVertex> MeshVertices : register(t0);

VS_OUTPUT main(uint vertexID : SV_VertexID)
{
	VS_OUTPUT vsout = (VS_OUTPUT)0;
	const NifBakeVertex v = MeshVertices[vertexID];

	const float3 rel = v.position - SphereCenterAndRadius.xyz;
	const float invRadius = 1.0f / max(SphereCenterAndRadius.w, 1e-3f);

	// Orthographic projection framing the bounding sphere tightly into [-1, 1]^2.
	const float ndcX = dot(rel, ViewRight.xyz) * invRadius;
	const float ndcY = dot(rel, ViewUp.xyz) * invRadius;
	// Positive along ViewForward means closer to camera.
	const float fwdNorm = dot(rel, ViewForward.xyz) * invRadius; // in [-1, 1]
	// Standard-Z bake DSV: 0 = nearest (+R), 1 = farthest (-R).
	const float clipZ = saturate(0.5f - 0.5f * fwdNorm);

	vsout.Position = float4(ndcX, ndcY, clipZ, 1.0f);
	vsout.NormalOS = (dot(v.normal, v.normal) > 1e-6f) ? normalize(v.normal) : float3(0.0f, 0.0f, 1.0f);
	vsout.TexCoord = v.uv;
	vsout.VertexColor = v.color;
	vsout.SphereDepth01 = saturate(0.5f + 0.5f * fwdNorm);
	return vsout;
}

#endif // VSHADER

#ifdef PSHADER

SamplerState LinearWrapSampler : register(s0);
Texture2D<float4> TexDiffuse : register(t0);
Texture2D<float4> TexRmaos : register(t1);

struct PS_OUTPUT
{
	float4 AlbedoAlpha : SV_Target0;
	float4 NormalRoughness : SV_Target1;
	float DepthOffset : SV_Target2;
};

PS_OUTPUT main(VS_OUTPUT input, bool isFrontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;

	const uint flags = asuint(RoughnessAndFlags.z);
	const bool alphaTest = (flags & kBakeFlagAlphaTest) != 0u;
	const bool useVertexColor = (flags & kBakeFlagVertexColors) != 0u;
	const bool hasRmaos = (flags & kBakeFlagHasRmaos) != 0u;
	const bool doubleSided = (flags & kBakeFlagDoubleSided) != 0u;

	// Sample both textures unconditionally before discard/branching so FXC never warns about
	// gradient instructions inside divergent flow control (t1 always has fallbackWhiteSRV bound).
	const float4 tex = TexDiffuse.Sample(LinearWrapSampler, input.TexCoord);
	const float4 rmaos = TexRmaos.Sample(LinearWrapSampler, input.TexCoord);

	const float alpha = alphaTest ? tex.a : 1.0f;
	if (alphaTest && alpha < ColorScaleAndCutoff.w) {
		discard;
	}

	float3 albedo = tex.rgb * ColorScaleAndCutoff.rgb;
	if (useVertexColor) {
		albedo *= input.VertexColor.rgb;
	}

	float roughness = 0.85f;
	float ao = 1.0f;
	if (hasRmaos) {
		roughness = saturate(rmaos.r * RoughnessAndFlags.x + RoughnessAndFlags.y);
		// Encode subtle linear AO into sRGB space so TreeImpostor's AlbedoToWorking pass
		// applies it linearly without double-darkening distant canopies.
		ao = sqrt(lerp(0.65f, 1.0f, saturate(rmaos.b)));
	}

	// Slightly bake ambient occlusion into distant impostor albedo so canopies retain depth.
	albedo = saturate(albedo * ao);

	float3 nOS = (dot(input.NormalOS, input.NormalOS) > 1e-6f)
		? normalize(input.NormalOS)
		: float3(0.0f, 0.0f, 1.0f);
	if (doubleSided && !isFrontFace) {
		nOS = -nOS;
	}

	// Every fragment passing the NIF's native alpha test (often 0.12..0.31 on pine needles and
	// broadleaf canopies) is a solid foliage/bark hit in the 2x supersampled bake target; the
	// 2x2 downsample resolve turns subpixel hits into smooth coverage-preserving mip-0 alpha.
	psout.AlbedoAlpha = float4(albedo, 1.0f);
	psout.NormalRoughness = float4(nOS * 0.5f + 0.5f, roughness);
	psout.DepthOffset = input.SphereDepth01;
	return psout;
}

#endif // PSHADER
