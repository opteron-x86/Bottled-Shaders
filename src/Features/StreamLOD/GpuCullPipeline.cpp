#include "GpuCullPipeline.h"

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

namespace streamlod::adapter
{
namespace
{
constexpr std::uint32_t kCullGroupSize = 64u;
constexpr std::uint32_t kFlagFrustumCull = 1u << 0;
constexpr std::uint32_t kFlagReverseZ = 1u << 1;
constexpr std::uint32_t kFlagCheckModelMeta = 1u << 2;
constexpr std::uint32_t kFlagCheckVisibilityBits = 1u << 3;
constexpr std::uint32_t kFlagMesh3DEnabled = 1u << 4;
constexpr std::uint32_t kFlagImpostorsEnabled = 1u << 5;

struct DrawIndexedInstancedIndirectArgs
{
	std::uint32_t indexCountPerInstance = 0u;
	std::uint32_t instanceCount = 0u;
	std::uint32_t startIndexLocation = 0u;
	std::int32_t baseVertexLocation = 0;
	std::uint32_t startInstanceLocation = 0u;
};
static_assert(sizeof(DrawIndexedInstancedIndirectArgs) == 20);
} // namespace

void GpuCullPipeline::SetupResources()
{
	cullParamsCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<GpuCullParamsCB>(),
		"StreamLOD::CullParamsCB");
}

void GpuCullPipeline::ClearShaderCache()
{
	if (cullCSStandardZ_) {
		cullCSStandardZ_->Release();
		cullCSStandardZ_ = nullptr;
	}
	if (cullCSReverseZ_) {
		cullCSReverseZ_->Release();
		cullCSReverseZ_ = nullptr;
	}
}

void GpuCullPipeline::Release()
{
	ClearShaderCache();
	instanceCountUAV_ = nullptr;
	indirectArgsBuf_.reset();
	visibleIndicesBuf_.reset();
	instancesBuf_.reset();
	cullParamsCB_.reset();
	instanceCount_ = 0u;
	capacity_ = 0u;
	meshIndexCount_ = 0u;
}

ID3D11ComputeShader* GpuCullPipeline::GetCullCS(bool reverseZ)
{
	ID3D11ComputeShader*& slot = reverseZ ? cullCSReverseZ_ : cullCSStandardZ_;
	if (!slot) {
		std::vector<std::pair<const char*, const char*>> defines;
		if (reverseZ) {
			defines.push_back({ "STREAMLOD_REVERSE_Z", "1" });
		}
		slot = static_cast<ID3D11ComputeShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\CullInstances.cs.hlsl", defines, "cs_5_0"));
		if (!slot) {
			logger::error("[StreamLOD] Failed to compile CullInstances.cs.hlsl (reverseZ={})", reverseZ);
		}
	}
	return slot;
}

bool GpuCullPipeline::CreateIndirectArgsBuffer(ID3D11Device* device, std::uint32_t indexCount)
{
	if (!device) {
		return false;
	}

	instanceCountUAV_ = nullptr;
	indirectArgsBuf_.reset();

	DrawIndexedInstancedIndirectArgs initArgs{};
	initArgs.indexCountPerInstance = indexCount;

	D3D11_BUFFER_DESC bd{};
	bd.ByteWidth = sizeof(DrawIndexedInstancedIndirectArgs);
	bd.Usage = D3D11_USAGE_DEFAULT;
	bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;

	D3D11_SUBRESOURCE_DATA initData{ &initArgs, 0, 0 };
	try {
		indirectArgsBuf_ = std::make_unique<Buffer>(bd, &initData, "StreamLOD::IndirectArgs");
	} catch (...) {
		logger::error("[StreamLOD] Failed to create DrawIndexedInstancedIndirect args buffer");
		return false;
	}

	// Window raw UAV onto element 1 (byte offset 4 = InstanceCount) so ClearUnorderedAccessViewUint
	// resets InstanceCount to 0 every frame without disturbing IndexCountPerInstance at element 0.
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	uavDesc.Buffer.FirstElement = 1u;
	uavDesc.Buffer.NumElements = 1u;
	uavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;

	if (FAILED(device->CreateUnorderedAccessView(
			indirectArgsBuf_->resource.get(),
			&uavDesc,
			instanceCountUAV_.put())) ||
		!instanceCountUAV_) {
		logger::error("[StreamLOD] Failed to create indirect InstanceCount UAV");
		indirectArgsBuf_.reset();
		return false;
	}
	Util::SetResourceName(instanceCountUAV_.get(), "StreamLOD::IndirectInstanceCount UAV");
	meshIndexCount_ = indexCount;
	return true;
}

