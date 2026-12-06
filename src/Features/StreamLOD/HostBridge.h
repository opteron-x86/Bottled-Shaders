#pragma once

// ============================================================================
// StreamLOD Host Bridge (Fork Portability Shim)
// ----------------------------------------------------------------------------
// Isolates all differences between:
//   - Bottled-Shaders (primary daily-driver target)
//   - skyrim-community-shaders (upstream CS)
//   - open-shaders (community forks)
//
// Core C++23 code in `core/` NEVER includes this file or any D3D11/SKSE header.
// Only thin host adapter files under `adapter/` include `HostBridge.h`.
// ============================================================================

#include <ShlObj.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_4.h>
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Buffer.h"
#include "Deferred.h"
#include "Feature.h"
#include "FeatureCategories.h"
#include "Globals.h"
#include "Profiler.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/Game.h"

#include "streamlod/BosSwapCatalog.h"
#include "streamlod/PathUtf8.h"
#include "streamlod/PluginScanner.h"
#include "streamlod/Types.h"

#if __has_include("Features/CloudShadows.h")
#	define STREAMLOD_HOST_HAS_CLOUD_SHADOWS 1
#	include "Features/CloudShadows.h"
#else
#	define STREAMLOD_HOST_HAS_CLOUD_SHADOWS 0
#endif

#if __has_include("Features/DynamicCubemaps.h")
#	define STREAMLOD_HOST_HAS_DYNAMIC_CUBEMAPS 1
#	include "Features/DynamicCubemaps.h"
#else
#	define STREAMLOD_HOST_HAS_DYNAMIC_CUBEMAPS 0
#endif

#if __has_include("Features/Effects11.h")
#	define STREAMLOD_HOST_HAS_EFFECTS11 1
#	include "Features/Effects11.h"
#else
#	define STREAMLOD_HOST_HAS_EFFECTS11 0
#endif

#if __has_include("Features/ExponentialHeightFog.h")
#	define STREAMLOD_HOST_HAS_EXP_HEIGHT_FOG 1
#	include "Features/ExponentialHeightFog.h"
#else
#	define STREAMLOD_HOST_HAS_EXP_HEIGHT_FOG 0
#endif

#if __has_include("Features/IBL.h")
#	define STREAMLOD_HOST_HAS_IBL 1
#	include "Features/IBL.h"
#else
#	define STREAMLOD_HOST_HAS_IBL 0
#endif

#if __has_include("Features/LinearLighting.h")
#	define STREAMLOD_HOST_HAS_LINEAR_LIGHTING 1
#	include "Features/LinearLighting.h"
#else
#	define STREAMLOD_HOST_HAS_LINEAR_LIGHTING 0
#endif

#if __has_include("Features/TerrainShadows.h")
#	define STREAMLOD_HOST_HAS_TERRAIN_SHADOWS 1
#	include "Features/TerrainShadows.h"
#else
#	define STREAMLOD_HOST_HAS_TERRAIN_SHADOWS 0
#endif

#if __has_include("TruePBR.h")
#	define STREAMLOD_HOST_HAS_TRUE_PBR 1
#	include "TruePBR.h"
#else
#	define STREAMLOD_HOST_HAS_TRUE_PBR 0
#endif

#if __has_include("Features/ReverseZ.h")
#	define STREAMLOD_HOST_HAS_REVERSE_Z_FEATURE 1
#	include "Features/ReverseZ.h"
#else
#	define STREAMLOD_HOST_HAS_REVERSE_Z_FEATURE 0
#endif

#if __has_include("Features/Skylighting.h")
#	define STREAMLOD_HOST_HAS_SKYLIGHTING 1
#	include "Features/Skylighting.h"
#else
#	define STREAMLOD_HOST_HAS_SKYLIGHTING 0
#endif

#if __has_include("Features/TerrainBlending.h")
#	define STREAMLOD_HOST_HAS_TERRAIN_BLENDING 1
#	include "Features/TerrainBlending.h"
#else
#	define STREAMLOD_HOST_HAS_TERRAIN_BLENDING 0
#endif

#if __has_include("Features/LODBlending.h")
#	define STREAMLOD_HOST_HAS_LOD_BLENDING 1
#	include "Features/LODBlending.h"
#else
#	define STREAMLOD_HOST_HAS_LOD_BLENDING 0
#endif

#if __has_include("Features/WetnessEffects.h")
#	define STREAMLOD_HOST_HAS_WETNESS_EFFECTS 1
#	include "Features/WetnessEffects.h"
#else
#	define STREAMLOD_HOST_HAS_WETNESS_EFFECTS 0
#endif

#if __has_include("Features/SnowCover.h")
#	define STREAMLOD_HOST_HAS_SNOW_COVER 1
#	include "Features/SnowCover.h"
#else
#	define STREAMLOD_HOST_HAS_SNOW_COVER 0
#endif

#if __has_include("Features/GrassOptimizations.h")
#	define STREAMLOD_HOST_HAS_GRASS_OPTIMIZATIONS 1
#	include "Features/GrassOptimizations.h"
#else
#	define STREAMLOD_HOST_HAS_GRASS_OPTIMIZATIONS 0
#endif

#if __has_include("Features/TerrainVariation.h")
#	define STREAMLOD_HOST_HAS_TERRAIN_VARIATION 1
#	include "Features/TerrainVariation.h"
#else
#	define STREAMLOD_HOST_HAS_TERRAIN_VARIATION 0
#endif

#if __has_include("Features/ScreenshotFeature.h")
#	define STREAMLOD_HOST_HAS_SCREENSHOT_FEATURE 1
#	include "Features/ScreenshotFeature.h"
#else
#	define STREAMLOD_HOST_HAS_SCREENSHOT_FEATURE 0
#endif

#if __has_include("Features/Upscaling.h")
#	define STREAMLOD_HOST_HAS_UPSCALING 1
#	include "Features/Upscaling.h"
#else
#	define STREAMLOD_HOST_HAS_UPSCALING 0
#endif

#if __has_include("Utils/VersionedRelocation.h")
#	define STREAMLOD_HOST_HAS_VERSIONED_RELOCATION 1
#	include "Utils/VersionedRelocation.h"
#else
#	define STREAMLOD_HOST_HAS_VERSIONED_RELOCATION 0
#endif

// Detect whether the host fork promoted HiZPyramid to `src/HiZPyramid.h`
// (Bottle-Compendium / upstream skyrim-community-shaders) or keeps it under GrassOptimizations
// (older Bottled-Shaders dev).
#if __has_include("HiZPyramid.h")
#	define STREAMLOD_HOST_SHARED_HIZ 1
#	include "HiZPyramid.h"
#elif __has_include("Features/GrassOptimizations/HiZPyramid.h")
#	define STREAMLOD_HOST_SHARED_HIZ 0
#	include "Features/GrassOptimizations/HiZPyramid.h"
#else
#	error "StreamLOD HostBridge: could not locate HiZPyramid.h in host repository"
#endif

