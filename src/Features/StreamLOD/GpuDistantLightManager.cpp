#include "GpuDistantLightManager.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace streamlod::adapter
{
namespace
{
constexpr std::size_t kLightPollChunkSize = 128u;
constexpr std::uint32_t kLightParamActiveGrid = 1u << 0;
constexpr std::uint32_t kLightParamCheckVis = 1u << 1;
constexpr std::uint32_t kLightParamReverseZ = 1u << 2;
} // namespace

void GpuDistantLightManager::SetupResources()
{
	auto* device = globals::d3d::device;
	if (!device) {
		return;
	}

	if (!paramsCB_) {
		paramsCB_ = std::make_unique<ConstantBuffer>(ConstantBufferDesc<DistantLightParamsCB>());
	}

	if (!additiveBlendState_) {
		D3D11_BLEND_DESC bd{};
		bd.RenderTarget[0].BlendEnable = TRUE;
		bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
		bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
		bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
		bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
		bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
		if (SUCCEEDED(device->CreateBlendState(&bd, additiveBlendState_.put()))) {
			Util::SetResourceName(additiveBlendState_.get(), "StreamLOD::DistantLightsAdditiveBlend");
		}
	}

	if (!depthTestStdZ_) {
		D3D11_DEPTH_STENCIL_DESC dsd{};
		dsd.DepthEnable = TRUE;
		dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		dsd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		if (SUCCEEDED(device->CreateDepthStencilState(&dsd, depthTestStdZ_.put()))) {
			Util::SetResourceName(depthTestStdZ_.get(), "StreamLOD::DistantLightsDepthStdZ");
		}
	}

	if (!depthTestRevZ_) {
		D3D11_DEPTH_STENCIL_DESC dsd{};
		dsd.DepthEnable = TRUE;
		dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		dsd.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
		if (SUCCEEDED(device->CreateDepthStencilState(&dsd, depthTestRevZ_.put()))) {
			Util::SetResourceName(depthTestRevZ_.get(), "StreamLOD::DistantLightsDepthRevZ");
		}
	}

	if (!rsCullNone_) {
		D3D11_RASTERIZER_DESC rd{};
		rd.FillMode = D3D11_FILL_SOLID;
		rd.CullMode = D3D11_CULL_NONE;
		rd.DepthClipEnable = TRUE;
		if (SUCCEEDED(device->CreateRasterizerState(&rd, rsCullNone_.put()))) {
			Util::SetResourceName(rsCullNone_.get(), "StreamLOD::DistantLightsRS");
		}
	}

	if (!linearSampler_) {
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		if (SUCCEEDED(device->CreateSamplerState(&sd, linearSampler_.put()))) {
			Util::SetResourceName(linearSampler_.get(), "StreamLOD::DistantLightsLinearSampler");
		}
	}

	initialized_ = (paramsCB_ && additiveBlendState_ && depthTestStdZ_ && depthTestRevZ_ && rsCullNone_);
}

void GpuDistantLightManager::ClearShaderCache()
{
	if (lightVS_) {
		lightVS_->Release();
		lightVS_ = nullptr;
	}
	if (lightPS_) {
		lightPS_->Release();
		lightPS_ = nullptr;
	}
}

void GpuDistantLightManager::Release()
{
	ClearShaderCache();
	lightsBuf_.reset();
	visibilityBitsBuf_.reset();
	visibilityBitsCPU_.clear();
	enableLinks_.clear();
	paramsCB_.reset();
	additiveBlendState_ = nullptr;
	depthTestStdZ_ = nullptr;
	depthTestRevZ_ = nullptr;
	rsCullNone_ = nullptr;
	linearSampler_ = nullptr;
	lightCount_ = 0u;
	pollCursor_ = 0u;
	needsInitialSync_ = false;
	initialized_ = false;
}

ID3D11VertexShader* GpuDistantLightManager::GetLightVS(bool reverseZ)
{
	if (cachedReverseZ_ != reverseZ) {
		ClearShaderCache();
		cachedReverseZ_ = reverseZ;
	}
	if (!lightVS_) {
		std::vector<std::pair<const char*, const char*>> defines{ { "VSHADER", "" } };
		host::AppendHostShaderDefines(defines, false, reverseZ);
		lightVS_ = static_cast<ID3D11VertexShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\DistantLights.hlsl", defines, "vs_5_0"));
	}
	return lightVS_;
}

ID3D11PixelShader* GpuDistantLightManager::GetLightPS(bool reverseZ)
{
	if (cachedReverseZ_ != reverseZ) {
		ClearShaderCache();
		cachedReverseZ_ = reverseZ;
	}
	if (!lightPS_) {
		std::vector<std::pair<const char*, const char*>> defines{ { "PSHADER", "" } };
		host::AppendHostShaderDefines(defines, false, reverseZ);
		lightPS_ = static_cast<ID3D11PixelShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\DistantLights.hlsl", defines, "ps_5_0"));
	}
	return lightPS_;
}

bool GpuDistantLightManager::BeginWorldspace(
	ID3D11Device* device,
	const WorldIndex& worldIndex,
	WorldspaceId worldspaceId,
	const WorldspaceSection* worldspaceOverride)
{
	lightsBuf_.reset();
	visibilityBitsBuf_.reset();
	visibilityBitsCPU_.clear();
	enableLinks_.clear();
	lightCount_ = 0u;
	pollCursor_ = 0u;
	needsInitialSync_ = false;

	if (!device) {
		return false;
	}
	if (!initialized_) {
		SetupResources();
		if (!initialized_) {
			return false;
		}
	}

	const WorldspaceSection* ws = worldspaceOverride ? worldspaceOverride : worldIndex.FindWorldspace(worldspaceId);
	if (!ws || ws->lightPlacements.empty()) {
		return false;
	}

	std::vector<GpuDistantLightData> gpuLights;
	gpuLights.reserve(ws->lightPlacements.size());

	for (const WorldLightPlacement& lp : ws->lightPlacements) {
		if ((lp.flags & static_cast<std::uint16_t>(PlacementFlags::Deleted)) != 0u) {
			continue;
		}
		if (IsParkedOutOfWorldPlacement(*ws, lp.position)) {
			continue;
		}
		const bool initDisabled = (lp.flags & static_cast<std::uint16_t>(PlacementFlags::InitiallyDisabled)) != 0u;
		const bool isPersistent = (lp.flags & static_cast<std::uint16_t>(PlacementFlags::Persistent)) != 0u;
		if (initDisabled && lp.enableParentFormId == kInvalidFormId && !isPersistent) {
			continue;
		}

		const std::uint32_t idx = static_cast<std::uint32_t>(gpuLights.size());
		std::uint32_t instFlags = static_cast<std::uint32_t>(InstanceFlags::Active);
		if (lp.enableParentFormId != kInvalidFormId || (isPersistent && initDisabled)) {
			instFlags |= InstanceFlags::HasEnableParent;
			LightEnableLink link{};
			link.lightIndex = idx;
			link.refFormId = lp.refFormId;
			link.enableParentFormId = lp.enableParentFormId;
			link.opposite = (lp.flags & static_cast<std::uint16_t>(PlacementFlags::EnableParentOpposite)) != 0u;
			link.initiallyDisabled = initDisabled;
			enableLinks_.push_back(link);
		}

		const float r = static_cast<float>(lp.colorRgba8 & 0xFFu) / 255.0f;
		const float g = static_cast<float>((lp.colorRgba8 >> 8u) & 0xFFu) / 255.0f;
		const float b = static_cast<float>((lp.colorRgba8 >> 16u) & 0xFFu) / 255.0f;

		GpuDistantLightData d{};
		d.posAndRadius[0] = lp.position.x;
		d.posAndRadius[1] = lp.position.y;
		d.posAndRadius[2] = lp.position.z;
		d.posAndRadius[3] = std::max(lp.radius, 96.0f);
		d.colorAndIntensity[0] = r;
		d.colorAndIntensity[1] = g;
		d.colorAndIntensity[2] = b;
		d.colorAndIntensity[3] = std::clamp(lp.fade, 0.25f, 3.0f);
		d.meta[0] = instFlags;
		d.meta[1] = static_cast<std::uint32_t>(lp.lightFlags);
		d.meta[2] = std::bit_cast<std::uint32_t>(lp.cell.x);
		d.meta[3] = std::bit_cast<std::uint32_t>(lp.cell.y);
		gpuLights.push_back(d);
	}

	if (gpuLights.empty()) {
		return false;
	}

	try {
		const std::uint32_t count = static_cast<std::uint32_t>(gpuLights.size());
		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = count * static_cast<UINT>(sizeof(GpuDistantLightData));
			bd.Usage = D3D11_USAGE_IMMUTABLE;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuDistantLightData);
			D3D11_SUBRESOURCE_DATA initData{ gpuLights.data(), 0u, 0u };
			lightsBuf_ = std::make_unique<Buffer>(bd, &initData, "StreamLOD::DistantLights");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = count;
			lightsBuf_->CreateSRV(sd);
		}

		const std::uint32_t wordCount = std::max<std::uint32_t>(1u, (count + 31u) / 32u);
		visibilityBitsCPU_.assign(wordCount, 0xFFFFFFFFu);
		for (const LightEnableLink& link : enableLinks_) {
			if (link.initiallyDisabled) {
				visibilityBitsCPU_[link.lightIndex >> 5u] &= ~(1u << (link.lightIndex & 31u));
			}
		}

		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = wordCount * static_cast<UINT>(sizeof(std::uint32_t));
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(std::uint32_t);
			D3D11_SUBRESOURCE_DATA initData{ visibilityBitsCPU_.data(), 0u, 0u };
			visibilityBitsBuf_ = std::make_unique<Buffer>(bd, &initData, "StreamLOD::DistantLightVisBits");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = wordCount;
			visibilityBitsBuf_->CreateSRV(sd);
		}

		lightCount_ = count;
		needsInitialSync_ = !enableLinks_.empty();
		logger::info(
			"[StreamLOD] M5A Distant Lights ready for worldspace 0x{:08X}: {} exterior lights ({} live-polled)",
			worldspaceId,
			lightCount_,
			enableLinks_.size());
		return true;
	} catch (...) {
		logger::error("[StreamLOD] Failed to allocate GPU buffers for M5A distant lights");
		lightsBuf_.reset();
		visibilityBitsBuf_.reset();
		lightCount_ = 0u;
		return false;
	}
}