bool GpuCullPipeline::UploadInstances(
	ID3D11Device* device,
	std::span<const GpuInstanceData> instances,
	std::uint32_t meshIndexCount)
{
	if (!device || instances.empty() || meshIndexCount == 0u) {
		instanceCount_ = 0u;
		return false;
	}

	const std::uint32_t count = static_cast<std::uint32_t>(instances.size());

	instancesBuf_.reset();
	{
		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = count * static_cast<std::uint32_t>(sizeof(GpuInstanceData));
		bd.Usage = D3D11_USAGE_DEFAULT;
		bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		bd.StructureByteStride = sizeof(GpuInstanceData);

		D3D11_SUBRESOURCE_DATA initData{ instances.data(), 0, 0 };
		try {
			instancesBuf_ = std::make_unique<Buffer>(bd, &initData, "StreamLOD::Instances");
			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_UNKNOWN;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvDesc.Buffer.FirstElement = 0u;
			srvDesc.Buffer.NumElements = count;
			instancesBuf_->CreateSRV(srvDesc);
		} catch (...) {
			logger::error("[StreamLOD] Failed to allocate instance StructuredBuffer ({} instances)", count);
			instancesBuf_.reset();
			instanceCount_ = 0u;
			return false;
		}
	}

	if (count > capacity_ || !visibleIndicesBuf_) {
		visibleIndicesBuf_.reset();
		capacity_ = 0u;

		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = count * static_cast<std::uint32_t>(sizeof(std::uint32_t));
		bd.Usage = D3D11_USAGE_DEFAULT;
		bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		bd.StructureByteStride = sizeof(std::uint32_t);

		try {
			visibleIndicesBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::VisibleIndices");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_UNKNOWN;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvDesc.Buffer.FirstElement = 0u;
			srvDesc.Buffer.NumElements = count;
			visibleIndicesBuf_->CreateSRV(srvDesc);

			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = DXGI_FORMAT_UNKNOWN;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uavDesc.Buffer.FirstElement = 0u;
			uavDesc.Buffer.NumElements = count;
			visibleIndicesBuf_->CreateUAV(uavDesc);

			capacity_ = count;
		} catch (...) {
			logger::error("[StreamLOD] Failed to allocate visible-index StructuredBuffer ({} entries)", count);
			visibleIndicesBuf_.reset();
			instanceCount_ = 0u;
			return false;
		}
	}

	if (!indirectArgsBuf_ || meshIndexCount_ != meshIndexCount) {
		if (!CreateIndirectArgsBuffer(device, meshIndexCount)) {
			instanceCount_ = 0u;
			return false;
		}
	}

	instanceCount_ = count;
	logger::info("[StreamLOD] Uploaded {} GPU instances ({:.2f} KB, indexCount={})", count,
		static_cast<double>(count * sizeof(GpuInstanceData)) / 1024.0, meshIndexCount);
	return true;
}

