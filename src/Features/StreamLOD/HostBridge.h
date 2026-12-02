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

#include <d3d11.h>
#include <d3d11_1.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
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

#include "Features/CloudShadows.h"
#include "Features/DynamicCubemaps.h"
#include "Features/Effects11.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/IBL.h"
#include "Features/LinearLighting.h"
#include "Features/TerrainShadows.h"
#include "TruePBR.h"

#include "streamlod/PluginScanner.h"
#include "streamlod/Types.h"

#if __has_include("Features/ReverseZ.h")
#	define STREAMLOD_HOST_HAS_REVERSE_Z_FEATURE 1
#	include "Features/ReverseZ.h"
#else
#	define STREAMLOD_HOST_HAS_REVERSE_Z_FEATURE 0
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

// Appends host-active rendering feature defines (Linear Lighting, Effects11, TruePBR,
// Terrain Shadows, Cloud Shadows, IBL, Exponential Height Fog, Reverse-Z, ColorManagement)
// so StreamLOD shaders match the host's exact lighting and atmospheric pipeline.
inline void AppendHostShaderDefines(
	std::vector<std::pair<const char*, const char*>>& defines,
	bool deferredPass,
	bool reverseZ)
{
	const bool usesColorManagement = HostUsesColorManagementHeader();
	if (deferredPass) {
		defines.push_back({ "DEFERRED", "1" });
	}
	if (reverseZ) {
		defines.push_back({ "STREAMLOD_REVERSE_Z", "1" });
	}
	if (usesColorManagement) {
		defines.push_back({ "STREAMLOD_HOST_CS_COLOR_MANAGEMENT", "1" });
		// Upstream CS treats ENABLE_LL as a compile-time define; Bottled-Shaders defines
		// `#define ENABLE_LL SharedData::linearLightingSettings.enableLinearLighting`
		// inside Common/Color.hlsli, so defining it via /D there would clash.
		if (IsHostLinearLightingActive(globals::features::linearLighting)) {
			defines.push_back({ "ENABLE_LL", "" });
		}
	}
	if (globals::features::effects11.loaded) {
		defines.push_back({ "EFFECTS11", "1" });
	}
	if (globals::features::truePBR.loaded) {
		defines.push_back({ "TRUE_PBR", "1" });
	}
	if (globals::features::terrainShadows.loaded) {
		defines.push_back({ "TERRAIN_SHADOWS", "1" });
	}
	if (globals::features::cloudShadows.loaded) {
		defines.push_back({ "CLOUD_SHADOWS", "1" });
	}
	if (globals::features::dynamicCubemaps.loaded) {
		defines.push_back({ "DYNAMIC_CUBEMAPS", "1" });
		if (globals::features::ibl.loaded) {
			defines.push_back({ "IBL", "1" });
		}
	}
	if (globals::features::exponentialHeightFog.loaded) {
		defines.push_back({ "EXP_HEIGHT_FOG", "1" });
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
				const bool attached = cell->cellState.any(
					RE::TESObjectCELL::CellState::kAttached,
					static_cast<RE::TESObjectCELL::CellState>(6));
				if (attached) {
					grid.SetLocalCellAttached(x, y, true);
				}
			}
		}
	}

	return grid;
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

// Returns the persistent writable cache directory for StreamLOD (`world_index.bin` and `DDC/`).
// Lives inside CommunityShaders' plugin folder (never directly under Data/) to avoid MO2 USVFS locks.
[[nodiscard]] inline std::filesystem::path GetStreamLODCacheDir()
{
	return Util::PathHelpers::GetCommunityShaderPath() / "StreamLOD";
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
		slot.name = file->fileName;
		std::transform(slot.name.begin(), slot.name.end(), slot.name.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		slot.fullPath = dataDir / file->fileName;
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

// RAII guard saving/restoring key D3D11 pipeline state so custom indirect passes
// never corrupt Skyrim's RendererShadowState or downstream CS features.
class ScopedD3D11StateGuard
{
public:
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
		ctx_->CSGetShader(&cs_, nullptr, nullptr);
	}

	~ScopedD3D11StateGuard()
	{
		if (!ctx_) {
			return;
		}
		ctx_->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs_, dsv_);
		ctx_->OMSetBlendState(blendState_, blendFactor_, sampleMask_);
		ctx_->OMSetDepthStencilState(depthStencilState_, stencilRef_);
		ctx_->RSSetState(rasterState_);
		ctx_->RSSetViewports(numViewports_, viewports_);
		ctx_->IASetInputLayout(inputLayout_);
		ctx_->IASetPrimitiveTopology(topology_);
		ctx_->IASetIndexBuffer(indexBuffer_, indexFormat_, indexOffset_);
		ctx_->VSSetShader(vs_, nullptr, 0);
		ctx_->PSSetShader(ps_, nullptr, 0);
		ctx_->CSSetShader(cs_, nullptr, 0);

		for (auto*& rtv : rtvs_) {
			if (rtv) {
				rtv->Release();
				rtv = nullptr;
			}
		}
		if (dsv_) dsv_->Release();
		if (blendState_) blendState_->Release();
		if (depthStencilState_) depthStencilState_->Release();
		if (rasterState_) rasterState_->Release();
		if (inputLayout_) inputLayout_->Release();
		if (indexBuffer_) indexBuffer_->Release();
		if (vs_) vs_->Release();
		if (ps_) ps_->Release();
		if (cs_) cs_->Release();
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
	ID3D11ComputeShader* cs_ = nullptr;
};

} // namespace streamlod::host