namespace streamlod::host
{
struct HiZSnapshot
{
	ID3D11ShaderResourceView* srv = nullptr;
	float width = 0.0f;
	float height = 0.0f;
	float texelPixels = 4.0f;
	float mipCount = 1.0f;
	float uvScaleX = 1.0f;
	float uvScaleY = 1.0f;
	bool valid = false;
};

struct WeatherFogSnapshot
{
	float nearColor[3]{ 0.5f, 0.55f, 0.65f };
	float farColor[3]{ 0.6f, 0.65f, 0.75f };
	// Matches Lighting.hlsl FogParam layout:
	// x = fogNear / (fogFar - fogNear)
	// y = 1.0 / (fogFar - fogNear)
	// z = fogPower
	// w = fogMax (clamp)
	float fogParam[4]{ 0.0f, 0.0f, 1.0f, 1.0f };
	bool valid = false;
};

// Auto-detects Reverse-Z vs Standard-Z from the host's ReverseZ feature (when present)
// or Skyrim's live camera projection parameters (`Util::GetCameraData()`).
[[nodiscard]] inline bool IsReverseZActive() noexcept
{
#if defined(STREAMLOD_FORCE_REVERSE_Z)
	return STREAMLOD_FORCE_REVERSE_Z != 0;
#elif STREAMLOD_HOST_HAS_REVERSE_Z_FEATURE
	return globals::features::reverseZ.IsActive();
#else
	const auto cd = Util::GetCameraData();
	const float denom0 = cd.x;
	const float denom1 = cd.x - cd.z;
	if (std::abs(denom0) < 1e-6f || std::abs(denom1) < 1e-6f) {
		return false;
	}
	const float linearAt0 = cd.w / denom0;
	const float linearAt1 = cd.w / denom1;
	return linearAt0 > linearAt1;
#endif
}

// True ONLY while a water-reflection cubemap render pass is actively executing.
// IMPORTANT: Do NOT use `globals::state->activeReflections` for pass gating — Bottled-Shaders
// sets `activeReflections = true` in `Deferred::ReflectionsPrepasses()` before `Main_RenderDepth`
// and leaves it sticky until `State::Reset()` after `Present()`.
[[nodiscard]] inline bool IsInReflectionPass() noexcept
{
	if (!globals::state) {
		return false;
	}
	if constexpr (requires {
		globals::state->permutationData.ExtraShaderDescriptor;
		State::ExtraShaderDescriptors::IsReflections;
	}) {
		return (globals::state->permutationData.ExtraShaderDescriptor &
		        static_cast<std::uint32_t>(State::ExtraShaderDescriptors::IsReflections)) != 0u;
	} else {
		return false;
	}
}

// True while Skylighting is rendering its zenith/occlusion pass (we keep vanilla `.bto` active there
// so Skylighting occlusion maps continue to see distant architecture/mountains).
[[nodiscard]] inline bool IsInSkylightingOcclusionPass() noexcept
{
#if STREAMLOD_HOST_HAS_SKYLIGHTING
	if constexpr (requires {
		globals::features::skylighting.loaded;
		globals::features::skylighting.inOcclusion;
	}) {
		return globals::features::skylighting.loaded && globals::features::skylighting.inOcclusion;
	}
#endif
	return false;
}

// True when TerrainBlending is either absent/unloaded/disabled OR is currently inside the
// exact main world Z-prepass callsite (`35560/36559 + Select(0x395, 0x395, 0x3B3)`).
// Prevents a Detours hook on `Main_RenderDepth` from firing on secondary callers (shadows,
// reflections, first-person, etc.).
[[nodiscard]] inline bool IsTerrainBlendingInMainDepthPass() noexcept
{
#if STREAMLOD_HOST_HAS_TERRAIN_BLENDING
	if (globals::features::terrainBlending.loaded && globals::features::terrainBlending.settings.Enabled) {
		return globals::features::terrainBlending.renderDepth;
	}
#endif
	return true;
}

// Diagnostic state for TerrainBlending::renderDepth (-1 = absent/disabled, 0 = false, 1 = true).
[[nodiscard]] inline int GetTerrainBlendingRenderDepthState() noexcept
{
#if STREAMLOD_HOST_HAS_TERRAIN_BLENDING
	if (globals::features::terrainBlending.loaded && globals::features::terrainBlending.settings.Enabled) {
		return globals::features::terrainBlending.renderDepth ? 1 : 0;
	}
#endif
	return -1;
}

struct PerFrameValidation
{
	bool valid = false;
	bool hasCachedFrameBuffer = false;
	bool eyeMatch = false;
	bool orientMatch = false;
	bool fovMatch = false;
	bool perspective = false;
	bool reversed = false;
	float eyeDist = -1.0f;
	float fwdDot = 0.0f;
	float upDot = 0.0f;
	std::int32_t shadowDepthStencil = -1;
};

// Exact 720-byte layout matching `Common/FrameBuffer.hlsli` (`cbuffer PerFrame : register(b12)`)
// and `globals::FrameBuffer`.
struct alignas(16) FallbackPerFrameCB
{
	Matrix CameraView{};
	Matrix CameraProj{};
	Matrix CameraViewProj{};
	Matrix CameraViewProjUnjittered{};
	Matrix CameraPreviousViewProjUnjittered{};
	Matrix CameraProjUnjittered{};
	Matrix CameraProjUnjitteredInverse{};
	Matrix CameraViewInverse{};
	Matrix CameraViewProjInverse{};
	Matrix CameraProjInverse{};
	float4 CameraPosAdjust{};
	float4 CameraPreviousPosAdjust{};
	float4 FrameParams{};
	float4 DynamicResolutionParams1{};
	float4 DynamicResolutionParams2{};
};
static_assert(sizeof(FallbackPerFrameCB) == 720);
STATIC_ASSERT_ALIGNAS_16(FallbackPerFrameCB);

// Returns true when the current host state is showing a full-screen menu (Main, Loading, Stats)
// where exterior world LOD / post-deferred overlays should never render.
[[nodiscard]] inline bool IsFullScreenOrLoadingMenuOpen() noexcept
{
	const auto* state = globals::state;
	if (!state) {
		return false;
	}
	if constexpr (requires { state->IsFullScreenMenuOpen(); }) {
		if (state->IsFullScreenMenuOpen()) {
			return true;
		}
	}
	if constexpr (requires { state->isMainMenuOpen; }) {
		if (state->isMainMenuOpen) {
			return true;
		}
	}
	if constexpr (requires { state->isLoadingMenuOpen; }) {
		if (state->isLoadingMenuOpen) {
			return true;
		}
	}
	if constexpr (requires { state->isStatsMenuOpen; }) {
		if (state->isStatsMenuOpen) {
			return true;
		}
	}
	return false;
}

// Copies the host's last-uploaded 720-byte `b12` PerFrame constant buffer snapshot into `outCB`.
[[nodiscard]] inline bool SnapshotCachedFrameBuffer(FallbackPerFrameCB& outCB) noexcept
{
	if constexpr (requires { globals::game::frameBufferCached.data; }) {
		if constexpr (sizeof(globals::game::frameBufferCached.data) == sizeof(FallbackPerFrameCB)) {
			std::memcpy(&outCB, &globals::game::frameBufferCached.data, sizeof(FallbackPerFrameCB));
			return true;
		}
	}
	return false;
}

// Returns true iff `shadowState->cameraData.projMat` currently holds a Reverse-Z perspective
// projection, mirroring `ReverseZ::PublishedProjectionIsReversed()` (`ReverseZ::g_projectionReversed`).
[[nodiscard]] inline bool IsShadowStateProjectionReversed() noexcept
{
	auto* shadowState = globals::game::shadowState;
	if (!shadowState) {
		return false;
	}
	const auto& p = shadowState->GetRuntimeData().cameraData.getEye().projMat;
	if (!std::isfinite(p.m[2][2]) || !std::isfinite(p.m[3][3]) || std::abs(p.m[3][3]) > 1e-4f) {
		return false;
	}
	const float rowDev = std::abs(std::abs(p.m[2][3]) - 1.0f);
	const float colDev = std::abs(std::abs(p.m[3][2]) - 1.0f);
	const bool isRow2 = std::isfinite(p.m[2][3]) && rowDev < 1e-3f;
	const bool isCol2 = std::isfinite(p.m[3][2]) && colDev < 1e-3f;
	if (!isRow2 && !isCol2) {
		return false;
	}
	const bool useRow2 = isRow2 && (!isCol2 || rowDev <= colDev);
	const float persp = useRow2 ? p.m[2][3] : p.m[3][2];
	return (p.m[2][2] * persp) < 0.0f;
}

namespace detail
{
[[nodiscard]] inline float SafeUnitDot(
	float ax, float ay, float az,
	float bx, float by, float bz) noexcept
{
	const float la2 = ax * ax + ay * ay + az * az;
	const float lb2 = bx * bx + by * by + bz * bz;
	if (!std::isfinite(la2) || !std::isfinite(lb2) || la2 < 1e-8f || lb2 < 1e-8f) {
		return 0.0f;
	}
	const float d = (ax * bx + ay * by + az * bz) / std::sqrt(la2 * lb2);
	return std::isfinite(d) ? d : 0.0f;
}
} // namespace detail

// Validates that `*globals::game::perFrame` (`b12`, mirrored by `globals::game::frameBufferCached`)
// currently holds a perspective world camera matching `cam` (eye, orientation, FOV) and the
// expected Reverse-Z polarity. Rejects shadow/skylighting ortho cameras, water reflection cubemap
// faces, sky/first-person cameras, and stale rotated frames.
[[nodiscard]] inline PerFrameValidation ValidatePerFrameCamera(
	const RE::NiCamera& cam,
	bool expectReverseZ) noexcept
{
	PerFrameValidation out{};
	if (globals::game::shadowState) {
		out.shadowDepthStencil = static_cast<std::int32_t>(globals::game::shadowState->GetRuntimeData().depthStencil);
	}

	if constexpr (requires { globals::game::frameBufferCached; }) {
		out.hasCachedFrameBuffer = true;
		const auto& fb = globals::game::frameBufferCached;
		const auto& pos = fb.GetCameraPosAdjust();
		const auto& view = fb.GetCameraView();
		const auto& proj = fb.GetCameraProj();

		const float dx = pos.x - cam.world.translate.x;
		const float dy = pos.y - cam.world.translate.y;
		const float dz = pos.z - cam.world.translate.z;
		const float distSq = dx * dx + dy * dy + dz * dz;
		out.eyeDist = std::isfinite(distSq) ? std::sqrt(distSq) : 1e30f;
		out.eyeMatch = std::isfinite(out.eyeDist) && out.eyeDist < 64.0f;

		// HLSL row_major CameraView rows 1 and 2 are world-space Up and Forward axes
		// (matching FidelityFX/Streamline `CameraViewInverse.Transpose()` and `mul(CameraView, posWS)`).
		const auto& rot = cam.world.rotate;
		out.fwdDot = detail::SafeUnitDot(
			view.m[2][0], view.m[2][1], view.m[2][2],
			rot.entry[0][0], rot.entry[1][0], rot.entry[2][0]);
		out.upDot = detail::SafeUnitDot(
			view.m[1][0], view.m[1][1], view.m[1][2],
			rot.entry[0][1], rot.entry[1][1], rot.entry[2][1]);
		out.orientMatch = (out.fwdDot > 0.99f) && (out.upDot > 0.99f);

		out.perspective =
			std::isfinite(proj.m[2][2]) &&
			std::isfinite(proj.m[3][2]) &&
			std::isfinite(proj.m[3][3]) &&
			std::abs(proj.m[3][3]) < 1e-4f &&
			std::abs(std::abs(proj.m[3][2]) - 1.0f) < 1e-3f;
		out.reversed = out.perspective && (proj.m[2][2] * proj.m[3][2] < 0.0f);

		// Verify projection X/Y scale matches `cam.viewFrustum` (rejects 1st-person near=5/different-FOV
		// camera and 90x90 cubemap faces that happen to share eye position).
		const auto& vf = cam.GetRuntimeData2().viewFrustum;
		const float frustW = vf.fRight - vf.fLeft;
		const float frustH = vf.fTop - vf.fBottom;
		if (!vf.bOrtho && std::isfinite(frustW) && std::isfinite(frustH) && frustW > 1e-4f && frustH > 1e-4f) {
			const float expP00 = 2.0f / frustW;
			const float expP11 = 2.0f / frustH;
			const float gotP00 = std::abs(proj.m[0][0]);
			const float gotP11 = std::abs(proj.m[1][1]);
			out.fovMatch =
				std::isfinite(gotP00) && std::isfinite(gotP11) &&
				(std::abs(gotP00 - expP00) <= std::max(0.06f, 0.06f * expP00)) &&
				(std::abs(gotP11 - expP11) <= std::max(0.06f, 0.06f * expP11));
		} else {
			out.fovMatch = out.perspective;
		}

		out.valid = out.eyeMatch && out.orientMatch && out.fovMatch && out.perspective && (!expectReverseZ || out.reversed);
	}

	return out;
}

// Checks whether `shadowState->cameraData` & `posAdjust` currently hold `cam` with the expected
// orientation and Reverse-Z polarity (which also reflects whether ReverseZ's `g_projectionReversed` is aligned).
[[nodiscard]] inline bool IsShadowStateCameraReady(
	const RE::NiCamera& cam,
	bool expectReverseZ) noexcept
{
	auto* shadowState = globals::game::shadowState;
	if (!shadowState) {
		return false;
	}
	auto& rt = shadowState->GetRuntimeData();
	const auto pos = rt.posAdjust.getEye();
	const float dx = pos.x - cam.world.translate.x;
	const float dy = pos.y - cam.world.translate.y;
	const float dz = pos.z - cam.world.translate.z;
	const float distSq = dx * dx + dy * dy + dz * dz;
	if (!std::isfinite(distSq) || distSq >= 64.0f * 64.0f) {
		return false;
	}

	const auto vd = rt.cameraData.getEye();
	const auto& p = vd.projMat;
	if (!std::isfinite(p.m[2][2]) || !std::isfinite(p.m[3][3]) || std::abs(p.m[3][3]) > 1e-4f) {
		return false;
	}
	const float rowDev = std::abs(std::abs(p.m[2][3]) - 1.0f);
	const float colDev = std::abs(std::abs(p.m[3][2]) - 1.0f);
	const bool isRow2 = std::isfinite(p.m[2][3]) && rowDev < 1e-3f;
	const bool isCol2 = std::isfinite(p.m[3][2]) && colDev < 1e-3f;
	if (!isRow2 && !isCol2) {
		return false;
	}
	const bool useRow2 = isRow2 && (!isCol2 || rowDev <= colDev);
	const float persp = useRow2 ? p.m[2][3] : p.m[3][2];
	const bool reversed = (p.m[2][2] * persp) < 0.0f;
	if (expectReverseZ && !reversed) {
		return false;
	}

	// Row-vector `viewMat` has Forward/Up in columns 2/1; column-vector has them in rows 2/1.
	const auto& v = vd.viewMat;
	const auto& rot = cam.world.rotate;
	const float fwdDot = useRow2
		? detail::SafeUnitDot(v.m[0][2], v.m[1][2], v.m[2][2], rot.entry[0][0], rot.entry[1][0], rot.entry[2][0])
		: detail::SafeUnitDot(v.m[2][0], v.m[2][1], v.m[2][2], rot.entry[0][0], rot.entry[1][0], rot.entry[2][0]);
	const float upDot = useRow2
		? detail::SafeUnitDot(v.m[0][1], v.m[1][1], v.m[2][1], rot.entry[0][1], rot.entry[1][1], rot.entry[2][1])
		: detail::SafeUnitDot(v.m[1][0], v.m[1][1], v.m[1][2], rot.entry[0][1], rot.entry[1][1], rot.entry[2][1]);
	return (fwdDot > 0.99f) && (upDot > 0.99f);
}

// Publishes `cam` via `graphicsState->SetCameraData(cam, 1)` (ensuring ReverseZ's
// `g_projectionReversed` is synced) and builds a verified 720-byte `FrameBuffer` constant buffer
// transposed into HLSL `row_major` column-vector layout for binding to `b12`.
[[nodiscard]] inline bool BuildFallbackPerFrameBuffer(
	RE::NiCamera* cam,
	bool reverseZ,
	FallbackPerFrameCB& outCB) noexcept
{
	if (!cam || !globals::game::graphicsState || !globals::game::shadowState) {
		return false;
	}

	globals::game::graphicsState->SetCameraData(cam, 1);

	auto& rt = globals::game::shadowState->GetRuntimeData();
	const auto vd = rt.cameraData.getEye();
	const auto pos = rt.posAdjust.getEye();
	const auto prevPos = rt.previousPosAdjust.getEye();

	const float dx = pos.x - cam->world.translate.x;
	const float dy = pos.y - cam->world.translate.y;
	const float dz = pos.z - cam->world.translate.z;
	const float distSq = dx * dx + dy * dy + dz * dz;
	if (!std::isfinite(distSq) || distSq >= 64.0f * 64.0f) {
		return false;
	}

	const float colDev = std::abs(std::abs(vd.projMat.m[3][2]) - 1.0f);
	const float rowDev = std::abs(std::abs(vd.projMat.m[2][3]) - 1.0f);
	const bool isRow2 = std::isfinite(vd.projMat.m[3][3]) && std::abs(vd.projMat.m[3][3]) < 1e-4f &&
	                    std::isfinite(vd.projMat.m[2][3]) && rowDev < 1e-3f;
	const bool isCol2 = std::isfinite(vd.projMat.m[3][3]) && std::abs(vd.projMat.m[3][3]) < 1e-4f &&
	                    std::isfinite(vd.projMat.m[3][2]) && colDev < 1e-3f;
	if (!isRow2 && !isCol2) {
		return false;
	}

	const bool transposeForHlsl = isRow2 && (!isCol2 || rowDev <= colDev);
	const auto toHlsl = [transposeForHlsl](const Matrix& m) -> Matrix {
		return transposeForHlsl ? m.Transpose() : m;
	};

	outCB = {};
	outCB.CameraView = toHlsl(vd.viewMat);
	outCB.CameraProj = toHlsl(vd.projMat);
	outCB.CameraViewProj = toHlsl(vd.viewProjMat);
	outCB.CameraViewProjUnjittered = toHlsl(vd.viewProjMatrixUnjittered);
	outCB.CameraPreviousViewProjUnjittered = toHlsl(vd.previousViewProjMatrixUnjittered);
	outCB.CameraProjUnjittered = toHlsl(vd.projMatrixUnjittered);

	// Verify final HLSL row_major column-vector projection matrix invariants.
	const bool uploadedPersp =
		std::isfinite(outCB.CameraProj.m[2][2]) &&
		std::isfinite(outCB.CameraProj.m[3][2]) &&
		std::isfinite(outCB.CameraProj.m[3][3]) &&
		std::abs(outCB.CameraProj.m[3][3]) < 1e-4f &&
		std::abs(std::abs(outCB.CameraProj.m[3][2]) - 1.0f) < 1e-3f;
	if (!uploadedPersp) {
		return false;
	}
	if (reverseZ && !(outCB.CameraProj.m[2][2] * outCB.CameraProj.m[3][2] < 0.0f)) {
		return false;
	}

	const float vpNorm =
		std::abs(outCB.CameraViewProj.m[0][0]) +
		std::abs(outCB.CameraViewProj.m[1][1]) +
		std::abs(outCB.CameraViewProj.m[2][2]) +
		std::abs(outCB.CameraViewProj.m[3][2]);
	if (!std::isfinite(vpNorm) || vpNorm < 1e-5f) {
		return false;
	}

	outCB.CameraProjUnjitteredInverse = outCB.CameraProjUnjittered.Invert();
	outCB.CameraViewInverse = outCB.CameraView.Invert();
	outCB.CameraViewProjInverse = outCB.CameraViewProj.Invert();
	outCB.CameraProjInverse = outCB.CameraProj.Invert();

	float drClampOffset = 0.0f;
	float4 frameParams{ 1.0f / 2.2f, 0.0f, 0.0f, 0.0f };
	if constexpr (requires { globals::game::frameBufferCached; }) {
		const auto& fb = globals::game::frameBufferCached;
		const auto& cachedPrevPos = fb.GetCameraPreviousPosAdjust();
		if (std::isfinite(cachedPrevPos.w)) {
			drClampOffset = cachedPrevPos.w;
		}
		const auto& cachedFp = fb.GetFrameParams();
		if (std::isfinite(cachedFp.x) && cachedFp.x > 0.0f) {
			frameParams = cachedFp;
		}
	}

	outCB.CameraPosAdjust = float4{ pos.x, pos.y, pos.z, 0.0f };
	outCB.CameraPreviousPosAdjust = float4{ prevPos.x, prevPos.y, prevPos.z, drClampOffset };
	outCB.FrameParams = frameParams;

	const auto& gsRt = globals::game::graphicsState->GetRuntimeData();
	const float drW = (gsRt.dynamicResolutionWidthRatio > 1e-4f && gsRt.dynamicResolutionWidthRatio <= 1.0f)
		? gsRt.dynamicResolutionWidthRatio
		: 1.0f;
	const float drH = (gsRt.dynamicResolutionHeightRatio > 1e-4f && gsRt.dynamicResolutionHeightRatio <= 1.0f)
		? gsRt.dynamicResolutionHeightRatio
		: 1.0f;
	const float drPrevW = (gsRt.dynamicResolutionPreviousWidthRatio > 1e-4f && gsRt.dynamicResolutionPreviousWidthRatio <= 1.0f)
		? gsRt.dynamicResolutionPreviousWidthRatio
		: drW;
	const float drPrevH = (gsRt.dynamicResolutionPreviousHeightRatio > 1e-4f && gsRt.dynamicResolutionPreviousHeightRatio <= 1.0f)
		? gsRt.dynamicResolutionPreviousHeightRatio
		: drH;

	outCB.DynamicResolutionParams1 = float4{ drW, drH, drPrevW, drPrevH };
	outCB.DynamicResolutionParams2 = float4{
		1.0f / drW,
		1.0f / drH,
		drW - drClampOffset,
		drPrevW - drClampOffset
	};
	return true;
}

// Resolves a relative path against Skyrim's game executable directory (matching ScreenshotFeature).
[[nodiscard]] inline std::filesystem::path ResolveGameRootPath(const std::filesystem::path& path)
{
	std::filesystem::path resolved;
	if (path.is_absolute()) {
		resolved = path;
	} else {
		wchar_t buffer[MAX_PATH]{};
		const DWORD length = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
		if (length > 0 && length < MAX_PATH) {
			resolved = std::filesystem::path(buffer).parent_path() / path;
		} else {
			std::error_code ec;
			resolved = std::filesystem::absolute(path, ec);
		}
	}
	resolved.make_preferred();
	return resolved;
}

struct SceneCaptureResult
{
	bool ok = false;
	std::string source;
	std::string error;
	std::uint32_t width = 0u;
	std::uint32_t height = 0u;
	std::uint32_t dxgiFormat = 0u;
	std::uint64_t bytesWritten = 0u;
};

namespace detail
{
[[nodiscard]] inline float HalfToFloat(std::uint16_t h) noexcept
{
	const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16;
	const std::uint32_t exp = (h >> 10) & 0x1Fu;
	const std::uint32_t mant = h & 0x03FFu;
	if (exp == 0u) {
		if (mant != 0u) {
			const float v = static_cast<float>(mant) * (1.0f / 16777216.0f);
			return (sign != 0u) ? -v : v;
		}
		return 0.0f;
	}
	const std::uint32_t bits = (exp == 31u)
		? (sign | 0x7F800000u | (mant << 13))
		: (sign | ((exp + 112u) << 23) | (mant << 13));
	float out = 0.0f;
	std::memcpy(&out, &bits, sizeof(out));
	return out;
}

[[nodiscard]] inline float UFloat11ToFloat(std::uint32_t v) noexcept
{
	const std::uint32_t exp = (v >> 6) & 0x1Fu;
	const std::uint32_t mant = v & 0x3Fu;
	if (exp == 0u) {
		return static_cast<float>(mant) * (1.0f / 1048576.0f);
	}
	if (exp == 31u) {
		return (mant == 0u) ? 1e30f : 0.0f;
	}
	const std::uint32_t bits = ((exp + 112u) << 23) | (mant << 17);
	float out = 0.0f;
	std::memcpy(&out, &bits, sizeof(out));
	return out;
}

[[nodiscard]] inline float UFloat10ToFloat(std::uint32_t v) noexcept
{
	const std::uint32_t exp = (v >> 5) & 0x1Fu;
	const std::uint32_t mant = v & 0x1Fu;
	if (exp == 0u) {
		return static_cast<float>(mant) * (1.0f / 524288.0f);
	}
	if (exp == 31u) {
		return (mant == 0u) ? 1e30f : 0.0f;
	}
	const std::uint32_t bits = ((exp + 112u) << 23) | (mant << 18);
	float out = 0.0f;
	std::memcpy(&out, &bits, sizeof(out));
	return out;
}

[[nodiscard]] inline std::uint8_t Float01ToUnorm8(float v) noexcept
{
	if (!std::isfinite(v) || v <= 0.0f) {
		return 0u;
	}
	if (v >= 1.0f) {
		return 255u;
	}
	return static_cast<std::uint8_t>(v * 255.0f + 0.5f);
}

[[nodiscard]] inline ID3D11Texture2D* ResolveRenderTargetTexture2D(
	const RE::BSGraphics::RenderTargetData& rt,
	winrt::com_ptr<ID3D11Texture2D>& keepAlive) noexcept
{
	if (rt.texture) {
		return rt.texture;
	}
	if (rt.SRV) {
		winrt::com_ptr<ID3D11Resource> res;
		rt.SRV->GetResource(res.put());
		if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), keepAlive.put_void()))) {
			return keepAlive.get();
		}
	}
	if (rt.RTV) {
		winrt::com_ptr<ID3D11Resource> res;
		rt.RTV->GetResource(res.put());
		if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), keepAlive.put_void()))) {
			return keepAlive.get();
		}
	}
	return nullptr;
}
} // namespace detail

