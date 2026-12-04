// ============================================================================
// StreamLOD Milestone 0 — Instanced Mesh Rendering Proof-of-Concept
// ----------------------------------------------------------------------------
// Validates:
//   - GPU-driven DrawIndexedInstancedIndirect + vertex pulling
//   - Standard-Z and Reverse-Z depth parity
//   - Accurate per-pixel TAA / DLSS / FSR screen-space motion vectors
//   - Linear Lighting (ENABLE_LL), Effects11, Terrain Shadows, Cloud Shadows,
//     Skylighting / SSGI (via Deferred G-Buffer Masks), IBL, Weather Fog,
//     Exponential Height Fog, and Water Reflections (forward path).
// ============================================================================

#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/SharedData.hlsli"
#include "StreamLOD/Common.hlsli"

// Byte-for-byte match with `StreamLOD::RenderParamsCB` (96 bytes).
cbuffer RenderParams : register(b0)
{
	float4 FogNearColorAndValid; // rgb = near fog color, w = fogValid (0/1)
	float4 FogFarColorAndDebug;  // rgb = far fog color, w = debugColorByCell (0/1)
	float4 FogParam;             // x = near/(far-near), y = 1/(far-near), z = fogPower, w = fogMax
	int2 ActiveGridOrigin;
	uint ActiveGridLength;
	uint RenderFlags;            // bit 0 = reverseZ, bit 1 = inReflection
	float4 ImpostorTuning;       // unused by M0 test scene; keeps 96-byte cbuffer parity with StreamLOD::RenderParamsCB
	float4 CrossFadeParams;      // unused by M0 test scene
};

struct VS_OUTPUT
{
	float4 Position : SV_POSITION0;
	float4 WorldPosition : POSITION1;         // Camera-relative position this frame
	float4 PreviousWorldPosition : POSITION2; // Camera-relative position previous frame
	float3 NormalWS : NORMAL0;
	float4 Color : COLOR0;
	float4 FogData : TEXCOORD0; // rgb = raw fog color, a = raw fog factor
};

#ifdef VSHADER

StructuredBuffer<TestMeshVertex> MeshVertices : register(t0);
StructuredBuffer<GpuInstanceData> Instances : register(t1);
StructuredBuffer<uint> VisibleIndices : register(t2);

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
	const TestMeshVertex v = MeshVertices[vertexID];

	const float scale = max(inst.posAndScale.w, 0.01f);
	const float rotZ = inst.rotRadiusIdxFlg.x;

	const float3 localPos = StreamLODRotateZ(v.position * scale, rotZ);
	const float3 normalWS = normalize(StreamLODRotateZ(v.normal, rotZ));
	const float3 absWorldPos = inst.posAndScale.xyz + localPos;

	// Skyrim renders in camera-relative world coordinates (`absWorldPos - CameraPosAdjust`).
	// Using `CameraPreviousPosAdjust` for the previous frame produces exact zero-ghosting
	// motion vectors for static world objects under TAA / DLSS / FSR.
	const float4 worldPos = float4(absWorldPos - StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz, 1.0f);
	const float4 prevWorldPos = float4(absWorldPos - StreamLODCameraPreviousPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz, 1.0f);
	const float4 clipPos = mul(StreamLODCameraViewProj(StreamLODGetEyeIndex(RenderFlags)), worldPos);

	vsout.Position = clipPos;
	vsout.WorldPosition = worldPos;
	vsout.PreviousWorldPosition = prevWorldPos;
	vsout.NormalWS = normalWS;

	float3 vertexAlbedo = v.color.rgb * inst.colorAndFade.rgb;
	if (FogFarColorAndDebug.w > 0.5f) {
		const int2 cellCoord = StreamLODWorldToCell(inst.posAndScale.xy);
		vertexAlbedo = DebugCellColor(cellCoord);
	}
	vsout.Color = float4(saturate(vertexAlbedo), inst.colorAndFade.w);

	// Match Lighting.hlsl vanilla distance fog formula:
	// fogFactor = min(FogParam.w, pow(saturate(dist * FogParam.y - FogParam.x), FogParam.z))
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

	const float3 normalWS = normalize(input.NormalWS);
	const float3 baseAlbedo = StreamLODHost::AlbedoToWorking(input.Color.rgb);

	// Directional sun/moon lighting + world shadows (TerrainShadows + CloudShadows)
	const float3 sunDir = normalize(SharedData::DirLightDirection.xyz);
	const float ndotl = saturate(dot(normalWS, sunDir));
	const float worldShadow = ShadowSampling::GetWorldShadow(
		input.WorldPosition.xyz,
		StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz);

	float3 directLight = StreamLODHost::EvaluateDirectionalLightColor() * ndotl * worldShadow;