void GpuDistantLightManager::UpdateVisibilityBitset(ID3D11DeviceContext* ctx, bool forceAll)
{
	if (!ctx || !visibilityBitsBuf_ || enableLinks_.empty() || visibilityBitsCPU_.empty()) {
		return;
	}

	const bool syncAll = forceAll || needsInitialSync_;
	needsInitialSync_ = false;

	const std::size_t total = enableLinks_.size();
	const std::size_t count = syncAll ? total : std::min(total, kLightPollChunkSize);
	std::size_t cursor = syncAll ? 0u : pollCursor_;
	bool changed = false;

	for (std::size_t i = 0u; i < count; ++i) {
		const LightEnableLink& link = enableLinks_[cursor];
		cursor = (cursor + 1u) % total;

		bool visible = !link.initiallyDisabled;
		if (auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(link.refFormId)) {
			visible = !ref->IsDisabled() && !ref->IsDeleted();
		} else if (link.enableParentFormId != kInvalidFormId) {
			if (auto* parent = RE::TESForm::LookupByID<RE::TESObjectREFR>(link.enableParentFormId)) {
				const bool parentOn = !parent->IsDisabled() && !parent->IsDeleted();
				visible = link.opposite ? !parentOn : parentOn;
			}
		}

		const std::uint32_t wordIdx = link.lightIndex >> 5u;
		if (wordIdx >= visibilityBitsCPU_.size()) continue;
		const std::uint32_t bit = 1u << (link.lightIndex & 31u);
		const bool wasVis = (visibilityBitsCPU_[wordIdx] & bit) != 0u;
		if (visible != wasVis) {
			if (visible) visibilityBitsCPU_[wordIdx] |= bit;
			else visibilityBitsCPU_[wordIdx] &= ~bit;
			changed = true;
		}
	}
	pollCursor_ = cursor;

	if (changed) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(ctx->Map(visibilityBitsBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
			std::memcpy(mapped.pData, visibilityBitsCPU_.data(), visibilityBitsCPU_.size() * sizeof(std::uint32_t));
			ctx->Unmap(visibilityBitsBuf_->resource.get(), 0u);
		}
	}
}