// Captures the active post-tonemap scene texture directly to an uncompressed 24-bit BMP on disk
// via D3D11 staging readback (zero Windows Imaging Component / WIC dependency — works reliably
// under Wine/Proton as well as native Windows, and captures the HUD-less DX12 wrapped backbuffer
// when Bottled-Shaders' DX12 swap chain is active).
[[nodiscard]] inline SceneCaptureResult CaptureSceneTextureToBmp(const std::filesystem::path& outputPath)
{
	SceneCaptureResult res{};
	auto* device = globals::d3d::device;
	auto* ctx = globals::d3d::context;
	if (!device || !ctx) {
		res.error = "D3D11 device/context unavailable";
		return res;
	}

	winrt::com_ptr<ID3D11Texture2D> srcKeepAlive;
	ID3D11Texture2D* srcTex = nullptr;

#if STREAMLOD_HOST_HAS_UPSCALING
	if constexpr (requires {
		globals::features::upscaling.d3d12SwapChainActive;
		globals::features::upscaling.dx12SwapChain.swapChainBufferWrapped;
	}) {
		auto& upscaling = globals::features::upscaling;
		if (upscaling.d3d12SwapChainActive &&
			upscaling.dx12SwapChain.swapChainBufferWrapped &&
			upscaling.dx12SwapChain.swapChainBufferWrapped->resource11) {
			srcTex = upscaling.dx12SwapChain.swapChainBufferWrapped->resource11;
			res.source = "DX12SwapChain::swapChainBufferWrapped";
		}
	}
#endif

#if STREAMLOD_HOST_HAS_SCREENSHOT_FEATURE
	if (!srcTex) {
		if constexpr (requires { globals::features::screenshotFeature.GetFreshCleanScene(); }) {
			if (globals::features::screenshotFeature.loaded) {
				if (ID3D11Texture2D* clean = globals::features::screenshotFeature.GetFreshCleanScene()) {
					srcTex = clean;
					res.source = "ScreenshotFeature::CleanScene";
				}
			}
		}
	}
#endif

	if (!srcTex && globals::game::renderer) {
		const auto& fb = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kFRAMEBUFFER];
		srcTex = detail::ResolveRenderTargetTexture2D(fb, srcKeepAlive);
		if (srcTex) {
			res.source = "Renderer::kFRAMEBUFFER";
		}
	}

	if (!srcTex && globals::d3d::swapChain) {
		if (SUCCEEDED(globals::d3d::swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), srcKeepAlive.put_void())) && srcKeepAlive) {
			srcTex = srcKeepAlive.get();
			res.source = "SwapChain::BackBuffer0";
		}
	}

	if (!srcTex) {
		res.error = "No readable scene texture source available";
		return res;
	}

	D3D11_TEXTURE2D_DESC srcDesc{};
	srcTex->GetDesc(&srcDesc);
	res.width = srcDesc.Width;
	res.height = srcDesc.Height;
	res.dxgiFormat = static_cast<std::uint32_t>(srcDesc.Format);

	if (srcDesc.Width == 0u || srcDesc.Height == 0u || srcDesc.Width > 16384u || srcDesc.Height > 16384u) {
		res.error = "Invalid source texture dimensions";
		return res;
	}
	if (srcDesc.SampleDesc.Count > 1u) {
		res.error = "Multisampled scene texture not supported for direct staging copy";
		return res;
	}

	std::size_t srcBytesPerPixel = 0u;
	switch (srcDesc.Format) {
	case DXGI_FORMAT_R10G10B10A2_UNORM:
	case DXGI_FORMAT_R10G10B10A2_TYPELESS:
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8X8_UNORM:
	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8X8_TYPELESS:
	case DXGI_FORMAT_R11G11B10_FLOAT:
		srcBytesPerPixel = 4u;
		break;
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
	case DXGI_FORMAT_R16G16B16A16_TYPELESS:
		srcBytesPerPixel = 8u;
		break;
	default:
		res.error = "Unsupported DXGI_FORMAT for direct BMP capture";
		return res;
	}

	D3D11_TEXTURE2D_DESC stagingDesc = srcDesc;
	stagingDesc.MipLevels = 1u;
	stagingDesc.ArraySize = 1u;
	stagingDesc.SampleDesc.Count = 1u;
	stagingDesc.SampleDesc.Quality = 0u;
	stagingDesc.Usage = D3D11_USAGE_STAGING;
	stagingDesc.BindFlags = 0u;
	stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	stagingDesc.MiscFlags = 0u;

	winrt::com_ptr<ID3D11Texture2D> stagingTex;
	if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, stagingTex.put())) || !stagingTex) {
		res.error = "CreateTexture2D(staging) failed";
		return res;
	}

	ctx->CopySubresourceRegion(stagingTex.get(), 0u, 0u, 0u, 0u, srcTex, 0u, nullptr);

	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(ctx->Map(stagingTex.get(), 0u, D3D11_MAP_READ, 0u, &mapped)) || !mapped.pData || mapped.RowPitch == 0u) {
		res.error = "ID3D11DeviceContext::Map(staging) failed";
		return res;
	}

	const std::uint32_t w = srcDesc.Width;
	const std::uint32_t h = srcDesc.Height;
	const std::size_t bmpRowStride = (static_cast<std::size_t>(w) * 3u + 3u) & ~std::size_t(3u);
	const std::size_t pixelDataSize = bmpRowStride * static_cast<std::size_t>(h);
	constexpr std::size_t kBmpHeaderSize = 54u;

	std::vector<std::uint8_t> bmp(kBmpHeaderSize + pixelDataSize, 0u);

	// 14-byte BITMAPFILEHEADER + 40-byte BITMAPINFOHEADER (little-endian, uncompressed 24-bit BGR)
	auto writeU16 = [&bmp](std::size_t off, std::uint16_t v) {
		bmp[off + 0u] = static_cast<std::uint8_t>(v & 0xFFu);
		bmp[off + 1u] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
	};
	auto writeU32 = [&bmp](std::size_t off, std::uint32_t v) {
		bmp[off + 0u] = static_cast<std::uint8_t>(v & 0xFFu);
		bmp[off + 1u] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
		bmp[off + 2u] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
		bmp[off + 3u] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
	};

	bmp[0] = 'B';
	bmp[1] = 'M';
	writeU32(2u, static_cast<std::uint32_t>(bmp.size()));
	writeU32(6u, 0u);
	writeU32(10u, static_cast<std::uint32_t>(kBmpHeaderSize));
	writeU32(14u, 40u);
	writeU32(18u, w);
	writeU32(22u, h); // positive = bottom-up DIB
	writeU16(26u, 1u);
	writeU16(28u, 24u);
	writeU32(30u, 0u); // BI_RGB
	writeU32(34u, static_cast<std::uint32_t>(pixelDataSize));
	writeU32(38u, 2835u);
	writeU32(42u, 2835u);
	writeU32(46u, 0u);
	writeU32(50u, 0u);

	const auto* srcBase = static_cast<const std::uint8_t*>(mapped.pData);
	const std::size_t mappedDepth = (mapped.DepthPitch != 0u)
		? static_cast<std::size_t>(mapped.DepthPitch)
		: (static_cast<std::size_t>(mapped.RowPitch) * static_cast<std::size_t>(h));
	const std::size_t safeRows = std::min<std::size_t>(h, mappedDepth / static_cast<std::size_t>(mapped.RowPitch));
	const std::size_t safeCols = std::min<std::size_t>(w, static_cast<std::size_t>(mapped.RowPitch) / srcBytesPerPixel);

	for (std::size_t srcY = 0u; srcY < safeRows; ++srcY) {
		const std::uint8_t* srcRow = srcBase + srcY * static_cast<std::size_t>(mapped.RowPitch);
		const std::size_t dstY = static_cast<std::size_t>(h - 1u) - srcY;
		std::uint8_t* dstRow = bmp.data() + kBmpHeaderSize + dstY * bmpRowStride;

		switch (srcDesc.Format) {
		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R10G10B10A2_TYPELESS: {
			const auto* px = reinterpret_cast<const std::uint32_t*>(srcRow);
			for (std::size_t x = 0u; x < safeCols; ++x) {
				const std::uint32_t v = px[x];
				const std::uint32_t r10 = v & 0x3FFu;
				const std::uint32_t g10 = (v >> 10) & 0x3FFu;
				const std::uint32_t b10 = (v >> 20) & 0x3FFu;
				dstRow[x * 3u + 0u] = static_cast<std::uint8_t>((b10 * 255u + 511u) / 1023u);
				dstRow[x * 3u + 1u] = static_cast<std::uint8_t>((g10 * 255u + 511u) / 1023u);
				dstRow[x * 3u + 2u] = static_cast<std::uint8_t>((r10 * 255u + 511u) / 1023u);
			}
			break;
		}
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_TYPELESS: {
			for (std::size_t x = 0u; x < safeCols; ++x) {
				dstRow[x * 3u + 0u] = srcRow[x * 4u + 2u];
				dstRow[x * 3u + 1u] = srcRow[x * 4u + 1u];
				dstRow[x * 3u + 2u] = srcRow[x * 4u + 0u];
			}
			break;
		}
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8A8_TYPELESS:
		case DXGI_FORMAT_B8G8R8X8_UNORM:
		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8X8_TYPELESS: {
			for (std::size_t x = 0u; x < safeCols; ++x) {
				dstRow[x * 3u + 0u] = srcRow[x * 4u + 0u];
				dstRow[x * 3u + 1u] = srcRow[x * 4u + 1u];
				dstRow[x * 3u + 2u] = srcRow[x * 4u + 2u];
			}
			break;
		}
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_TYPELESS: {
			const auto* px = reinterpret_cast<const std::uint16_t*>(srcRow);
			for (std::size_t x = 0u; x < safeCols; ++x) {
				dstRow[x * 3u + 0u] = detail::Float01ToUnorm8(detail::HalfToFloat(px[x * 4u + 2u]));
				dstRow[x * 3u + 1u] = detail::Float01ToUnorm8(detail::HalfToFloat(px[x * 4u + 1u]));
				dstRow[x * 3u + 2u] = detail::Float01ToUnorm8(detail::HalfToFloat(px[x * 4u + 0u]));
			}
			break;
		}
		case DXGI_FORMAT_R11G11B10_FLOAT: {
			const auto* px = reinterpret_cast<const std::uint32_t*>(srcRow);
			for (std::size_t x = 0u; x < safeCols; ++x) {
				const std::uint32_t v = px[x];
				dstRow[x * 3u + 0u] = detail::Float01ToUnorm8(detail::UFloat10ToFloat((v >> 22) & 0x3FFu));
				dstRow[x * 3u + 1u] = detail::Float01ToUnorm8(detail::UFloat11ToFloat((v >> 11) & 0x7FFu));
				dstRow[x * 3u + 2u] = detail::Float01ToUnorm8(detail::UFloat11ToFloat(v & 0x7FFu));
			}
			break;
		}
		default:
			break;
		}
	}

	ctx->Unmap(stagingTex.get(), 0u);

	std::filesystem::path normPath = outputPath;
	normPath.make_preferred();
	std::error_code ec;
	if (normPath.has_parent_path()) {
		std::filesystem::create_directories(normPath.parent_path(), ec);
	}
	std::filesystem::path tmpPath = normPath;
	tmpPath += ".tmp";
	{
		std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
		if (!ofs.is_open()) {
			res.error = "Failed to open temporary BMP file for writing";
			return res;
		}
		ofs.write(reinterpret_cast<const char*>(bmp.data()), static_cast<std::streamsize>(bmp.size()));
		ofs.flush();
		if (!ofs.good()) {
			res.error = "Failed writing BMP data to disk";
			std::filesystem::remove(tmpPath, ec);
			return res;
		}
	}

	ec.clear();
	std::filesystem::rename(tmpPath, normPath, ec);
	if (ec) {
		ec.clear();
		std::filesystem::remove(normPath, ec);
		ec.clear();
		std::filesystem::rename(tmpPath, normPath, ec);
		if (ec) {
			std::filesystem::remove(tmpPath, ec);
			res.error = "Failed finalizing BMP file rename";
			return res;
		}
	}

	res.ok = true;
	res.bytesWritten = static_cast<std::uint64_t>(bmp.size());
	return res;
}

