#pragma once

#include <d3d11.h>
#include <winrt/base.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "HostBridge.h"
#include "streamlod/Types.h"
#include "streamlod/WorldIndex.h"

namespace streamlod::adapter
{
// Byte-for-byte match with `GpuDistantLightData` in `DistantLights.hlsl` (48 bytes, 16-byte aligned).
struct alignas(16) GpuDistantLightData
{
	float posAndRadius[4]{ 0.0f, 0.0f, 0.0f, 256.0f };
	float colorAndIntensity[4]{ 1.0f, 0.8f, 0.5f, 1.0f };
	std::uint32_t meta[4]{ 0u, 0u, 0u, 0u }; // x=instFlags, y=lightFlags, z=asuint(cellX), w=asuint(cellY)
};
static_assert(sizeof(GpuDistantLightData) == 48);
STATIC_ASSERT_ALIGNAS_16(GpuDistantLightData);

// Byte-for-byte match with `cbuffer DistantLightParams : register(b1)` in `DistantLights.hlsl`.
struct alignas(16) DistantLightParamsCB
{
	float maxDistance = 180000.0f;
	float minDistance = 3072.0f;
	float nightFactor = 1.0f;
	float intensityScale = 1.0f;

	float sizeScale = 1.0f;
	std::uint32_t activeMaskLo = 0u;
	std::uint32_t activeMaskHi = 0u;
	std::uint32_t flags = 0u; // bit 0 = activeGridEnabled, bit 1 = checkVisibilityBits, bit 2 = reverseZ

	float pad0[4]{};
	float pad1[4]{};
};
static_assert(sizeof(DistantLightParamsCB) == 64);
STATIC_ASSERT_ALIGNAS_16(DistantLightParamsCB);

struct DistantLightRenderInput
{
	ID3D11Buffer* renderParamsCB = nullptr; // StreamLOD::RenderParamsCB (b0)
	ID3D11Buffer* cellFadeCB = nullptr;     // StreamLOD::CellFadeCB (b2)
	ID3D11Buffer* perFrameCBOverride = nullptr;
	ActiveCellGrid activeCells{};
	bool enableActiveCellCull = true;
	bool reverseZ = false;
	bool forceManualReverseDS = false; // Bind depthTestRevZ_ directly when host ReverseZ auto-flip is inactive on current shadowState camera
	float maxDistance = 180000.0f;
	float minDistance = 3072.0f;
	float nightFactor = 1.0f;
	float intensityScale = 1.0f;
	float sizeScale = 1.0f;
};

struct DistantLightStats
{
	std::uint32_t totalLights = 0u;
	std::uint32_t livePolledLinks = 0u;
};

// Milestone 5A — Single-draw GPU distant point-light glow sprite renderer ("Fake Lights").
// Renders all distant exterior LIGH placements in 1 DrawInstanced(6, N) call with
// VS-side active-cell, EnableParent/disabled, distance, and day/night culling.
class GpuDistantLightManager
{
public:
	~GpuDistantLightManager() = default;

	void SetupResources();
	void ClearShaderCache();
	void Release();

	bool BeginWorldspace(
		ID3D11Device* device,
		const WorldIndex& worldIndex,
		WorldspaceId worldspaceId,
		const WorldspaceSection* worldspaceOverride = nullptr);

	void UpdateVisibilityBitset(ID3D11DeviceContext* ctx, bool forceAll = false);

	bool Render(ID3D11DeviceContext* ctx, const DistantLightRenderInput& input);

	[[nodiscard]] bool IsReady() const noexcept
	{
		return initialized_ && lightCount_ > 0u && lightsBuf_ != nullptr;
	}
	[[nodiscard]] std::uint32_t GetLightCount() const noexcept { return lightCount_; }
	[[nodiscard]] DistantLightStats GetStats() const noexcept
	{
		return { lightCount_, static_cast<std::uint32_t>(enableLinks_.size()) };
	}

private:
	struct LightEnableLink
	{
		std::uint32_t lightIndex = 0u;
		FormId refFormId = kInvalidFormId;
		FormId enableParentFormId = kInvalidFormId;
		bool opposite = false;
		bool initiallyDisabled = false;
	};

	ID3D11VertexShader* GetLightVS(bool reverseZ);
	ID3D11PixelShader* GetLightPS(bool reverseZ);

	bool initialized_ = false;
	bool cachedReverseZ_ = false;
	std::uint32_t lightCount_ = 0u;

	std::unique_ptr<Buffer> lightsBuf_;
	std::unique_ptr<Buffer> visibilityBitsBuf_;
	std::vector<std::uint32_t> visibilityBitsCPU_;
	std::vector<LightEnableLink> enableLinks_;
	std::size_t pollCursor_ = 0u;
	bool needsInitialSync_ = false;

	std::unique_ptr<ConstantBuffer> paramsCB_;
	winrt::com_ptr<ID3D11BlendState> additiveBlendState_;
	winrt::com_ptr<ID3D11DepthStencilState> depthTestStdZ_;
	winrt::com_ptr<ID3D11DepthStencilState> depthTestRevZ_;
	winrt::com_ptr<ID3D11RasterizerState> rsCullNone_;
	winrt::com_ptr<ID3D11SamplerState> linearSampler_;

	ID3D11VertexShader* lightVS_ = nullptr;
	ID3D11PixelShader* lightPS_ = nullptr;
};

} // namespace streamlod::adapter