#	if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		directLight *= ExponentialHeightFog::GetSunlightFogAttenuation(
			input.WorldPosition.xyz,
			StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz);
	}
#	endif

	// Ambient directional SH + optional host IBL
	const float3 ambientLight = StreamLODHost::EvaluateAmbientColor(normalWS, input.WorldPosition.xyz);

	float3 litColor = (directLight + ambientLight) * baseAlbedo;

	// Weather fog (vanilla + Exponential Height Fog when enabled in host)
	float3 fogColor = StreamLODHost::FogColorToWorking(input.FogData.rgb);
	float fogFactor = StreamLODHost::FogFactorToWorking(input.FogData.a);
	float effectiveFogFactor = fogFactor;

#	if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		const bool inReflection = (RenderFlags & 2u) != 0u;
		const float4 screenPos = float4(
			input.Position.xy * FrameBuffer::DynamicResolutionParams2.xy,
			input.Position.z,
			1.0f);
		float4 expFog = inReflection
			? ExponentialHeightFog::GetExponentialHeightFogNoVolumetric(
				input.WorldPosition.xyz,
				StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz,
				fogColor,
				screenPos)
			: ExponentialHeightFog::GetExponentialHeightFog(
				input.WorldPosition.xyz,
				StreamLODCameraPosAdjust(StreamLODGetEyeIndex(RenderFlags)).xyz,
				fogColor,
				screenPos);

		if (!ExponentialHeightFog::ShouldDisableVanillaFog()) {
			litColor = lerp(litColor, fogColor, fogFactor);
		}
		litColor = lerp(litColor, expFog.rgb, expFog.w);
		effectiveFogFactor = saturate(1.0f - (1.0f - fogFactor) * (1.0f - expFog.w));
	} else {
		litColor = lerp(litColor, fogColor, fogFactor);
	}
#	else
	litColor = lerp(litColor, fogColor, fogFactor);
#	endif

	psout.Diffuse = float4(litColor, 1.0f);

#	if defined(DEFERRED)
	psout.MotionVector = MotionBlur::GetSSMotionVector(
		input.WorldPosition,
		input.PreviousWorldPosition);

	const float3 normalVS = normalize(StreamLODWorldToView(normalWS, false, StreamLODGetEyeIndex(RenderFlags)));
	// Roughness = 0.85 -> Glossiness = 0.15 (matte foliage/bark test surface)
	psout.NormalRoughness = float4(GBuffer::EncodeNormal(normalVS), 0.15f, 1.0f);
	psout.Albedo = float4(baseAlbedo, 1.0f);
	psout.Specular = float4(0.0f, 0.0f, 0.0f, 1.0f);
	psout.Reflectance = float4(0.0f, 0.0f, 0.0f, 1.0f);

	// Match Lighting.hlsl Masks.z convention so DeferredCompositeCS SSGI/Skylighting
	// cleanly modulates the ambient portion of litColor.
	const float3 ambientContribution = ambientLight * baseAlbedo * (1.0f - effectiveFogFactor);
	const float masksZ = Color::RGBToYCoCg(ambientContribution).x;
	psout.Masks = float4(0.0f, 0.0f, masksZ, 1.0f);
	psout.Masks2 = float4(0.0f, 0.0f, 0.0f, 1.0f);
#	endif

	return psout;
}

#endif // PSHADER