// True when the host's ReverseZ feature hooks ID3D11DeviceContext::OMSetDepthStencilState
// and automatically flips D3D11_COMPARISON_LESS_EQUAL -> GREATER_EQUAL for main depth targets.
// Passing an already-reversed state in that case would double-flip back to LESS_EQUAL!
[[nodiscard]] inline bool HostAutoFlipsDepthStencilState() noexcept
{
#if STREAMLOD_HOST_HAS_REVERSE_Z_FEATURE
	return globals::features::reverseZ.IsActive();
#else
	return false;
#endif
}

// Detects at shader-compile time whether the host shader tree uses upstream CS's
// `Common/ColorManagement.hlsli` split or Bottled-Shaders' unified `Common/Color.hlsli`.
[[nodiscard]] inline bool HostUsesColorManagementHeader()
{
	std::error_code ec;
	return std::filesystem::exists(L"Data\\Shaders\\Common\\ColorManagement.hlsli", ec);
}

// Detects whether the host shader tree provides `Common/PreExposure.hlsli` (Bottled-Shaders 2.x).
[[nodiscard]] inline bool HostUsesPreExposureHeader()
{
	std::error_code ec;
	return std::filesystem::exists(L"Data\\Shaders\\Common\\PreExposure.hlsli", ec);
}