bool GpuDistantLightManager::Render(ID3D11DeviceContext* ctx, const DistantLightRenderInput& input)
{
	if (!ctx || !IsReady() || !input.renderParamsCB || !input.cellFadeCB) {
		return false;
	}
	if (input.intensityScale <= 0.001f || input.sizeScale <= 0.001f) {
		return false;
	}

	ID3D11VertexShader* vs = GetLightVS(input.reverseZ);
	ID3D11PixelShader* ps = GetLightPS(input.reverseZ);
	if (!vs || !ps) {
		return false;
	}

	UpdateVisibilityBitset(ctx, false);

	DistantLightParamsCB cb{};
	cb.maxDistance = std::max(input.maxDistance, 8192.0f);
	cb.minDistance = std::max(input.minDistance, 512.0f);
	cb.nightFactor = std::clamp(input.nightFactor, 0.0f, 1.0f);
	cb.intensityScale = std::clamp(input.intensityScale, 0.0f, 4.0f);
	cb.sizeScale = std::clamp(input.sizeScale, 0.25f, 3.0f);
	cb.activeMaskLo = static_cast<std::uint32_t>(input.activeCells.attachedMask & 0xFFFFFFFFull);
	cb.activeMaskHi = static_cast<std::uint32_t>((input.activeCells.attachedMask >> 32u) & 0xFFFFFFFFull);
	cb.flags =
		((input.enableActiveCellCull && input.activeCells.gridLength > 0u) ? kLightParamActiveGrid : 0u) |
		(!enableLinks_.empty() ? kLightParamCheckVis : 0u) |
		(input.reverseZ ? kLightParamReverseZ : 0u);
	paramsCB_->Update(cb);

	ID3D11Buffer* perFrameCB = input.perFrameCBOverride
		? input.perFrameCBOverride
		: (globals::game::perFrame.get() ? *globals::game::perFrame.get() : nullptr);
	ID3D11Buffer* permutationCB = (globals::state && globals::state->permutationCB)
		? globals::state->permutationCB->CB()
		: nullptr;
	ID3D11Buffer* sharedDataCB = (globals::state && globals::state->sharedDataCB)
		? globals::state->sharedDataCB->CB()
		: nullptr;
	ID3D11Buffer* featureDataCB = (globals::state && globals::state->featureDataCB)
		? globals::state->featureDataCB->CB()
		: nullptr;
	ID3D11Buffer* vsCBs[3]{ input.renderParamsCB, paramsCB_->CB(), input.cellFadeCB };
	ID3D11Buffer* psCBs[2]{ input.renderParamsCB, paramsCB_->CB() };
	ID3D11Buffer* hostPSCBs[3]{ permutationCB, sharedDataCB, featureDataCB };
	ID3D11ShaderResourceView* vsSRVs[2]{
		lightsBuf_->srv.get(),
		visibilityBitsBuf_ ? visibilityBitsBuf_->srv.get() : nullptr
	};

	const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	const bool manualReverseDS = input.forceManualReverseDS || (input.reverseZ && !host::HostAutoFlipsDepthStencilState());
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->RSSetState(rsCullNone_.get());
	ctx->OMSetBlendState(additiveBlendState_.get(), blendFactor, 0xFFFFFFFFu);
	ctx->OMSetDepthStencilState(manualReverseDS ? depthTestRevZ_.get() : depthTestStdZ_.get(), 0u);

	ctx->VSSetShader(vs, nullptr, 0);
	ctx->VSSetConstantBuffers(0, 3, vsCBs);
	if (sharedDataCB) ctx->VSSetConstantBuffers(5, 1, &sharedDataCB);
	if (perFrameCB) ctx->VSSetConstantBuffers(12, 1, &perFrameCB);
	ctx->VSSetShaderResources(0, 2, vsSRVs);

	ctx->PSSetShader(ps, nullptr, 0);
	ctx->PSSetConstantBuffers(0, 2, psCBs);
	ctx->PSSetConstantBuffers(4, 3, hostPSCBs);
	if (perFrameCB) ctx->PSSetConstantBuffers(12, 1, &perFrameCB);
	if (linearSampler_) {
		ID3D11SamplerState* samps[1]{ linearSampler_.get() };
		ctx->PSSetSamplers(0, 1, samps);
	}

	ctx->DrawInstanced(6u, lightCount_, 0u, 0u);

	ID3D11ShaderResourceView* nullSRVs[2]{ nullptr, nullptr };
	ctx->VSSetShaderResources(0, 2, nullSRVs);
	ctx->VSSetShader(nullptr, nullptr, 0);
	ctx->PSSetShader(nullptr, nullptr, 0);
	return true;
}

} // namespace streamlod::adapter
