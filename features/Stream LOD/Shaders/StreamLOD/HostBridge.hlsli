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
#	include "Common/Permutation.hlsli"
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
	// (matches hardware _SRGB decode + Effects11 ColorPow in Lighting.hlsl across both
	// Bottled-Shaders and upstream skyrim-community-shaders without Linear Lighting curve).
	float3 PbrAlbedoToWorking(float3 srgbColor)
	{
#if defined(STREAMLOD_HOST_CS_COLOR_MANAGEMENT)
		float3 c = ColorManagement::SRGBToWorking(srgbColor);
#	if defined(EFFECTS11)
		if (SharedData::enbSettings.Enable) {
			c = pow(max(abs(c), float3(1e-5f, 1e-5f, 1e-5f)), max(SharedData::enbSettings.ColorPow, 0.01f));
		}
#	endif
		return c;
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

	// =========================================================================
	// Milestone 6 Parity Helpers — WetnessEffects, SnowCover, and Projected Snow
	// -------------------------------------------------------------------------
	// Fork-portable: guarded by WETNESS_EFFECTS and (SNOW_COVER &&
	// STREAMLOD_USE_SNOW_COVER) so DistantLights / DistantVfx / upstream CS /
	// disabled-feature builds compile cleanly with zero overhead and zero
	// register collisions (SnowCover uses t38..t44; WetnessEffects t70 is not
	// bound or sampled for distant open-sky LOD).
	// =========================================================================

#if defined(PSHADER) && defined(SNOW_COVER) && defined(STREAMLOD_USE_SNOW_COVER)
	// Matches SnowCover.hlsli albedo decode for hardware-linearized _SRGB snow/ice maps.
	float3 DecodeSnowCoverAlbedo(float3 linearSrgbSample, float3 tint)
	{
#	if defined(STREAMLOD_HOST_CS_COLOR_MANAGEMENT)
#		if defined(TRUE_PBR)
		return Color::Albedo(Color::LinearSRGBToWorking(linearSrgbSample)) * tint;
#		else
		return Color::Albedo(ColorManagement::DiffuseToWorking(TransferFunctions::LinearToGamma22(linearSrgbSample))) *
			tint * Color::PBRLightingScale;
#		endif
#	else
		return StreamLODHost::AlbedoToWorking(pow(max(linearSrgbSample, float3(0.0f, 0.0f, 0.0f)), 1.0f / 2.2f)) * tint;
#	endif
	}

	// Analytic Nyquist-safe mip selection for distant world-space SnowCover maps so
	// SampleLevel has zero wrap seams on clamp samplers and zero FXC /WX gradient warnings.
	float ComputeDistantSnowMip(float viewDist, uint texMaxDim)
	{
		const float texDim = max((float)texMaxDim, 256.0f);
		const float pixelWorldSize = max(viewDist, 64.0f) * 1.6f * max(SharedData::BufferDim.w, 1.0f / 4320.0f);
		const float texelsPerPixel = max(
			pixelWorldSize * texDim * max(SharedData::snowCoverSettings.UVScale, 0.01f) * 0.01f,
			1.0f);
		return max(0.0f, log2(texelsPerPixel) + SharedData::MipBias);
	}

	// NaN-safe Reoriented Normal Mapping (RNM) rotating tangent-space snow normal onto baseNormalWS.
	float3 ReorientSnowNormal(float3 baseNormalWS, float3 rawNormalSample)
	{
		const float2 nxy = rawNormalSample.rg * 2.0f - 1.0f;
		const float nz = sqrt(saturate(1.0f - dot(nxy, nxy)));
		const float3 detailTS = float3(nxy, nz);
		const float3 n1 = baseNormalWS + float3(0.0f, 0.0f, 1.0f);
		const float3 n2 = detailTS * float3(-1.0f, -1.0f, 1.0f);
		const float3 reoriented = n1 * (dot(n1, n2) / max(n1.z, 0.05f)) - n2;
		return StreamLODSafeNormalize(reoriented, baseNormalWS);
	}
#endif

	// Open-sky weather rain wetness parity (porous albedo darkening, water-film roughness
	// reduction toward WaterRoughness, and subtle dielectric Fresnel reflectance) matching
	// Bottled-Shaders WetnessEffects. Zero overhead when disabled or dry via wave-uniform branch.
	void ApplyDistantWetness(
		float3 worldPosCamRel,
		float3 normalWS,
		float viewDist,
		inout float3 albedo,
		inout float roughness,
		inout float3 reflectance)
	{
#if defined(WETNESS_EFFECTS)
		[branch]
		if (SharedData::wetnessEffectsSettings.EnableWetnessEffects &&
			!SharedData::InInterior &&
			SharedData::wetnessEffectsSettings.Wetness > 0.001f) {
			const float upExposure = max(
				SharedData::wetnessEffectsSettings.MinRainWetness * 0.5f,
				smoothstep(0.15f, 0.75f, normalWS.z));
			const float weatherLevel = saturate(
				SharedData::wetnessEffectsSettings.Wetness +
				SharedData::wetnessEffectsSettings.Raining * 0.15f);
			const float rainWetness = saturate(
				weatherLevel * SharedData::wetnessEffectsSettings.MaxRainWetness * upExposure);

			const float distSpecFade = 1.0f - smoothstep(100000.0f, 220000.0f, viewDist) * 0.45f;
			const float glossinessSpecular = rainWetness * distSpecFade;
			const float glossinessAlbedo = rainWetness * rainWetness;

			// Porous albedo darkening matching WetnessEffects::ApplySurfaceWetnessAlbedo (porosity=1.0, mix=0.5).
			if (glossinessAlbedo > 0.001f) {
				albedo = lerp(
					albedo,
					pow(max(abs(albedo), float3(1e-4f, 1e-4f, 1e-4f)), 1.0f + glossinessAlbedo),
					0.5f);
			}

			// Lower surface roughness toward WetnessEffects' water-film roughness (min 0.05)
			// and boost dielectric water-film reflectance (F0 = 0.02) for crisp rain-slick highlights.
			if (glossinessSpecular > 0.001f) {
				const float waterRoughness = max(saturate(1.0f - glossinessSpecular), 0.05f);
				roughness = min(roughness, lerp(roughness, waterRoughness, saturate(glossinessSpecular * 1.15f)));

				const float3 viewDir = StreamLODSafeNormalize(-worldPosCamRel, float3(0.0f, 0.0f, 1.0f));
				const float ndotv = saturate(abs(dot(normalWS, viewDir)));
				const float waterFresnel = (0.02f + 0.98f * pow(saturate(1.0f - ndotv), 5.0f)) *
					saturate(1.0f - waterRoughness);
				reflectance = min(
					max(reflectance, float3(0.02f, 0.02f, 0.02f) * glossinessSpecular) + waterFresnel * 0.25f,
					float3(0.95f, 0.95f, 0.95f));
			}
		}
#endif
	}

	// Live seasonal & blizzard SnowCover parity for distant terrain clipmaps matching
	// active-cell SnowCover::ApplySnow / ApplySnowPBR snowlines, ice slopes, and weather range.
	void ApplyDistantTerrainSnowCover(
		float3 worldPosCamRel,
		float3 absWorldPos,
		float3 normalWS,
		float viewDist,
		inout float3 albedo,
		inout float3 normalOut,
		inout float roughness)
	{
#if defined(PSHADER) && defined(SNOW_COVER) && defined(STREAMLOD_USE_SNOW_COVER)
		[branch]
		if (SharedData::snowCoverSettings.EnableSnowCover != 0u && !SharedData::InInterior) {
			uint snowTexW = 0u, snowTexH = 0u;
			SnowCover::SnowAlbedo.GetDimensions(snowTexW, snowTexH);
			[branch]
			if (snowTexW > 0u && snowTexH > 0u) {
				const float waterHeight = SharedData::GetWaterData(worldPosCamRel).w;
				const float waterDist = (waterHeight > -1e7f)
					? smoothstep(-64.0f, 8.0f, -(worldPosCamRel.z - waterHeight))
					: 0.0f;

				// Exact SnowCover.hlsli cubic TimeSnowing (negative in rain melts snow cleanly with 0 /WX warnings).
				const float tSnow = SharedData::snowCoverSettings.TimeSnowing;
				float weatherMult = SnowCover::GetWeatherRange(absWorldPos, viewDist) *
					(tSnow * tSnow * tSnow) *
					max(500.0f, SharedData::snowCoverSettings.SnowingDensity) * (1.0f / 500.0f);
				weatherMult = clamp(
					weatherMult * max(SharedData::snowCoverSettings.minAngle, normalWS.z),
					-1.0f,
					1.0f);

				const float envRaw = SnowCover::GetEnvironmentalMultiplier(absWorldPos);
				const float envMult = max(saturate(max(envRaw, weatherMult)) - waterDist, 0.0f);
				float mult = envMult * smoothstep(
					SharedData::snowCoverSettings.minAngle,
					SharedData::snowCoverSettings.maxAngle,
					normalWS.z);

				if (mult > 0.001f && viewDist < 12000.0f && SharedData::snowCoverSettings.FireMeltCount > 0u) {
					mult *= (1.0f - SnowCover::GetFireMelt(absWorldPos));
				}
				mult = saturate(mult);

				if (mult > 0.001f) {
					const float mainMult = (1.0f - abs(normalWS.z - SharedData::snowCoverSettings.peakMainAngle)) +
						min(0.0f, weatherMult) * SharedData::snowCoverSettings.minAngle;
					const float altMult = (1.0f - abs(normalWS.z - SharedData::snowCoverSettings.peakAltAngle)) +
						sin(absWorldPos.z * 0.01f + cos(absWorldPos.x * absWorldPos.y * 0.01f) * 0.025f) * 0.05f;
					const bool useAlt = (altMult > mainMult);

					const float2 snowUV = frac(SharedData::snowCoverSettings.UVScale * (absWorldPos.xy * 0.01f));
					const float snowMip = ComputeDistantSnowMip(viewDist, max(snowTexW, snowTexH));

					float3 snowAlbedoLin;
					float3 snowNormalSample;
					float4 snowRmaos;
					float4 tint;
					if (useAlt) {
						snowAlbedoLin = SnowCover::IceAlbedo.SampleLevel(SampColorSampler, snowUV, snowMip).rgb;
						snowNormalSample = SnowCover::IceNormal.SampleLevel(SampColorSampler, snowUV, snowMip).rgb;
						snowRmaos = SnowCover::IceRmaos.SampleLevel(SampColorSampler, snowUV, snowMip);
						tint = SharedData::snowCoverSettings.AltTint;
					} else {
						snowAlbedoLin = SnowCover::SnowAlbedo.SampleLevel(SampColorSampler, snowUV, snowMip).rgb;
						snowNormalSample = SnowCover::SnowNormal.SampleLevel(SampColorSampler, snowUV, snowMip).rgb;
						snowRmaos = SnowCover::SnowRmaos.SampleLevel(SampColorSampler, snowUV, snowMip);
						tint = SharedData::snowCoverSettings.MainTint;
					}

					const float3 snowWorkingAlbedo = DecodeSnowCoverAlbedo(snowAlbedoLin, tint.rgb);
#	if defined(TRUE_PBR)
					const float3 finalSnowAlbedo = snowWorkingAlbedo;
#	else
					const float3 finalSnowAlbedo = snowWorkingAlbedo * snowRmaos.z;
#	endif
					albedo = lerp(albedo, finalSnowAlbedo, mult * tint.w);
					roughness = lerp(roughness, saturate(snowRmaos.x), mult);

					const float3 reoriented = ReorientSnowNormal(normalOut, snowNormalSample);
					normalOut = StreamLODSafeNormalize(lerp(normalOut, reoriented, mult * 0.75f), normalOut);
				}
			}
		}
#endif
	}

	// Upgrades M3 static directional/projected snow (Better Dynamic Snow / Simplicity of Snow /
	// SnowCover PBR albedo, normal, roughness & organic slope breakup) PLUS live seasonal/weather
	// SnowCover accumulation on upward-facing distant roofs, forts, cliffs, and rocks.
	// Returns effective snow coverage [0..1] (callers may ignore return value).
	float ApplyDistantStaticSnowCover(
		float3 worldPosCamRel,
		float3 absWorldPos,
		float3 normalWS,
		float viewDist,
		bool isDirectionalSnow,
		float snowMask,
		inout float3 albedo,
		inout float3 normalOut,
		inout float roughness,
		float3 fallbackSnowTint = float3(0.92f, 0.94f, 0.97f))
	{
		// Smooth world-space edge breakup matching BDS / Simplicity of Snow ProjectedUV transitions
		// strictly inside the mid-transition band (zero effect at snowMask == 0 or 1).
		const float edgeWave = 0.5f + 0.5f * sin(
			absWorldPos.x * 0.013f + cos(absWorldPos.y * 0.011f) * 1.7f + absWorldPos.z * 0.009f);
		const float dirMask = isDirectionalSnow
			? saturate(snowMask + (edgeWave - 0.5f) * 0.16f * (snowMask * (1.0f - snowMask) * 4.0f))
			: 0.0f;

		float appliedSnow = 0.0f;
		bool handledBySnowCover = false;

#if defined(PSHADER) && defined(SNOW_COVER) && defined(STREAMLOD_USE_SNOW_COVER)
		[branch]
		if (SharedData::snowCoverSettings.EnableSnowCover != 0u && !SharedData::InInterior) {
			uint snowTexW = 0u, snowTexH = 0u;
			SnowCover::SnowAlbedo.GetDimensions(snowTexW, snowTexH);
			[branch]
			if (snowTexW > 0u && snowTexH > 0u) {
				handledBySnowCover = true;

				const float waterHeight = SharedData::GetWaterData(worldPosCamRel).w;
				const float waterDist = (waterHeight > -1e7f)
					? smoothstep(-64.0f, 8.0f, -(worldPosCamRel.z - waterHeight))
					: 0.0f;

				const float tSnow = SharedData::snowCoverSettings.TimeSnowing;
				float weatherMult = SnowCover::GetWeatherRange(absWorldPos, viewDist) *
					(tSnow * tSnow * tSnow) *
					max(500.0f, SharedData::snowCoverSettings.SnowingDensity) * (1.0f / 500.0f);
				weatherMult = clamp(
					weatherMult * max(SharedData::snowCoverSettings.minAngle, normalWS.z),
					-1.0f,
					1.0f);

				const float envRaw = SnowCover::GetEnvironmentalMultiplier(absWorldPos);
				const float envMult = max(saturate(max(envRaw, weatherMult)) - waterDist, 0.0f);
				const float distMult = SnowCover::GetObjectFade(viewDist);
				float liveSnowMult = distMult * envMult * smoothstep(
					SharedData::snowCoverSettings.minAngle,
					SharedData::snowCoverSettings.maxAngle,
					normalWS.z);

				if (liveSnowMult > 0.001f && viewDist < 12000.0f && SharedData::snowCoverSettings.FireMeltCount > 0u) {
					liveSnowMult *= (1.0f - SnowCover::GetFireMelt(absWorldPos));
				}
				liveSnowMult = saturate(liveSnowMult);

				const float totalSnow = saturate(max(dirMask, liveSnowMult));
				if (totalSnow > 0.001f) {
					const float mainMult = (1.0f - abs(normalWS.z - SharedData::snowCoverSettings.peakMainAngle)) +
						min(0.0f, weatherMult) * SharedData::snowCoverSettings.minAngle;
					const float altMult = (1.0f - abs(normalWS.z - SharedData::snowCoverSettings.peakAltAngle)) +
						sin(absWorldPos.z * 0.01f + cos(absWorldPos.x * absWorldPos.y * 0.01f) * 0.025f) * 0.05f;
					const bool useAlt = (liveSnowMult > dirMask) && (altMult > mainMult);

					const float2 snowUV = frac(SharedData::snowCoverSettings.UVScale * (absWorldPos.xy * 0.01f));
					const float snowMip = ComputeDistantSnowMip(viewDist, max(snowTexW, snowTexH));

					float3 snowAlbedoLin;
					float3 snowNormalSample;
					float4 snowRmaos;
					float4 tint;
					if (useAlt) {
						snowAlbedoLin = SnowCover::IceAlbedo.SampleLevel(SampColorSampler, snowUV, snowMip).rgb;
						snowNormalSample = SnowCover::IceNormal.SampleLevel(SampColorSampler, snowUV, snowMip).rgb;
						snowRmaos = SnowCover::IceRmaos.SampleLevel(SampColorSampler, snowUV, snowMip);
						tint = SharedData::snowCoverSettings.AltTint;
					} else {
						snowAlbedoLin = SnowCover::SnowAlbedo.SampleLevel(SampColorSampler, snowUV, snowMip).rgb;
						snowNormalSample = SnowCover::SnowNormal.SampleLevel(SampColorSampler, snowUV, snowMip).rgb;
						snowRmaos = SnowCover::SnowRmaos.SampleLevel(SampColorSampler, snowUV, snowMip);
						tint = SharedData::snowCoverSettings.MainTint;
					}

					float3 finalSnowAlbedo = DecodeSnowCoverAlbedo(snowAlbedoLin, tint.rgb);
#	if !defined(TRUE_PBR)
					finalSnowAlbedo *= snowRmaos.z;
#	endif
#	if defined(LOD_BLENDING)
					const float dirShare = saturate(dirMask / max(totalSnow, 1e-4f));
					const float3 lodSnowAlbedo =
						pow(max(abs(finalSnowAlbedo), float3(1e-4f, 1e-4f, 1e-4f)),
							SharedData::lodBlendingSettings.LODObjectSnowGamma) *
						SharedData::lodBlendingSettings.LODObjectSnowBrightness;
					finalSnowAlbedo = lerp(finalSnowAlbedo, lodSnowAlbedo, dirShare);
#	endif
					const float blendAlpha = (liveSnowMult >= dirMask) ? (totalSnow * tint.w) : totalSnow;
					albedo = lerp(albedo, finalSnowAlbedo, blendAlpha);
					roughness = lerp(roughness, saturate(snowRmaos.x), totalSnow);

					const float3 reoriented = ReorientSnowNormal(normalOut, snowNormalSample);
					const float3 blanketed = StreamLODSafeNormalize(lerp(reoriented, float3(0.0f, 0.0f, 1.0f), 0.15f), float3(0.0f, 0.0f, 1.0f));
					normalOut = StreamLODSafeNormalize(lerp(normalOut, blanketed, totalSnow * 0.65f), normalOut);
					appliedSnow = blendAlpha;
				}
			}
		}
#endif

		// Calibrated BDS / Simplicity of Snow PBR fallback when SnowCover is unavailable or disabled.
		if (!handledBySnowCover && dirMask > 0.001f) {
			const float3 modulatedTint = saturate(fallbackSnowTint * (0.97f + 0.06f * edgeWave));
#if defined(TRUE_PBR)
			float3 snowWorkingAlbedo = StreamLODHost::PbrAlbedoToWorking(modulatedTint);
#else
			float3 snowWorkingAlbedo = StreamLODHost::AlbedoToWorking(modulatedTint);
#endif
#if defined(LOD_BLENDING)
			snowWorkingAlbedo =
				pow(max(abs(snowWorkingAlbedo), float3(1e-4f, 1e-4f, 1e-4f)),
					max(SharedData::lodBlendingSettings.LODObjectSnowGamma, 0.01f)) *
				SharedData::lodBlendingSettings.LODObjectSnowBrightness;
#endif
			albedo = lerp(albedo, snowWorkingAlbedo, dirMask);
			roughness = lerp(roughness, 0.72f + (edgeWave - 0.5f) * 0.08f, dirMask);
			normalOut = StreamLODSafeNormalize(lerp(normalOut, float3(0.0f, 0.0f, 1.0f), dirMask * 0.22f), normalOut);
			appliedSnow = dirMask;
		}

		return appliedSnow;
	}

	// Seasonal foliage tinting & snow accumulation for distant 3D trees and octahedral impostors,
	// matching Bottled-Shaders DistantTree.hlsl & Lighting.hlsl TREE_ANIM cleanly across handoffs.
	void ApplyDistantTreeSnowCover(
		float3 worldPosCamRel,
		float3 normalWS,
		float viewDist,
		inout float3 albedo,
		inout float roughness,
		uint eyeIndex)
	{
#if defined(PSHADER) && defined(SNOW_COVER) && defined(STREAMLOD_USE_SNOW_COVER)
		[branch]
		if (SharedData::snowCoverSettings.EnableSnowCover != 0u && !SharedData::InInterior) {
			const float3 absWorldPos = worldPosCamRel + StreamLODCameraPosAdjust(eyeIndex).xyz;
			// Match DistantTree.hlsl & Lighting.hlsl TREE_ANIM upward bias for foliage canopies.
			const float3 snowNormal = StreamLODSafeNormalize(normalWS + float3(0.0f, 0.0f, 0.5f), float3(0.0f, 0.0f, 1.0f));
			float snowEnvMult = 0.0f;
			const float baseMult = SnowCover::GetFoliageSnowBase(
				snowNormal,
				absWorldPos,
				viewDist,
				SnowCover::GetObjectFade(viewDist),
				snowEnvMult);

			if (SnowCover::AffectsFoliageTint()) {
				SnowCover::ApplyFoliageColor(albedo, snowEnvMult);
			}

			const float waterHeight = SharedData::GetWaterData(worldPosCamRel).w;
			const float aboveWater = (waterHeight > -1e7f)
				? saturate(worldPosCamRel.z - waterHeight)
				: 1.0f;
			const float canopyExposure = lerp(0.18f, 0.88f, saturate(normalWS.z * 0.65f + 0.35f));
			float mult = baseMult * canopyExposure * aboveWater;

			if (mult > 0.01f && viewDist < 12000.0f && SharedData::snowCoverSettings.FireMeltCount > 0u) {
				mult *= (1.0f - SnowCover::GetFireMelt(absWorldPos));
			}
			mult = saturate(mult);

			if (mult >= 0.01f) {
				uint snowTexW = 0u, snowTexH = 0u;
				SnowCover::SnowAlbedo.GetDimensions(snowTexW, snowTexH);
				if (snowTexW > 0u && snowTexH > 0u) {
					const float2 snowUV = SnowCover::GetFoliageSnowUV(snowNormal, absWorldPos);
					const float snowMip = ComputeDistantSnowMip(viewDist, max(snowTexW, snowTexH));
					const float3 snowAlbedoLin = SnowCover::SnowAlbedo.SampleLevel(SampColorSampler, snowUV, snowMip).rgb;
					const float4 snowRmaos = SnowCover::SnowRmaos.SampleLevel(SampColorSampler, snowUV, snowMip);
					const float3 snowWorkingAlbedo = DecodeSnowCoverAlbedo(
						snowAlbedoLin,
						SharedData::snowCoverSettings.MainTint.rgb);
					albedo = lerp(albedo, snowWorkingAlbedo, mult);
					roughness = lerp(roughness, saturate(snowRmaos.x), mult);
				}
			}
		}
#endif
	}
}

#endif // __STREAMLOD_HOST_BRIDGE_HLSLI__