template <typename T>
[[nodiscard]] inline bool IsHostLinearLightingActive(const T& linearLighting) noexcept
{
	if (!linearLighting.loaded) {
		return false;
	}
	if constexpr (requires { linearLighting.IsLinearLightingActive(); }) {
		return linearLighting.IsLinearLightingActive();
	} else if constexpr (requires { linearLighting.settings.enableLinearLighting; }) {
		return linearLighting.settings.enableLinearLighting != 0u;
	} else {
		return false;
	}
}

// Queries whether Terrain Variation's LOD tiling breakup should be applied when baking StreamLOD
// terrain RVT pages. Follows the host's live `Terrain Variation -> Apply to LOD Terrain` toggle
// when loaded, and defaults to true on forks without a TerrainVariation feature.
[[nodiscard]] inline bool IsHostTerrainVariationLodEnabled() noexcept
{
#if STREAMLOD_HOST_HAS_TERRAIN_VARIATION
	if (globals::features::terrainVariation.loaded) {
		return globals::features::terrainVariation.settings.enableLODTerrainTilingFix != 0u;
	}
#endif
	return true;
}

// Appends host-active rendering feature defines (Linear Lighting, Effects11, TruePBR,
// Terrain Shadows, Cloud Shadows, IBL, Exponential Height Fog, Reverse-Z, ColorManagement)
// so StreamLOD shaders match the host's exact lighting and atmospheric pipeline.
inline void AppendHostShaderDefines(
	std::vector<std::pair<const char*, const char*>>& defines,
	bool deferredPass,
	bool reverseZ)
{
	const bool usesColorManagement = HostUsesColorManagementHeader();
	const bool usesPreExposure = HostUsesPreExposureHeader();
	if (deferredPass) {
		defines.push_back({ "DEFERRED", "1" });
	}
	if (reverseZ) {
		defines.push_back({ "STREAMLOD_REVERSE_Z", "1" });
	}
	if (usesPreExposure) {
		defines.push_back({ "STREAMLOD_HOST_HAS_PRE_EXPOSURE", "1" });
	}
	if (usesColorManagement) {
		defines.push_back({ "STREAMLOD_HOST_CS_COLOR_MANAGEMENT", "1" });
		// Upstream CS treats ENABLE_LL as a compile-time define; Bottled-Shaders defines
		// `#define ENABLE_LL SharedData::linearLightingSettings.enableLinearLighting`
		// inside Common/Color.hlsli, so defining it via /D there would clash.
#if STREAMLOD_HOST_HAS_LINEAR_LIGHTING
		if (IsHostLinearLightingActive(globals::features::linearLighting)) {
			defines.push_back({ "ENABLE_LL", "" });
		}
#endif
	}
#if STREAMLOD_HOST_HAS_EFFECTS11
	if (globals::features::effects11.loaded) {
		defines.push_back({ "EFFECTS11", "1" });
	}
#endif
#if STREAMLOD_HOST_HAS_TRUE_PBR
	if (globals::features::truePBR.loaded) {
		defines.push_back({ "TRUE_PBR", "1" });
	}
#endif
#if STREAMLOD_HOST_HAS_TERRAIN_SHADOWS
	if (globals::features::terrainShadows.loaded) {
		defines.push_back({ "TERRAIN_SHADOWS", "1" });
	}
#endif
#if STREAMLOD_HOST_HAS_CLOUD_SHADOWS
	if (globals::features::cloudShadows.loaded) {
		defines.push_back({ "CLOUD_SHADOWS", "1" });
	}
#endif
#if STREAMLOD_HOST_HAS_DYNAMIC_CUBEMAPS
	if (globals::features::dynamicCubemaps.loaded) {
		defines.push_back({ "DYNAMIC_CUBEMAPS", "1" });
#	if STREAMLOD_HOST_HAS_IBL
		if (globals::features::ibl.loaded) {
			defines.push_back({ "IBL", "1" });
		}
#	endif
	}
#endif
#if STREAMLOD_HOST_HAS_EXP_HEIGHT_FOG
	if (globals::features::exponentialHeightFog.loaded) {
		defines.push_back({ "EXP_HEIGHT_FOG", "1" });
	}
#endif
#if STREAMLOD_HOST_HAS_LOD_BLENDING
	if (globals::features::lodBlending.loaded) {
		defines.push_back({ "LOD_BLENDING", "1" });
	}
#endif
#if STREAMLOD_HOST_HAS_WETNESS_EFFECTS
	if (globals::features::wetnessEffects.loaded) {
		defines.push_back({ "WETNESS_EFFECTS", "1" });
	}
#endif
#if STREAMLOD_HOST_HAS_SNOW_COVER
	if (globals::features::snowCover.loaded) {
		defines.push_back({ "SNOW_COVER", "1" });
	}
#endif
}

// Returns the dedicated "LOD" feature category on hosts that define FeatureCategories::kLOD
// (e.g. Bottled-Shaders), falling back cleanly to kLandscapeAndTextures on older forks.
[[nodiscard]] inline std::string_view GetStreamLodFeatureCategory() noexcept
{
	if constexpr (requires { FeatureCategories::kLOD; }) {
		return FeatureCategories::kLOD;
	} else {
		return FeatureCategories::kLandscapeAndTextures;
	}
}

// Reads Skyrim's live attached exterior cell grid (normally 5x5) into a 64-bit GPU mask.
// Mirrors UnifiedWater's proven lookup path including the Skyrim AE 1.7.99 read-lock.
[[nodiscard]] inline ActiveCellGrid ReadActiveCellGrid()
{
	ActiveCellGrid grid{};
	const auto* tes = globals::game::tes ? globals::game::tes : RE::TES::GetSingleton();
	if (!tes || !tes->gridCells) {
		return grid;
	}

	const auto* gridCells = tes->gridCells;
	const std::uint32_t length = std::min<std::uint32_t>(gridCells->length, ActiveCellGrid::kMaxGridLength);
	if (length == 0u) {
		return grid;
	}

	grid.Reset(tes->currentGridX, tes->currentGridY, length);

	const auto readCell = [&](std::uint32_t lx, std::uint32_t ly) -> RE::TESObjectCELL* {
#if defined(SKSE_SUPPORT_XBYAK) || true
		if (REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99)) {
			static REL::Relocation<RE::BSReadWriteLock*> terrainCellMapLock{ REL::ID(564236) };
			const RE::BSReadLockGuard lock(*terrainCellMapLock);
			return gridCells->GetCell(lx, ly);
		}
#endif
		return gridCells->GetCell(lx, ly);
	};

	for (std::uint32_t y = 0u; y < length; ++y) {
		for (std::uint32_t x = 0u; x < length; ++x) {
			if (const RE::TESObjectCELL* cell = readCell(x, y)) {
				// Exact equality check (`cellState == CellState::kAttached == 7`):
				// note that REX::EnumSet::any(kAttached) performs a bitwise `& 7 != 0`, which
				// falsely matched states 1..6 (kLoading/kLoaded/kAttaching) and dropped Dynamic LOD
				// before Skyrim had finished attaching live cell 3D!
				if (cell->IsAttached()) {
					grid.SetLocalCellAttached(x, y, true);
				}
			}
		}
	}

	return grid;
}

// Live 3D attach & BSFadeNode::currentFade readiness snapshot for a newly-attached border cell.
struct CellLiveFadeReadiness
{
	bool attached = false;
	std::uint32_t sampled = 0u;
	std::uint32_t with3D = 0u;
	std::uint32_t fadingIn = 0u;
	std::uint32_t solid3D = 0u;
};

// Samples up to 48 visible TREE/STAT/MSTT references in an attached exterior cell to determine
// whether Skyrim's native BSFadeNode models have finished loading 3D and fading in (~currentFade >= 0.88).
// Called only for newly-attached border cells currently in the brief handoff window (0 calls when steady).
[[nodiscard]] inline CellLiveFadeReadiness QueryCellLiveFadeReadiness(
	std::int32_t cx,
	std::int32_t cy)
{
	CellLiveFadeReadiness out{};
	const auto* tes = globals::game::tes ? globals::game::tes : RE::TES::GetSingleton();
	if (!tes || !tes->gridCells) {
		return out;
	}

	const auto* gridCells = tes->gridCells;
	const std::int32_t lx = cx - tes->currentGridX;
	const std::int32_t ly = cy - tes->currentGridY;
	if (lx < 0 || ly < 0 ||
		static_cast<std::uint32_t>(lx) >= gridCells->length ||
		static_cast<std::uint32_t>(ly) >= gridCells->length) {
		return out;
	}

	const RE::TESObjectCELL* cell = nullptr;
	if (REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99)) {
		static REL::Relocation<RE::BSReadWriteLock*> terrainCellMapLock{ REL::ID(564236) };
		const RE::BSReadLockGuard lock(*terrainCellMapLock);
		cell = gridCells->GetCell(static_cast<std::uint32_t>(lx), static_cast<std::uint32_t>(ly));
	} else {
		cell = gridCells->GetCell(static_cast<std::uint32_t>(lx), static_cast<std::uint32_t>(ly));
	}
	if (!cell || !cell->IsAttached()) {
		return out;
	}
	out.attached = true;

	constexpr std::uint32_t kMaxSamples = 48u;
	cell->ForEachReference([&](RE::TESObjectREFR* ref) -> RE::BSContainer::ForEachResult {
		if (!ref || ref->IsDeleted() || ref->IsDisabled()) {
			return RE::BSContainer::ForEachResult::kContinue;
		}
		const RE::TESBoundObject* base = ref->GetBaseObject();
		if (!base) {
			return RE::BSContainer::ForEachResult::kContinue;
		}
		const auto ft = base->GetFormType();
		if (ft != RE::FormType::Tree && ft != RE::FormType::Static && ft != RE::FormType::MovableStatic) {
			return RE::BSContainer::ForEachResult::kContinue;
		}
		// Skip tiny props and zero-bound invisible markers so they never stall cell readiness.
		if (ft != RE::FormType::Tree) {
			const auto& b = base->boundData;
			const int dx = std::abs(static_cast<int>(b.boundMax.x) - static_cast<int>(b.boundMin.x));
			const int dy = std::abs(static_cast<int>(b.boundMax.y) - static_cast<int>(b.boundMin.y));
			const int dz = std::abs(static_cast<int>(b.boundMax.z) - static_cast<int>(b.boundMin.z));
			if (std::max({ dx, dy, dz }) < 192) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
		}

		++out.sampled;
		if (RE::NiAVObject* obj3d = ref->Get3D()) {
			++out.with3D;
			if (RE::BSFadeNode* fade = obj3d->AsFadeNode()) {
				const float f = fade->GetRuntimeData().currentFade;
				if (f >= 0.88f) {
					++out.solid3D;
				} else if (f > 0.01f) {
					++out.fadingIn;
				}
			} else {
				++out.solid3D;
			}
		}

		return (out.sampled >= kMaxSamples)
			? RE::BSContainer::ForEachResult::kStop
			: RE::BSContainer::ForEachResult::kContinue;
	});

	return out;
}