bool GpuCullPipeline::DispatchCull(ID3D11DeviceContext* ctx, const CullDispatchInput& input)
{
	if (!ctx || instanceCount_ == 0u || !cullParamsCB_ || !instancesBuf_ || !visibleIndicesBuf_ || !instanceCountUAV_) {
		return false;
	}

	ID3D11ComputeShader* cs = GetCullCS(input.reverseZ);
	if (!cs) {
		return false;
	}

	const bool hasMesh3D =
		input.enableMesh3D &&
		input.tree3DBucketsSRV &&
		input.mesh3DVisibleIndicesUAV &&
		input.mesh3DModelCountsUAV &&
		input.mesh3DBucketCount > 0u &&
		input.mesh3DMaxDist > 0.0f;

	const UINT clearZero[4]{ 0u, 0u, 0u, 0u };
	ctx->ClearUnorderedAccessViewUint(instanceCountUAV_.get(), clearZero);
	if (hasMesh3D) {
		ctx->ClearUnorderedAccessViewUint(input.mesh3DModelCountsUAV, clearZero);
	}

	GpuCullParamsCB cb{};
	for (std::size_t i = 0; i < 6u; ++i) {
		cb.frustumPlanes[i][0] = input.frustum.planes[i].x;
		cb.frustumPlanes[i][1] = input.frustum.planes[i].y;
		cb.frustumPlanes[i][2] = input.frustum.planes[i].z;
		cb.frustumPlanes[i][3] = input.frustum.planes[i].w;
	}

	const float maxDist = std::max(1.0f, input.maxRenderDistance);
	const float minDist = std::max(0.0f, input.minRenderDistance);
	cb.maxDistSq = maxDist * maxDist;
	cb.minDistSq = minDist * minDist;
	cb.projScale = std::max(1.0f, input.projScale);
	cb.minPixelSize = std::max(0.0f, input.minPixelSize);

	cb.hiZEnabled = input.hiZ.valid ? 1.0f : 0.0f;
	cb.hiZWidth = input.hiZ.width;
	cb.hiZHeight = input.hiZ.height;
	cb.hiZTexelPixels = std::max(1.0f, input.hiZ.texelPixels);
	cb.hiZMipCount = std::max(1.0f, input.hiZ.mipCount);
	cb.occlusionBias = std::max(0.0f, input.occlusionBias);
	cb.hiZUVScaleX = input.hiZ.uvScaleX;
	cb.hiZUVScaleY = input.hiZ.uvScaleY;

	cb.activeGridOriginX = input.activeCells.originCellX;
	cb.activeGridOriginY = input.activeCells.originCellY;
	cb.activeGridLength = input.activeCells.gridLength;
	cb.activeGridEnabled = (input.enableActiveCellCull && input.activeCells.valid) ? 1u : 0u;
	cb.activeMaskLo = input.activeCells.MaskLo();
	cb.activeMaskHi = input.activeCells.MaskHi();
	cb.instanceCount = instanceCount_;
	const bool checkMeta = (input.modelMetaSRV != nullptr) || hasMesh3D;
	cb.flags = (input.enableFrustumCull ? kFlagFrustumCull : 0u) |
	           (input.reverseZ ? kFlagReverseZ : 0u) |
	           (checkMeta ? kFlagCheckModelMeta : 0u) |
	           (input.enableVisibilitySRV ? kFlagCheckVisibilityBits : 0u) |
	           (hasMesh3D ? kFlagMesh3DEnabled : 0u) |
	           ((input.enableImpostors && input.modelMetaSRV) ? kFlagImpostorsEnabled : 0u);

	cb.mesh3DMaxDist = hasMesh3D ? std::max(1.0f, input.mesh3DMaxDist) : 0.0f;
	cb.mesh3DFadeStart = hasMesh3D
		? std::max(0.0f, cb.mesh3DMaxDist - std::max(0.0f, input.mesh3DFadeWidth))
		: 0.0f;
	cb.mesh3DBucketCount = hasMesh3D ? input.mesh3DBucketCount : 0u;

	cullParamsCB_->Update(cb);

	ID3D11Buffer* pf = input.perFrameOverride
		? input.perFrameOverride
		: (globals::game::perFrame.get() ? *globals::game::perFrame.get() : nullptr);
	if (!pf) {
		return false;
	}

	ID3D11Buffer* cbs[1]{ cullParamsCB_->CB() };
	ID3D11Buffer* perFrameCB[1]{ pf };
	ID3D11ShaderResourceView* srvs[5]{
		instancesBuf_->srv.get(),
		input.hiZ.valid ? input.hiZ.srv : nullptr,
		input.modelMetaSRV,
		input.enableVisibilitySRV,
		hasMesh3D ? input.tree3DBucketsSRV : nullptr
	};
	ID3D11UnorderedAccessView* uavs[4]{
		visibleIndicesBuf_->uav.get(),
		instanceCountUAV_.get(),
		hasMesh3D ? input.mesh3DVisibleIndicesUAV : nullptr,
		hasMesh3D ? input.mesh3DModelCountsUAV : nullptr
	};

	ctx->CSSetShader(cs, nullptr, 0);
	ctx->CSSetConstantBuffers(0, 1, cbs);
	ctx->CSSetConstantBuffers(12, 1, perFrameCB);
	ctx->CSSetShaderResources(0, 5, srvs);
	ctx->CSSetUnorderedAccessViews(0, hasMesh3D ? 4u : 2u, uavs, nullptr);

	const std::uint32_t groups = (instanceCount_ + kCullGroupSize - 1u) / kCullGroupSize;
	ctx->Dispatch(groups, 1u, 1u);

	ID3D11UnorderedAccessView* nullUAVs[4]{ nullptr, nullptr, nullptr, nullptr };
	ID3D11ShaderResourceView* nullSRVs[5]{ nullptr, nullptr, nullptr, nullptr, nullptr };
	ctx->CSSetUnorderedAccessViews(0, 4, nullUAVs, nullptr);
	ctx->CSSetShaderResources(0, 5, nullSRVs);
	ctx->CSSetShader(nullptr, nullptr, 0);

	return true;
}

} // namespace streamlod::adapter
