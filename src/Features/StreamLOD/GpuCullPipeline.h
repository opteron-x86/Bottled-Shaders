#pragma once

#include <d3d11.h>

#include <cstdint>
#include <memory>
#include <span>

#include "HostBridge.h"
#include "streamlod/Types.h"

namespace streamlod::adapter
{
// Constant buffer layout shared byte-for-byte with `CullInstances.cs.hlsl` (`cbuffer CullParams : register(b0)`).
struct alignas(16) GpuCullParamsCB
{
	float frustumPlanes[6][4]{}; // World-space planes: dot(n, p) - d >= -radius

	float maxDistSq = 0.0f;
	float minDistSq = 0.0f;
	float projScale = 1080.0f;
	float minPixelSize = 1.5f;

	float hiZEnabled = 0.0f;
	float hiZWidth = 0.0f;
	float hiZHeight = 0.0f;
	float hiZTexelPixels = 4.0f;

	float hiZMipCount = 1.0f;
	float occlusionBias = 0.001f;
	float hiZUVScaleX = 1.0f;
	float hiZUVScaleY = 1.0f;

	std::int32_t activeGridOriginX = 0;
	std::int32_t activeGridOriginY = 0;
	std::uint32_t activeGridLength = 0u;
	std::uint32_t activeGridEnabled = 0u;

	std::uint32_t activeMaskLo = 0u;
	std::uint32_t activeMaskHi = 0u;
	std::uint32_t instanceCount = 0u;
	std::uint32_t flags = 0u; // bit 0=frustum, bit 1=reverseZ, bit 2=checkModelMeta, bit 3=checkVisibilityBits, bit 4=mesh3DEnabled, bit 5=impostorsEnabled

	float mesh3DMaxDist = 0.0f;
	float mesh3DFadeStart = 0.0f;
	std::uint32_t mesh3DBucketCount = 0u;
	std::uint32_t mesh3DReserved = 0u;
};
STATIC_ASSERT_ALIGNAS_16(GpuCullParamsCB);

struct CullDispatchInput
{
	FrustumPlanes frustum{};
	ActiveCellGrid activeCells{};
	host::HiZSnapshot hiZ{};
	ID3D11ShaderResourceView* modelMetaSRV = nullptr;
	ID3D11ShaderResourceView* enableVisibilitySRV = nullptr;
	ID3D11ShaderResourceView* tree3DBucketsSRV = nullptr;
	ID3D11UnorderedAccessView* mesh3DVisibleIndicesUAV = nullptr;
	ID3D11UnorderedAccessView* mesh3DModelCountsUAV = nullptr;
	ID3D11Buffer* perFrameOverride = nullptr;
	std::uint32_t mesh3DBucketCount = 0u;
	float mesh3DMaxDist = 0.0f;
	float mesh3DFadeWidth = 4096.0f;
	bool enableImpostors = true;
	bool enableMesh3D = false;
	float maxRenderDistance = 120000.0f;
	float minRenderDistance = 0.0f;
	float projScale = 1080.0f;
	float minPixelSize = 1.5f;
	float occlusionBias = 0.001f;
	bool enableFrustumCull = true;
	bool enableActiveCellCull = true;
	bool reverseZ = false;
};

// Manages GPU instance upload, compute culling (frustum + distance + 5x5 cell bitmask + Hi-Z +
// M1a model residency + EnableParent visibility bitset), visible index compaction, and
// DrawIndexedInstancedIndirect argument generation.
class GpuCullPipeline
{
public:
	void SetupResources();
	void ClearShaderCache();
	void Release();

	// Uploads a flat array of GpuInstanceData and allocates matching visible-index & indirect-args buffers.
	bool UploadInstances(
		ID3D11Device* device,
		std::span<const GpuInstanceData> instances,
		std::uint32_t meshIndexCount);

	// Dispatches `CullInstances.cs.hlsl` to populate visibleIndicesSRV and indirectArgsBuffer.
	bool DispatchCull(ID3D11DeviceContext* ctx, const CullDispatchInput& input);

	[[nodiscard]] std::uint32_t GetInstanceCount() const noexcept { return instanceCount_; }
	[[nodiscard]] ID3D11ShaderResourceView* GetInstancesSRV() const noexcept
	{
		return instancesBuf_ ? instancesBuf_->srv.get() : nullptr;
	}
	[[nodiscard]] ID3D11ShaderResourceView* GetVisibleIndicesSRV() const noexcept
	{
		return visibleIndicesBuf_ ? visibleIndicesBuf_->srv.get() : nullptr;
	}
	[[nodiscard]] ID3D11Buffer* GetIndirectArgsBuffer() const noexcept
	{
		return indirectArgsBuf_ ? indirectArgsBuf_->resource.get() : nullptr;
	}

private:
	ID3D11ComputeShader* GetCullCS(bool reverseZ);
	bool CreateIndirectArgsBuffer(ID3D11Device* device, std::uint32_t indexCount);

	std::unique_ptr<ConstantBuffer> cullParamsCB_;
	std::unique_ptr<Buffer> instancesBuf_;
	std::unique_ptr<Buffer> visibleIndicesBuf_;
	std::unique_ptr<Buffer> indirectArgsBuf_;
	winrt::com_ptr<ID3D11UnorderedAccessView> instanceCountUAV_;

	ID3D11ComputeShader* cullCSStandardZ_ = nullptr;
	ID3D11ComputeShader* cullCSReverseZ_ = nullptr;

	std::uint32_t instanceCount_ = 0u;
	std::uint32_t capacity_ = 0u;
	std::uint32_t meshIndexCount_ = 0u;
};

} // namespace streamlod::adapter