// Extracts active weather fog colors and distance ramp parameters from RE::Sky.
[[nodiscard]] inline WeatherFogSnapshot ReadWeatherFogParams()
{
	WeatherFogSnapshot fog{};
	const auto* sky = globals::game::sky ? globals::game::sky : RE::Sky::GetSingleton();
	if (!sky) {
		return fog;
	}

	const auto& nearCol = sky->skyColor[static_cast<std::uint32_t>(RE::TESWeather::ColorTypes::kFogNear)];
	const auto& farCol = sky->skyColor[static_cast<std::uint32_t>(RE::TESWeather::ColorTypes::kFogFar)];

	fog.nearColor[0] = nearCol.red;
	fog.nearColor[1] = nearCol.green;
	fog.nearColor[2] = nearCol.blue;
	fog.farColor[0] = farCol.red;
	fog.farColor[1] = farCol.green;
	fog.farColor[2] = farCol.blue;

	const float fogNear = std::max(0.0f, sky->fogNear);
	const float fogFar = std::max(fogNear + 1.0f, sky->fogFar);
	const float invRange = 1.0f / (fogFar - fogNear);

	fog.fogParam[0] = fogNear * invRange;
	fog.fogParam[1] = invRange;
	fog.fogParam[2] = std::max(0.01f, sky->fogPower);
	fog.fogParam[3] = 1.0f;
	fog.valid = true;
	return fog;
}

// Builds (or reuses) the host Hi-Z depth pyramid and returns a fork-uniform snapshot.
[[nodiscard]] inline HiZSnapshot AcquireHiZPyramid(
	HiZPyramid& localHiZ,
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	bool enabled)
{
	HiZSnapshot snap{};
	if (!enabled || !device || !ctx) {
		return snap;
	}

#if STREAMLOD_HOST_SHARED_HIZ
	// Upstream skyrim-community-shaders owns a shared HiZPyramid singleton.
	HiZPyramid* pyramid = globals::hiZPyramid ? globals::hiZPyramid : &localHiZ;
	if (!pyramid->Build(device, ctx, true) || !pyramid->IsValid()) {
		return snap;
	}
	snap.srv = pyramid->GetSRV();
	snap.width = static_cast<float>(pyramid->GetWidth());
	snap.height = static_cast<float>(pyramid->GetHeight());
	snap.mipCount = static_cast<float>(pyramid->GetMipCount());
	// Shared HiZPyramid::GetUVScale() returns fractional texel extent (srcSize / 4);
	// normalize by (width, height) so shader `uv * hiZSize * HiZUVScale` equals `uv * uvScale`.
	const auto uvScale = pyramid->GetUVScale();
	snap.uvScaleX = snap.width > 0.0f ? (uvScale.x / snap.width) : 1.0f;
	snap.uvScaleY = snap.height > 0.0f ? (uvScale.y / snap.height) : 1.0f;
	// Estimate texel-to-pixel ratio for projected radius -> mip level selection.
	const float screenW = static_cast<float>(std::max<std::uint32_t>(1u, globals::game::graphicsState->screenWidth));
	snap.texelPixels = snap.width > 0.0f ? (screenW / snap.width) : 4.0f;
	snap.valid = snap.srv != nullptr;
#else
	// Bottled-Shaders keeps HiZPyramid per-consumer; build fresh against live kMAIN depth.
	if (!localHiZ.Build(device, ctx) || !localHiZ.IsValid()) {
		return snap;
	}
	snap.srv = localHiZ.GetSRV();
	snap.width = static_cast<float>(localHiZ.GetWidth());
	snap.height = static_cast<float>(localHiZ.GetHeight());
	snap.texelPixels = localHiZ.GetTexelPixels();
	snap.mipCount = static_cast<float>(localHiZ.GetMipCount());
	snap.uvScaleX = 1.0f;
	snap.uvScaleY = 1.0f;
	snap.valid = snap.srv != nullptr;
#endif

	return snap;
}

// Returns the legacy in-Data StreamLOD directory (used only as a fallback for autotest.json lookup).
[[nodiscard]] inline std::filesystem::path GetLegacyStreamLODDataDir()
{
	return Util::PathHelpers::GetCommunityShaderPath() / "StreamLOD";
}

// Returns the persistent writable cache directory for StreamLOD (`world_index.bin` and `DDC/`).
// Stored outside Skyrim's Data/ tree in `%LOCALAPPDATA%\StreamLOD` so MO2 USVFS and Linux/Fluorine
// FUSE VFS_staging never index or fsync-copy gigabytes of baked DDC files into `overwrite/`.
[[nodiscard]] inline std::filesystem::path GetStreamLODCacheDir()
{
	static const std::filesystem::path cachedPath = []() -> std::filesystem::path {
		std::filesystem::path baseDir;
		PWSTR knownPath = nullptr;
		if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &knownPath)) && knownPath) {
			baseDir = std::filesystem::path(knownPath);
			CoTaskMemFree(knownPath);
		} else {
			wchar_t envBuf[32768]{};
			const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", envBuf, static_cast<DWORD>(std::size(envBuf)));
			if (len > 0u && len < std::size(envBuf)) {
				baseDir = std::filesystem::path(envBuf, envBuf + len);
			}
		}

		if (!baseDir.empty()) {
			const std::filesystem::path candidate = baseDir / L"StreamLOD";
			std::error_code ec;
			std::filesystem::create_directories(candidate, ec);
			if (!ec && std::filesystem::is_directory(candidate, ec)) {
				logger::info("[StreamLOD] Using out-of-VFS persistent cache directory: {}", PathToUtf8(candidate));
				return candidate;
			}
		}

		const std::filesystem::path fallback = GetLegacyStreamLODDataDir();
		logger::warn("[StreamLOD] Could not resolve %LOCALAPPDATA%; falling back to {}", PathToUtf8(fallback));
		return fallback;
	}();
	return cachedPath;
}

// Returns the currently active exterior worldspace FormID, or kInvalidFormId in interiors/menus.
[[nodiscard]] inline WorldspaceId GetActiveWorldspaceId() noexcept
{
	const auto* tes = globals::game::tes ? globals::game::tes : RE::TES::GetSingleton();
	if (!tes) {
		return kInvalidFormId;
	}
	if (const auto* ws = tes->GetRuntimeData2().worldSpace) {
		return ws->GetFormID();
	}
	return kInvalidFormId;
}

// Reads the exact active plugin load order (normal + ESL light slots) straight from Skyrim's
// live RE::TESDataHandler so FormID resolution matches the running game 100%.
[[nodiscard]] inline std::vector<PluginSlot> ReadLiveLoadOrder(const std::filesystem::path& dataDir = "Data")
{
	std::vector<PluginSlot> slots;
	auto* dh = RE::TESDataHandler::GetSingleton();
	if (!dh) {
		return slots;
	}

	for (const RE::TESFile* file : dh->files) {
		if (!file || !file->fileName[0]) {
			continue;
		}
		if (file->compileIndex == 0xFFu) {
			continue; // Inactive / unloaded plugin
		}
		PluginSlot slot{};
		slot.fullPath = dataDir / PathFromBytes(file->fileName);
		slot.name = PathToUtf8(slot.fullPath.filename());
		std::transform(slot.name.begin(), slot.name.end(), slot.name.begin(),
			[](unsigned char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c); });
		slot.isLight = file->IsLight() || (file->compileIndex == 0xFEu);
		slot.slotIndex = slot.isLight ? file->smallFileCompileIndex : file->compileIndex;
		slots.push_back(std::move(slot));
	}
	return slots;
}

// Extracts 6 world-space frustum planes from Skyrim's active NiCamera.
[[nodiscard]] inline FrustumPlanes ComputeWorldCameraFrustum(
	const RE::NiCamera& cam,
	float edgePadding = 128.0f) noexcept
{
	const auto& m = cam.world.rotate;
	const auto& t = cam.world.translate;
	const auto& vf = cam.GetRuntimeData2().viewFrustum;

	// Skyrim NiCamera columns: col0 = forward, col1 = up, col2 = right (negated/left matches GrassOptimizations).
	const Vec3 forward{ m.entry[0][0], m.entry[1][0], m.entry[2][0] };
	const Vec3 up{ m.entry[0][1], m.entry[1][1], m.entry[2][1] };
	const Vec3 right{ -m.entry[0][2], -m.entry[1][2], -m.entry[2][2] };
	const Vec3 eye{ t.x, t.y, t.z };

	return BuildCameraFrustumPlanes(
		eye,
		forward,
		right,
		up,
		vf.fLeft,
		vf.fRight,
		vf.fBottom,
		vf.fTop,
		vf.fNear,
		vf.fFar,
		edgePadding);
}

// Binds the host deferred G-Buffer render targets + main depth stencil view.
inline void BindDeferredGBufferTargets(ID3D11DeviceContext* ctx)
{
	auto* renderer = globals::game::renderer;
	if (!renderer || !ctx) {
		return;
	}

	auto& rts = renderer->GetRuntimeData().renderTargets;
	auto& dsvs = renderer->GetDepthStencilData().depthStencils;

	ID3D11RenderTargetView* targets[8]{
		rts[RE::RENDER_TARGET::kMAIN].RTV,
		rts[RE::RENDER_TARGET::kMOTION_VECTOR].RTV,
		rts[NORMALROUGHNESS].RTV,
		rts[ALBEDO].RTV,
		rts[SPECULAR].RTV,
		rts[REFLECTANCE].RTV,
		rts[MASKS].RTV,
		rts[MASKS2].RTV
	};
	ID3D11DepthStencilView* mainDSV = dsvs[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].views[0];
	ctx->OMSetRenderTargets(8, targets, mainDSV);
}

// Binds only the main hardware depth-stencil view (`kMAIN`) with zero color render targets
// for StreamLOD's depth prepass inside `Main_RenderDepth`.
inline bool BindMainDepthOnlyTarget(ID3D11DeviceContext* ctx)
{
	auto* renderer = globals::game::renderer;
	if (!renderer || !ctx) {
		return false;
	}
	auto& dsvs = renderer->GetDepthStencilData().depthStencils;
	ID3D11DepthStencilView* mainDSV = dsvs[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].views[0];
	if (!mainDSV) {
		return false;
	}
	ctx->OMSetRenderTargets(0, nullptr, mainDSV);
	return true;
}

