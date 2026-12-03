#ifndef __STREAMLOD_HOST_BRIDGE_HLSLI__
#define __STREAMLOD_HOST_BRIDGE_HLSLI__

// ============================================================================
// StreamLOD HLSL Fork Portability Shim
// ----------------------------------------------------------------------------
// Bridges Bottled-Shaders (`Common/Color.hlsli`) and upstream Community Shaders
// (`Common/ColorManagement.hlsli`), plus Standard-Z vs Reverse-Z depth math.
// ============================================================================

#if defined(STREAMLOD_HOST_CS_COLOR_MANAGEMENT)
#	include "Common/ColorManagement.hlsli"
#else
#	include "Common/Color.hlsli"
#endif

#if defined(STREAMLOD_HOST_HAS_PRE_EXPOSURE)
#	include "Common/PreExposure.hlsli"
#endif

namespace StreamLODHost
{
	// Converts an sRGB/authoring albedo color into the host's working lighting space.
	float3 AlbedoToWorking(float3 srgbColor)
	{
#if defined(STREAMLOD_HOST_CS_COLOR_MANAGEMENT)
		return Color::Albedo(ColorManagement::DiffuseToWorking(srgbColor));
#else
		return Color::Diffuse(srgbColor);
#endif
	}

	// Converts an sRGB TruePBR diffuse texture into the host's working lighting space
	// (matches hardware _SRGB decode + Color::EnbColorPow in Lighting.hlsl without applying
	// the non-PBR Linear Lighting DiffuseToWorking curve).
	float3 PbrAlbedoToWorking(float3 srgbColor)
	{
#if defined(STREAMLOD_HOST_CS_COLOR_MANAGEMENT)
		return Color::EnbColorPow(ColorManagement::SRGBToWorking(srgbColor));
#else
		return Color::Diffuse(srgbColor);
#endif
	}

	// Converts a normalized sRGB vertex color into the host's working lighting space.
	float3 VertexColorToWorking(float3 srgbVertexColor)
	{
#if defined(STREAMLOD_HOST_CS_COLOR_MANAGEMENT)
		return ColorManagement::SRGBToWorking(srgbVertexColor);
#else
		return Color::Diffuse(srgbVertexColor);
#endif
	}

	// Evaluates the host's directional sun/moon light intensity matching Linear Lighting & Effects11.
	float3 EvaluateDirectionalLightColor()
	{
#if defined(STREAMLOD_HOST_CS_COLOR_MANAGEMENT)
		return Color::DirectionalLight(SharedData::DirLightColor.xyz) * Color::BRDFScale;
#else
		float llDirLightMult =
			(SharedData::linearLightingSettings.enableLinearLighting &&
				!SharedData::linearLightingSettings.isDirLightLinear)
				? SharedData::linearLightingSettings.dirLightMult
				: 1.0f;
		return Color::DirectionalLight(
			SharedData::DirLightColor.xyz / max(llDirLightMult, 1e-5f),
			SharedData::linearLightingSettings.isDirLightLinear) *
			llDirLightMult * Color::VanillaNormalization();
#endif
	}

	// Evaluates ambient directional SH + optional Image-Based Lighting.
	float3 EvaluateAmbientColor(float3 normalWS, float3 worldPosCamRel)
	{
		float3 ambient = max(0.0f, Color::Ambient(SharedData::GetAmbient(normalWS)));
#if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
#	if defined(STREAMLOD_HOST_CS_COLOR_MANAGEMENT)
			ambient = ImageBasedLighting::GetDiffuseIBL(ambient, -normalWS, worldPosCamRel);
#	else
			ambient = ImageBasedLighting::GetDiffuseIBL(ambient, -normalWS);
#	endif
		}
#endif
		return ambient;
	}

	// Converts a vanilla weather fog color into host working lighting space.
	float3 FogColorToWorking(float3 rawFogColor)
	{
#if defined(STREAMLOD_HOST_CS_COLOR_MANAGEMENT)
		return ColorManagement::SRGBToWorking(rawFogColor);
#else
		return Color::Fog(rawFogColor);
#endif
	}

	// Converts a vanilla weather fog alpha/factor into host working lighting space.
	float FogFactorToWorking(float rawFogFactor)
	{
#if defined(STREAMLOD_HOST_CS_COLOR_MANAGEMENT)
		return saturate(rawFogFactor);
#else
		return saturate(Color::FogAlpha(rawFogFactor));
#endif
	}

	// Encodes working scene radiance into host pre-exposure buffer space (matches Lighting.hlsl).
	float3 EncodeScene(float3 value)
	{
#if defined(STREAMLOD_HOST_HAS_PRE_EXPOSURE)
		return PreExposure::EncodeScene(value);
#else
		return value;
#endif
	}

	// Hi-Z conservative occlusion test supporting both Standard-Z (0=near, 1=far)
	// and Reverse-Z (1=near, 0=far).
	bool IsOccludedByHiZ(float nearClipZ, float tileRefDepth, float occlusionBias)
	{
#if defined(STREAMLOD_REVERSE_Z)
		return nearClipZ < (tileRefDepth - occlusionBias);
#else
		return nearClipZ > (tileRefDepth + occlusionBias);
#endif
	}
}

#endif // __STREAMLOD_HOST_BRIDGE_HLSLI__