// Binds Skyrim's main HDR color target (matching `Deferred::forwardRenderTargets[0]` / `kMAIN`)
// paired with read-only `kMAIN` depth for post-deferred transparent/additive overlays
// (`StreamLOD::DistantVfx` & `StreamLOD::DistantLights`).
inline bool BindMainColorAndReadOnlyDepthTarget(ID3D11DeviceContext* ctx)
{
	auto* renderer = globals::game::renderer;
	if (!renderer || !ctx) {
		return false;
	}
	auto& rts = renderer->GetRuntimeData().renderTargets;
	RE::RENDER_TARGET colorTarget = RE::RENDER_TARGETS::kMAIN;
	if constexpr (requires { globals::deferred->forwardRenderTargets; }) {
		if (globals::deferred) {
			const auto fwd0 = globals::deferred->forwardRenderTargets[0];
			if (fwd0 != RE::RENDER_TARGET::kNONE && static_cast<std::size_t>(fwd0) < static_cast<std::size_t>(RE::RENDER_TARGETS::kTOTAL)) {
				colorTarget = fwd0;
			}
		}
	}
	ID3D11RenderTargetView* mainRTV = rts[colorTarget].RTV ? rts[colorTarget].RTV : rts[RE::RENDER_TARGETS::kMAIN].RTV;
	auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	ID3D11DepthStencilView* mainDSV = mainDepth.readOnlyViews[0] ? mainDepth.readOnlyViews[0] : mainDepth.views[0];
	if (!mainRTV || !mainDSV) {
		return false;
	}
	ctx->OMSetRenderTargets(1, &mainRTV, mainDSV);
	return true;
}

// Smooth night/twilight visibility factor [0..1] from Skyrim's live in-game clock:
//   20:00..05:30 -> 1.0 (full night), 05:30..07:30 -> dawn fade, 18:00..20:00 -> dusk fade, 07:30..18:00 -> 0.0.
[[nodiscard]] inline float ComputeSkyrimNightFactor() noexcept
{
	if (const auto* cal = RE::Calendar::GetSingleton()) {
		const float h = cal->GetHour();
		if (std::isfinite(h) && h >= 0.0f && h <= 24.5f) {
			if (h >= 20.0f || h <= 5.5f) {
				return 1.0f;
			}
			if (h < 7.5f) {
				return std::clamp((7.5f - h) * 0.5f, 0.0f, 1.0f);
			}
			if (h > 18.0f) {
				return std::clamp((h - 18.0f) * 0.5f, 0.0f, 1.0f);
			}
			return 0.0f;
		}
	}
	return 0.5f;
}

// Resolves a list of BOS EditorIDs once on the main thread against Skyrim's live form table.
// Returns a map of lowercase EditorID -> runtime FormID.
[[nodiscard]] inline std::unordered_map<std::string, FormId> ResolveBosEditorIds(
	std::span<const std::string> editorIds)
{
	std::unordered_map<std::string, FormId> resolved;
	resolved.reserve(editorIds.size());
	for (const std::string& edid : editorIds) {
		if (edid.empty()) {
			continue;
		}
		if (const auto* form = RE::TESForm::LookupByEditorID(edid)) {
			const FormId id = form->GetFormID();
			if (id != kInvalidFormId) {
				resolved.emplace(BosSwapCatalog::ToLowerAscii(edid), id);
			}
		}
	}
	return resolved;
}

// Tracks Skyrim's native `tll` (`ToggleLODLand`) console command & engine LOD visibility flags
// so typing `tll` cleanly hides and restores StreamLOD alongside vanilla LOD.
struct EngineLodVisibility
{
	bool terrainHidden = false;
	bool objectsHidden = false;
	bool treesHidden = false;

	[[nodiscard]] bool AllHidden() const noexcept
	{
		return terrainHidden && objectsHidden && treesHidden;
	}
};

namespace detail
{
inline std::atomic<bool> g_tllConsoleHidden{ false };
inline RE::SCRIPT_FUNCTION::Execute_t* g_origToggleLodLandExecute = nullptr;

inline bool ToggleLodLandExecuteHook(
	const RE::SCRIPT_PARAMETER* a_paramInfo,
	RE::SCRIPT_FUNCTION::ScriptData* a_scriptData,
	RE::TESObjectREFR* a_thisObj,
	RE::TESObjectREFR* a_containingObj,
	RE::Script* a_scriptObj,
	RE::ScriptLocals* a_locals,
	double& a_result,
	std::uint32_t& a_opcodeOffsetPtr)
{
	auto* tes = RE::TES::GetSingleton();
	auto* ws = tes ? tes->GetRuntimeData2().worldSpace : nullptr;
	auto* tm = ws ? ws->GetTerrainManager() : nullptr;

	const bool beforeRootCulled = (tes && tes->lodLandRoot) ? tes->lodLandRoot->GetAppCulled() : false;
	const bool beforeTreesHidden = tm ? tm->lodTreesHidden : false;
	const std::uint16_t numParams = a_scriptData ? a_scriptData->numParams : 0u;

	const bool ok = g_origToggleLodLandExecute
		? g_origToggleLodLandExecute(
			a_paramInfo, a_scriptData, a_thisObj, a_containingObj, a_scriptObj, a_locals, a_result, a_opcodeOffsetPtr)
		: false;

	tes = RE::TES::GetSingleton();
	ws = tes ? tes->GetRuntimeData2().worldSpace : nullptr;
	tm = ws ? ws->GetTerrainManager() : nullptr;

	const bool afterRootCulled = (tes && tes->lodLandRoot) ? tes->lodLandRoot->GetAppCulled() : false;
	const bool afterTreesHidden = tm ? tm->lodTreesHidden : false;

	if (afterRootCulled != beforeRootCulled) {
		g_tllConsoleHidden.store(afterRootCulled, std::memory_order_relaxed);
	} else if (afterTreesHidden != beforeTreesHidden) {
		g_tllConsoleHidden.store(afterTreesHidden, std::memory_order_relaxed);
	} else if (numParams == 0u) {
		// Engine flipped an internal LOD visibility flag rather than lodLandRoot/lodTreesHidden.
		g_tllConsoleHidden.store(!g_tllConsoleHidden.load(std::memory_order_relaxed), std::memory_order_relaxed);
	} else {
		// Explicit parameterized `tll <land> <objects> <trees> ...`: mirror observed state when available,
		// otherwise toggle cleanly so parameterized console calls also respond.
		g_tllConsoleHidden.store(!g_tllConsoleHidden.load(std::memory_order_relaxed), std::memory_order_relaxed);
	}

	logger::info(
		"[StreamLOD] Console ToggleLODLand (tll): numParams={}, lodLandRootCulled={}->{}, lodTreesHidden={}->{}, streamLodHidden={}",
		numParams,
		beforeRootCulled,
		afterRootCulled,
		beforeTreesHidden,
		afterTreesHidden,
		g_tllConsoleHidden.load(std::memory_order_relaxed));
	return ok;
}
} // namespace detail

inline bool InstallToggleLodCommandHook()
{
	if (detail::g_origToggleLodLandExecute != nullptr) {
		return true;
	}
	if (auto* fn = RE::SCRIPT_FUNCTION::LocateConsoleCommand("ToggleLODLand"); fn && fn->executeFunction) {
		detail::g_origToggleLodLandExecute = fn->executeFunction;
		fn->executeFunction = &detail::ToggleLodLandExecuteHook;
		return true;
	}
	return false;
}

[[nodiscard]] inline EngineLodVisibility QueryEngineLodVisibility() noexcept
{
	EngineLodVisibility vis{};
	const bool consoleHidden = detail::g_tllConsoleHidden.load(std::memory_order_relaxed);
	bool rootCulled = false;
	bool treesHidden = false;
	if (const auto* tes = RE::TES::GetSingleton()) {
		if (tes->lodLandRoot && tes->lodLandRoot->GetAppCulled()) {
			rootCulled = true;
		}
		if (const auto* ws = tes->GetRuntimeData2().worldSpace) {
			if (const auto* tm = ws->GetTerrainManager()) {
				treesHidden = tm->lodTreesHidden;
			}
		}
	}
	vis.terrainHidden = consoleHidden || rootCulled;
	vis.objectsHidden = consoleHidden || rootCulled;
	vis.treesHidden = consoleHidden || rootCulled || treesHidden;
	return vis;
}

// RAII guard saving/restoring key D3D11 pipeline state so custom indirect passes
// never corrupt Skyrim's RendererShadowState or downstream CS features.
class ScopedD3D11StateGuard
{
public:
	static constexpr UINT kSavedCBSlots = 14u;
	static constexpr UINT kSavedSamplerSlots = 4u;
	static constexpr UINT kSavedSrvSlots = 16u;

	explicit ScopedD3D11StateGuard(ID3D11DeviceContext* ctx) :
		ctx_(ctx)
	{
		if (!ctx_) {
			return;
		}
		ctx_->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs_, &dsv_);
		ctx_->OMGetBlendState(&blendState_, blendFactor_, &sampleMask_);
		ctx_->OMGetDepthStencilState(&depthStencilState_, &stencilRef_);
		ctx_->RSGetState(&rasterState_);
		ctx_->RSGetViewports(&numViewports_, viewports_);
		ctx_->IAGetInputLayout(&inputLayout_);
		ctx_->IAGetPrimitiveTopology(&topology_);
		ctx_->IAGetIndexBuffer(&indexBuffer_, &indexFormat_, &indexOffset_);
		ctx_->VSGetShader(&vs_, nullptr, nullptr);
		ctx_->PSGetShader(&ps_, nullptr, nullptr);
		ctx_->GSGetShader(&gs_, nullptr, nullptr);
		ctx_->HSGetShader(&hs_, nullptr, nullptr);
		ctx_->DSGetShader(&ds_, nullptr, nullptr);
		ctx_->CSGetShader(&cs_, nullptr, nullptr);
		ctx_->VSGetConstantBuffers(0u, kSavedCBSlots, vsCBs_);
		ctx_->PSGetConstantBuffers(0u, kSavedCBSlots, psCBs_);
		ctx_->CSGetConstantBuffers(0u, kSavedCBSlots, csCBs_);
		ctx_->VSGetSamplers(0u, kSavedSamplerSlots, vsSamplers_);
		ctx_->PSGetSamplers(0u, kSavedSamplerSlots, psSamplers_);
		ctx_->CSGetSamplers(0u, kSavedSamplerSlots, csSamplers_);
		ctx_->VSGetShaderResources(0u, kSavedSrvSlots, vsSRVs_);
		ctx_->PSGetShaderResources(0u, kSavedSrvSlots, psSRVs_);
	}

	~ScopedD3D11StateGuard()
	{
		if (!ctx_) {
			return;
		}
		// Restore render targets/DSV FIRST so ReverseZ's OMSetRenderTargets hook updates
		// `g_reverseTargetBound` before OMSetDepthStencilState/RSSetState/RSSetViewports remap.
		// (ReverseZ hooks OMGetDepthStencilState/RSGetState/RSGetViewports to return unreversed
		// canonical states, so rebinding them here never double-flips.)
		ctx_->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs_, dsv_);
		ctx_->OMSetBlendState(blendState_, blendFactor_, sampleMask_);
		ctx_->OMSetDepthStencilState(depthStencilState_, stencilRef_);
		ctx_->RSSetState(rasterState_);
		if (numViewports_ > 0u) {
			ctx_->RSSetViewports(numViewports_, viewports_);
		}
		ctx_->IASetInputLayout(inputLayout_);
		ctx_->IASetPrimitiveTopology(topology_);
		ctx_->IASetIndexBuffer(indexBuffer_, indexFormat_, indexOffset_);
		ctx_->VSSetShader(vs_, nullptr, 0);
		ctx_->PSSetShader(ps_, nullptr, 0);
		ctx_->GSSetShader(gs_, nullptr, 0);
		ctx_->HSSetShader(hs_, nullptr, 0);
		ctx_->DSSetShader(ds_, nullptr, 0);
		ctx_->CSSetShader(cs_, nullptr, 0);
		ctx_->VSSetConstantBuffers(0u, kSavedCBSlots, vsCBs_);
		ctx_->PSSetConstantBuffers(0u, kSavedCBSlots, psCBs_);
		ctx_->CSSetConstantBuffers(0u, kSavedCBSlots, csCBs_);
		ctx_->VSSetSamplers(0u, kSavedSamplerSlots, vsSamplers_);
		ctx_->PSSetSamplers(0u, kSavedSamplerSlots, psSamplers_);
		ctx_->CSSetSamplers(0u, kSavedSamplerSlots, csSamplers_);
		ctx_->VSSetShaderResources(0u, kSavedSrvSlots, vsSRVs_);
		ctx_->PSSetShaderResources(0u, kSavedSrvSlots, psSRVs_);

		auto releaseArray = [](auto& arr) {
			for (auto*& p : arr) {
				if (p) {
					p->Release();
					p = nullptr;
				}
			}
		};
		releaseArray(rtvs_);
		if (dsv_) dsv_->Release();
		if (blendState_) blendState_->Release();
		if (depthStencilState_) depthStencilState_->Release();
		if (rasterState_) rasterState_->Release();
		if (inputLayout_) inputLayout_->Release();
		if (indexBuffer_) indexBuffer_->Release();
		if (vs_) vs_->Release();
		if (ps_) ps_->Release();
		if (gs_) gs_->Release();
		if (hs_) hs_->Release();
		if (ds_) ds_->Release();
		if (cs_) cs_->Release();
		releaseArray(vsCBs_);
		releaseArray(psCBs_);
		releaseArray(csCBs_);
		releaseArray(vsSamplers_);
		releaseArray(psSamplers_);
		releaseArray(csSamplers_);
		releaseArray(vsSRVs_);
		releaseArray(psSRVs_);
	}

	ScopedD3D11StateGuard(const ScopedD3D11StateGuard&) = delete;
	ScopedD3D11StateGuard& operator=(const ScopedD3D11StateGuard&) = delete;

private:
	ID3D11DeviceContext* ctx_ = nullptr;
	ID3D11RenderTargetView* rtvs_[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
	ID3D11DepthStencilView* dsv_ = nullptr;
	ID3D11BlendState* blendState_ = nullptr;
	float blendFactor_[4]{};
	UINT sampleMask_ = 0xFFFFFFFFu;
	ID3D11DepthStencilState* depthStencilState_ = nullptr;
	UINT stencilRef_ = 0u;
	ID3D11RasterizerState* rasterState_ = nullptr;
	UINT numViewports_ = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	D3D11_VIEWPORT viewports_[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
	ID3D11InputLayout* inputLayout_ = nullptr;
	D3D11_PRIMITIVE_TOPOLOGY topology_ = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
	ID3D11Buffer* indexBuffer_ = nullptr;
	DXGI_FORMAT indexFormat_ = DXGI_FORMAT_UNKNOWN;
	UINT indexOffset_ = 0u;
	ID3D11VertexShader* vs_ = nullptr;
	ID3D11PixelShader* ps_ = nullptr;
	ID3D11GeometryShader* gs_ = nullptr;
	ID3D11HullShader* hs_ = nullptr;
	ID3D11DomainShader* ds_ = nullptr;
	ID3D11ComputeShader* cs_ = nullptr;
	ID3D11Buffer* vsCBs_[kSavedCBSlots]{};
	ID3D11Buffer* psCBs_[kSavedCBSlots]{};
	ID3D11Buffer* csCBs_[kSavedCBSlots]{};
	ID3D11SamplerState* vsSamplers_[kSavedSamplerSlots]{};
	ID3D11SamplerState* psSamplers_[kSavedSamplerSlots]{};
	ID3D11SamplerState* csSamplers_[kSavedSamplerSlots]{};
	ID3D11ShaderResourceView* vsSRVs_[kSavedSrvSlots]{};
	ID3D11ShaderResourceView* psSRVs_[kSavedSrvSlots]{};
};

// Returns the EditorID of the worldspace that owns land data for the active exterior
// (walking parentWorld when kUseLandData is set, matching TerrainShadows::GetLandWorldspace()).
[[nodiscard]] inline std::string GetLandWorldspaceEditorId()
{
	const auto* tes = globals::game::tes ? globals::game::tes : RE::TES::GetSingleton();
	if (!tes) {
		return {};
	}
	const RE::TESWorldSpace* ws = tes->GetRuntimeData2().worldSpace;
	int depth = 0;
	while (ws && ws->parentWorld &&
	       ws->parentUseFlags.any(RE::TESWorldSpace::ParentUseFlag::kUseLandData) &&
	       depth++ < 8) {
		ws = ws->parentWorld;
	}
	if (!ws) {
		return {};
	}
	const char* edid = ws->GetFormEditorID();
	return (edid && edid[0]) ? std::string(edid) : std::string{};
}

// Feeds StreamLOD M2's live 16-bit R16_UNORM (North-at-top) heightmap directly into the host's
// TerrainShadows feature when supported (e.g. Bottled-Shaders), enabling real-time mountain
// terrain shadows on EVERY worldspace without any offline .dds heightmaps.
[[nodiscard]] inline bool FeedTerrainShadowsLiveHeightmap(
	const std::string& worldspaceEditorId,
	ID3D11Texture2D* heightTexR16Unorm,
	float minX,
	float minY,
	float maxX,
	float maxY,
	float minZ,
	float maxZ,
	bool preferOverDisk = false)
{
#if STREAMLOD_HOST_HAS_TERRAIN_SHADOWS
	auto& ts = globals::features::terrainShadows;
	if constexpr (requires { ts.SetLiveHeightmap(worldspaceEditorId, heightTexR16Unorm, minX, minY, maxX, maxY, minZ, maxZ, preferOverDisk); }) {
		return ts.SetLiveHeightmap(worldspaceEditorId, heightTexR16Unorm, minX, minY, maxX, maxY, minZ, maxZ, preferOverDisk);
	}
#endif
	(void)worldspaceEditorId;
	(void)heightTexR16Unorm;
	(void)minX;
	(void)minY;
	(void)maxX;
	(void)maxY;
	(void)minZ;
	(void)maxZ;
	(void)preferOverDisk;
	return false;
}

inline void ClearTerrainShadowsLiveHeightmap()
{
#if STREAMLOD_HOST_HAS_TERRAIN_SHADOWS
	auto& ts = globals::features::terrainShadows;
	if constexpr (requires { ts.ClearLiveHeightmap(); }) {
		ts.ClearLiveHeightmap();
	}
#endif
}

// Returns current Skyrim in-game calendar month [0..11] (Morning Star = 0 .. Evening Star = 11),
// or -1 if RE::Calendar is unavailable.
[[nodiscard]] inline int QuerySkyrimCalendarMonth() noexcept
{
	if (auto* cal = RE::Calendar::GetSingleton()) {
		return static_cast<int>(cal->GetMonth());
	}
	return -1;
}

// Queries the active grass maximum draw distance from GrassOptimizations or Skyrim INI so
// M7 Distant Grass LOD smoothly cross-fades right past the active-cell grass edge.
[[nodiscard]] inline float QueryActiveGrassFadeDistance() noexcept
{
	float startFade = 6000.0f;
	float fadeRange = 2000.0f;
	if (auto* ini = RE::INIPrefSettingCollection::GetSingleton()) {
		if (auto* s = ini->GetSetting("fGrassStartFadeDistance:Grass")) {
			const float v = s->GetFloat();
			if (std::isfinite(v) && v >= 500.0f && v <= 40000.0f) {
				startFade = v;
			}
		}
	}
	if (auto* s = RE::GetINISetting("fGrassFadeRange:Grass")) {
		const float v = s->GetFloat();
		if (std::isfinite(v) && v >= 0.0f && v <= 20000.0f) {
			fadeRange = v;
		}
	}
	float dist = startFade + fadeRange * 0.5f;
#if STREAMLOD_HOST_HAS_GRASS_OPTIMIZATIONS
	if (globals::features::grassOptimizations.loaded) {
		const float ov = globals::features::grassOptimizations.settings.RenderDistanceOverride;
		if (ov > 500.0f) {
			dist = std::min(ov, 100000.0f);
		}
	}
#endif
	return std::clamp(dist, 2048.0f, 100000.0f);
}

// Returns true when Skyrim is rendering the 3D perspective World Map (never the 2D ortho local map).
[[nodiscard]] inline bool IsWorldMapPerspectiveActive(const RE::NiCamera* cam) noexcept
{
	if (!globals::state || !globals::state->isMapMenuOpen || !cam) {
		return false;
	}
	return !cam->GetRuntimeData2().viewFrustum.bOrtho;
}

// Live local GPU memory telemetry queried via IDXGIAdapter3::QueryVideoMemoryInfo.
struct GpuVramInfo
{
	std::string adapterName;
	std::uint64_t dedicatedVramBytes = 0u;
	std::uint64_t budgetBytes = 0u;
	std::uint64_t currentUsageBytes = 0u;
	bool valid = false;
};

// Queries the active D3D11 adapter's physical VRAM and live OS memory budget/usage via IDXGIAdapter3.
// Fork-portable: works directly off ID3D11Device without relying on host Menu internals.
[[nodiscard]] inline GpuVramInfo QueryGpuVramInfo(ID3D11Device* device)
{
	GpuVramInfo out{};
	if (!device) {
		return out;
	}

	winrt::com_ptr<IDXGIDevice> dxgiDevice;
	if (FAILED(device->QueryInterface(__uuidof(IDXGIDevice), dxgiDevice.put_void())) || !dxgiDevice) {
		return out;
	}
	winrt::com_ptr<IDXGIAdapter> adapter;
	if (FAILED(dxgiDevice->GetAdapter(adapter.put())) || !adapter) {
		return out;
	}

	DXGI_ADAPTER_DESC desc{};
	if (SUCCEEDED(adapter->GetDesc(&desc))) {
		out.dedicatedVramBytes = static_cast<std::uint64_t>(desc.DedicatedVideoMemory);
		const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nullptr, 0, nullptr, nullptr);
		if (utf8Len > 1) {
			out.adapterName.resize(static_cast<std::size_t>(utf8Len - 1));
			WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, out.adapterName.data(), utf8Len, nullptr, nullptr);
		}
		out.valid = (out.dedicatedVramBytes > 0u);
	}

	winrt::com_ptr<IDXGIAdapter3> adapter3;
	if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), adapter3.put_void())) && adapter3) {
		DXGI_QUERY_VIDEO_MEMORY_INFO memInfo{};
		if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0u, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memInfo))) {
			out.budgetBytes = static_cast<std::uint64_t>(memInfo.Budget);
			out.currentUsageBytes = static_cast<std::uint64_t>(memInfo.CurrentUsage);
			out.valid = true;
		}
	}

	if (out.budgetBytes == 0u && out.dedicatedVramBytes > 0u) {
		out.budgetBytes = out.dedicatedVramBytes;
	}
	return out;
}

} // namespace streamlod::host
