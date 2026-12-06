#include "GpuDistantVfxManager.h"

#include <DirectXTex.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace streamlod::adapter
{
namespace
{
constexpr std::size_t kVfxPollChunkSize = 128u;
constexpr std::uint32_t kVfxMaxTextureDim = 512u;
constexpr std::uint32_t kVfxCullActiveGrid = 1u << 0;
constexpr std::uint32_t kVfxCullCheckVis = 1u << 1;
constexpr std::uint32_t kVfxCullReverseZ = 1u << 2;

[[nodiscard]] std::array<float, 4> VfxEulerXyzToQuat(float rx, float ry, float rz) noexcept
{
	const float sx = std::sin(rx), cx = std::cos(rx);
	const float sy = std::sin(ry), cy = std::cos(ry);
	const float sz = std::sin(rz), cz = std::cos(rz);

	const float m00 = cy * cz;
	const float m01 = cy * sz;
	const float m02 = -sy;
	const float m10 = sx * sy * cz - cx * sz;
	const float m11 = sx * sy * sz + cx * cz;
	const float m12 = sx * cy;
	const float m20 = cx * sy * cz + sx * sz;
	const float m21 = cx * sy * sz - sx * cz;
	const float m22 = cx * cy;

	float qx = 0.0f, qy = 0.0f, qz = 0.0f, qw = 1.0f;
	const float tr = m00 + m11 + m22;
	if (tr > 0.0f) {
		const float s = 2.0f * std::sqrt(std::max(tr + 1.0f, 1e-12f));
		qw = 0.25f * s;
		qx = (m21 - m12) / s;
		qy = (m02 - m20) / s;
		qz = (m10 - m01) / s;
	} else if (m00 > m11 && m00 > m22) {
		const float s = 2.0f * std::sqrt(std::max(1.0f + m00 - m11 - m22, 1e-12f));
		qw = (m21 - m12) / s;
		qx = 0.25f * s;
		qy = (m01 + m10) / s;
		qz = (m02 + m20) / s;
	} else if (m11 > m22) {
		const float s = 2.0f * std::sqrt(std::max(1.0f + m11 - m00 - m22, 1e-12f));
		qw = (m02 - m20) / s;
		qx = (m01 + m10) / s;
		qy = 0.25f * s;
		qz = (m12 + m21) / s;
	} else {
		const float s = 2.0f * std::sqrt(std::max(1.0f + m22 - m00 - m11, 1e-12f));
		qw = (m10 - m01) / s;
		qx = (m02 + m20) / s;
		qy = (m12 + m21) / s;
		qz = 0.25f * s;
	}

	const float lenSq = qx * qx + qy * qy + qz * qz + qw * qw;
	if (lenSq > 1e-12f) {
		const float invLen = 1.0f / std::sqrt(lenSq);
		return { qx * invLen, qy * invLen, qz * invLen, qw * invLen };
	}
	return { 0.0f, 0.0f, 0.0f, 1.0f };
}

[[nodiscard]] std::uint32_t EncodeVfxOctNormalSnorm16x2(const Vec3& rawN) noexcept
{
	float nx = std::isfinite(rawN.x) ? rawN.x : 0.0f;
	float ny = std::isfinite(rawN.y) ? rawN.y : 0.0f;
	float nz = std::isfinite(rawN.z) ? rawN.z : 1.0f;
	const float lenSq = nx * nx + ny * ny + nz * nz;
	if (lenSq > 1e-12f) {
		const float invLen = 1.0f / std::sqrt(lenSq);
		nx *= invLen;
		ny *= invLen;
		nz *= invLen;
	} else {
		nx = 0.0f;
		ny = 0.0f;
		nz = 1.0f;
	}
	const float invL1 = 1.0f / std::max(std::abs(nx) + std::abs(ny) + std::abs(nz), 1e-12f);
	float ox = nx * invL1;
	float oy = ny * invL1;
	if (nz < 0.0f) {
		const float fx = (1.0f - std::abs(oy)) * ((ox >= 0.0f) ? 1.0f : -1.0f);
		const float fy = (1.0f - std::abs(ox)) * ((oy >= 0.0f) ? 1.0f : -1.0f);
		ox = fx;
		oy = fy;
	}
	const std::int32_t ix = std::clamp(static_cast<std::int32_t>(std::lround(std::clamp(ox, -1.0f, 1.0f) * 32767.0f)), -32767, 32767);
	const std::int32_t iy = std::clamp(static_cast<std::int32_t>(std::lround(std::clamp(oy, -1.0f, 1.0f) * 32767.0f)), -32767, 32767);
	const auto ux = static_cast<std::uint16_t>(static_cast<std::int16_t>(ix));
	const auto uy = static_cast<std::uint16_t>(static_cast<std::int16_t>(iy));
	return static_cast<std::uint32_t>(ux) | (static_cast<std::uint32_t>(uy) << 16u);
}

[[nodiscard]] std::uint32_t PackVfxRgba8(const Vec4& c) noexcept
{
	const auto q = [](float v) noexcept -> std::uint32_t {
		const float fv = std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 1.0f;
		return static_cast<std::uint32_t>(std::clamp(static_cast<int>(std::lround(fv * 255.0f)), 0, 255));
	};
	return q(c.x) | (q(c.y) << 8u) | (q(c.z) << 16u) | (q(c.w) << 24u);
}

[[nodiscard]] winrt::com_ptr<ID3D11ShaderResourceView> CreateSolidWhiteSRV(ID3D11Device* device)
{
	const std::uint8_t rgba[4]{ 255u, 255u, 255u, 255u };
	D3D11_TEXTURE2D_DESC td{};
	td.Width = 1u;
	td.Height = 1u;
	td.MipLevels = 1u;
	td.ArraySize = 1u;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	td.SampleDesc.Count = 1u;
	td.Usage = D3D11_USAGE_IMMUTABLE;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA init{ rgba, 4u, 4u };
	winrt::com_ptr<ID3D11Texture2D> tex;
	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	if (SUCCEEDED(device->CreateTexture2D(&td, &init, tex.put()))) {
		if (SUCCEEDED(device->CreateShaderResourceView(tex.get(), nullptr, srv.put()))) {
			Util::SetResourceName(srv.get(), "StreamLOD::DistantVfxWhiteFallback");
		}
	}
	return srv;
}
} // namespace

GpuDistantVfxManager::~GpuDistantVfxManager()
{
	StopWorker();
}

void GpuDistantVfxManager::StopWorker()
{
	if (worker_.joinable()) {
		worker_.request_stop();
		queueCv_.notify_all();
		worker_.join();
	}
	std::scoped_lock lk(queueMutex_);
	prepareQueue_.clear();
	readyQueue_.clear();
}

void GpuDistantVfxManager::SetupResources()
{
	auto* device = globals::d3d::device;
	if (!device) {
		return;
	}

	if (!drawParamsCB_) {
		drawParamsCB_ = std::make_unique<ConstantBuffer>(ConstantBufferDesc<DistantVfxDrawCB>());
	}

	if (!alphaBlendState_) {
		D3D11_BLEND_DESC bd{};
		bd.RenderTarget[0].BlendEnable = TRUE;
		bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
		bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
		bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
		bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
		if (SUCCEEDED(device->CreateBlendState(&bd, alphaBlendState_.put()))) {
			Util::SetResourceName(alphaBlendState_.get(), "StreamLOD::DistantVfxAlphaBlend");
		}
	}

	if (!additiveBlendState_) {
		D3D11_BLEND_DESC bd{};
		bd.RenderTarget[0].BlendEnable = TRUE;
		bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
		bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
		bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
		bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
		bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
		if (SUCCEEDED(device->CreateBlendState(&bd, additiveBlendState_.put()))) {
			Util::SetResourceName(additiveBlendState_.get(), "StreamLOD::DistantVfxAdditiveBlend");
		}
	}

	if (!depthTestStdZ_) {
		D3D11_DEPTH_STENCIL_DESC dsd{};
		dsd.DepthEnable = TRUE;
		dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		dsd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		if (SUCCEEDED(device->CreateDepthStencilState(&dsd, depthTestStdZ_.put()))) {
			Util::SetResourceName(depthTestStdZ_.get(), "StreamLOD::DistantVfxDepthStdZ");
		}
	}

	if (!depthTestRevZ_) {
		D3D11_DEPTH_STENCIL_DESC dsd{};
		dsd.DepthEnable = TRUE;
		dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		dsd.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
		if (SUCCEEDED(device->CreateDepthStencilState(&dsd, depthTestRevZ_.put()))) {
			Util::SetResourceName(depthTestRevZ_.get(), "StreamLOD::DistantVfxDepthRevZ");
		}
	}

	if (!rsSolid_) {
		D3D11_RASTERIZER_DESC rd{};
		rd.FillMode = D3D11_FILL_SOLID;
		rd.CullMode = D3D11_CULL_BACK;
		rd.FrontCounterClockwise = TRUE;
		rd.DepthClipEnable = TRUE;
		device->CreateRasterizerState(&rd, rsSolid_.put());
	}

	if (!rsDoubleSided_) {
		D3D11_RASTERIZER_DESC rd{};
		rd.FillMode = D3D11_FILL_SOLID;
		rd.CullMode = D3D11_CULL_NONE;
		rd.DepthClipEnable = TRUE;
		device->CreateRasterizerState(&rd, rsDoubleSided_.put());
	}

	if (!linearWrapSampler_) {
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		device->CreateSamplerState(&sd, linearWrapSampler_.put());
	}

	if (!linearClampSampler_) {
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		device->CreateSamplerState(&sd, linearClampSampler_.put());
	}

	if (!fallbackWhiteSRV_) {
		fallbackWhiteSRV_ = CreateSolidWhiteSRV(device);
	}

	initialized_ = (drawParamsCB_ && alphaBlendState_ && additiveBlendState_ &&
	                depthTestStdZ_ && depthTestRevZ_ && rsDoubleSided_ &&
	                linearWrapSampler_ && linearClampSampler_ && fallbackWhiteSRV_);
}

void GpuDistantVfxManager::ClearShaderCache()
{
	if (vfxVS_) {
		vfxVS_->Release();
		vfxVS_ = nullptr;
	}
	if (vfxPS_) {
		vfxPS_->Release();
		vfxPS_ = nullptr;
	}
}

void GpuDistantVfxManager::Release()
{
	StopWorker();
	ClearShaderCache();
	residentSubmeshes_.clear();
	modelGroups_.clear();
	textureCache_.clear();
	instancesBuf_.reset();
	visibilityBitsBuf_.reset();
	visibilityBitsCPU_.clear();
	enableLinks_.clear();
	drawParamsCB_.reset();
	alphaBlendState_ = nullptr;
	additiveBlendState_ = nullptr;
	depthTestStdZ_ = nullptr;
	depthTestRevZ_ = nullptr;
	rsSolid_ = nullptr;
	rsDoubleSided_ = nullptr;
	linearWrapSampler_ = nullptr;
	linearClampSampler_ = nullptr;
	fallbackWhiteSRV_ = nullptr;
	vfs_.reset();
	totalInstances_ = 0u;
	residentModels_.store(0u, std::memory_order_relaxed);
	lastSubmittedDraws_.store(0u, std::memory_order_relaxed);
	initialized_ = false;
}

ID3D11VertexShader* GpuDistantVfxManager::GetVfxVS(bool reverseZ)
{
	if (cachedReverseZ_ != reverseZ) {
		ClearShaderCache();
		cachedReverseZ_ = reverseZ;
	}
	if (!vfxVS_) {
		std::vector<std::pair<const char*, const char*>> defines{ { "VSHADER", "" } };
		host::AppendHostShaderDefines(defines, false, reverseZ);
		vfxVS_ = static_cast<ID3D11VertexShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\DistantVfx.hlsl", defines, "vs_5_0"));
	}
	return vfxVS_;
}

ID3D11PixelShader* GpuDistantVfxManager::GetVfxPS(bool reverseZ)
{
	if (cachedReverseZ_ != reverseZ) {
		ClearShaderCache();
		cachedReverseZ_ = reverseZ;
	}
	if (!vfxPS_) {
		std::vector<std::pair<const char*, const char*>> defines{ { "PSHADER", "" } };
		host::AppendHostShaderDefines(defines, false, reverseZ);
		vfxPS_ = static_cast<ID3D11PixelShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\DistantVfx.hlsl", defines, "ps_5_0"));
	}
	return vfxPS_;
}

bool GpuDistantVfxManager::BeginWorldspace(
	ID3D11Device* device,
	std::shared_ptr<const VirtualFileSystem> vfs,
	const WorldIndex& worldIndex,
	WorldspaceId worldspaceId,
	std::shared_ptr<const RuleCatalog> ruleCatalog,
	const WorldspaceSection* worldspaceOverride,
	const BosWorldspaceEvaluator* bosEval,
	const SeasonSwapCatalog* seasonCatalog,
	Season activeSeason,
	std::string_view seasonWorldspaceEdid)
{
	StopWorker();
	residentSubmeshes_.clear();
	modelGroups_.clear();
	instancesBuf_.reset();
	visibilityBitsBuf_.reset();
	visibilityBitsCPU_.clear();
	enableLinks_.clear();
	totalInstances_ = 0u;
	pollCursor_ = 0u;
	needsInitialSync_ = false;
	residentModels_.store(0u, std::memory_order_relaxed);
	lastSubmittedDraws_.store(0u, std::memory_order_relaxed);

	if (!device || !vfs) {
		return false;
	}
	if (!initialized_) {
		SetupResources();
		if (!initialized_) {
			return false;
		}
	}

	const WorldspaceSection* ws = worldspaceOverride ? worldspaceOverride : worldIndex.FindWorldspace(worldspaceId);
	if (!ws || (ws->vfxPlacements.empty() && ws->staticPlacements.empty())) {
		return false;
	}

	vfs_ = std::move(vfs);

	const std::string_view effectiveSeasonWs = !seasonWorldspaceEdid.empty()
		? seasonWorldspaceEdid
		: std::string_view(ws->editorId);
	const bool applySeasons = seasonCatalog && activeSeason != Season::Default && seasonCatalog->RuleCount() > 0u;
	std::unordered_map<FormId, std::uint32_t> modelByFormId;
	std::unordered_map<std::string, std::uint32_t> modelByEdid;
	if (applySeasons) {
		modelByFormId.reserve(worldIndex.models.size());
		modelByEdid.reserve(worldIndex.models.size());
		for (std::uint32_t mi = 0u; mi < static_cast<std::uint32_t>(worldIndex.models.size()); ++mi) {
			const auto& bm = worldIndex.models[mi];
			modelByFormId.emplace(bm.baseFormId, mi);
			if (!bm.editorId.empty()) {
				std::string lo = bm.editorId;
				std::transform(lo.begin(), lo.end(), lo.begin(),
					[](unsigned char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c); });
				modelByEdid.emplace(std::move(lo), mi);
			}
		}
	}

	// Group active VFX placements by unique modelPath so each VFX model owns a contiguous instance range.
	struct PendingPlacement
	{
		WorldPlacement pl;
		float approxRadius = 192.0f;
	};
	std::unordered_map<std::string, std::vector<PendingPlacement>> byPath;
	std::unordered_map<std::string, ResolvedRule> ruleByPath;
	std::unordered_map<std::string, bool> hybridPathFlag;

	auto isHybridFireVfxPath = [](std::string_view modelPath) {
		std::string lo(modelPath.size(), '\0');
		for (std::size_t i = 0u; i < modelPath.size(); ++i) {
			const char c = modelPath[i];
			lo[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
		}
		if (lo.find("off.nif") != std::string::npos || lo.find("unlit") != std::string::npos) {
			return false;
		}
		const bool burningCampfire =
			(lo.find("campfire") != std::string::npos ||
			 lo.find("bonfire") != std::string::npos ||
			 lo.find("brazier") != std::string::npos) &&
			(lo.find("burning") != std::string::npos || lo.find("lit") != std::string::npos);
		return burningCampfire ||
		       lo.find("slighthousefire") != std::string::npos ||
		       lo.find("giantflame") != std::string::npos;
	};

	auto considerPlacement = [&](const WorldPlacement& rawPl, bool fromStaticPool) {
		WorldPlacement pl = rawPl;
		if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::Deleted)) != 0u) return;
		if (IsParkedOutOfWorldPlacement(*ws, pl.position)) return;
		if (bosEval && !bosEval->Empty() && pl.modelIndex < worldIndex.models.size()) {
			const FormId origBaseId = worldIndex.models[pl.modelIndex].baseFormId;
			if (bosEval->Apply(pl, origBaseId, nullptr) == BosPlacementOutcome::Removed) {
				return;
			}
		}
		if (applySeasons && pl.modelIndex < worldIndex.models.size()) {
			const IndexedBaseModel& bm0 = worldIndex.models[pl.modelIndex];
			if (const auto sw = seasonCatalog->ResolveFormSwap(activeSeason, bm0.baseFormId, bm0.editorId, effectiveSeasonWs)) {
				if (sw->remove) {
					return;
				}
				if (sw->targetFormId != kInvalidFormId) {
					if (auto it = modelByFormId.find(sw->targetFormId); it != modelByFormId.end()) {
						pl.modelIndex = it->second;
					}
				} else if (!sw->targetEditorId.empty()) {
					std::string lo = sw->targetEditorId;
					std::transform(lo.begin(), lo.end(), lo.begin(),
						[](unsigned char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c); });
					if (auto it = modelByEdid.find(lo); it != modelByEdid.end()) {
						pl.modelIndex = it->second;
					}
				}
			}
		}
		if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::Deleted)) != 0u) return;
		const bool initDisabled = (pl.flags & static_cast<std::uint16_t>(PlacementFlags::InitiallyDisabled)) != 0u;
		const bool isPersistent = (pl.flags & static_cast<std::uint16_t>(PlacementFlags::Persistent)) != 0u;
		if (initDisabled && pl.enableParentFormId == kInvalidFormId && !isPersistent) return;
		if (pl.modelIndex >= worldIndex.models.size()) return;

		const IndexedBaseModel& bm = worldIndex.models[pl.modelIndex];
		if (bm.modelPath.empty()) return;
		if (fromStaticPool && !isHybridFireVfxPath(bm.modelPath)) return;

		ResolvedRule r{};
		if (ruleCatalog && !ruleCatalog->Empty()) {
			RuleQuery rq{};
			rq.modelPath = bm.modelPath;
			rq.editorId = bm.editorId;
			rq.worldspace = ws->editorId;
			rq.formId = bm.baseFormId;
			rq.kind = BaseFormKind::Vfx;
			r = ruleCatalog->Evaluate(rq);
			if (r.exclude.value_or(false)) return;
		}

		float rad = 192.0f;
		if (bm.localBounds.IsValid()) {
			rad = std::max(48.0f, Length(bm.localBounds.Extents()));
		}
		byPath[bm.modelPath].push_back({ pl, rad });
		auto [hIt, hInserted] = hybridPathFlag.emplace(bm.modelPath, fromStaticPool);
		if (!hInserted && !fromStaticPool) {
			hIt->second = false;
		}
		if (r.matchedRuleCount > 0u) {
			ruleByPath[bm.modelPath] = r;
		}
	};

	for (const WorldPlacement& pl : ws->vfxPlacements) {
		considerPlacement(pl, false);
	}

	// Also pick up hybrid burning campfire/bonfire/lighthouse NIFs from `staticPlacements` (post BOS/Seasons)
	// so their opaque wood logs & stones render in StaticObject3D while their BSEffectShader flames render here!
	for (const WorldPlacement& pl : ws->staticPlacements) {
		considerPlacement(pl, true);
	}

	if (byPath.empty()) {
		return false;
	}

	std::size_t totalPending = 0u;
	for (const auto& [path, list] : byPath) {
		(void)path;
		totalPending += list.size();
	}
	std::vector<GpuStaticInstanceData> gpuInstances;
	gpuInstances.reserve(totalPending);

	for (const auto& [path, list] : byPath) {
		VfxModelGroup grp{};
		grp.modelPath = path;
		grp.firstInstance = static_cast<std::uint32_t>(gpuInstances.size());
		grp.instanceCount = static_cast<std::uint32_t>(list.size());
		if (const auto hIt = hybridPathFlag.find(path); hIt != hybridPathFlag.end()) {
			grp.isHybridStatic = hIt->second;
		}
		if (const auto rIt = ruleByPath.find(path); rIt != ruleByPath.end()) {
			grp.uvScrollUOverride = rIt->second.uvScrollU;
			grp.uvScrollVOverride = rIt->second.uvScrollV;
		}

		for (const PendingPlacement& item : list) {
			const WorldPlacement& pl = item.pl;
			const std::uint32_t instIdx = static_cast<std::uint32_t>(gpuInstances.size());
			const bool initDisabled = (pl.flags & static_cast<std::uint16_t>(PlacementFlags::InitiallyDisabled)) != 0u;
			const bool isPersistent = (pl.flags & static_cast<std::uint16_t>(PlacementFlags::Persistent)) != 0u;

			std::uint32_t instFlags = InstanceFlags::Active | InstanceFlags::IsStaticMesh;
			if (pl.enableParentFormId != kInvalidFormId || (isPersistent && initDisabled)) {
				instFlags |= InstanceFlags::HasEnableParent;
				VfxEnableLink link{};
				link.instanceIndex = instIdx;
				link.refFormId = pl.refFormId;
				link.enableParentFormId = pl.enableParentFormId;
				link.opposite = (pl.flags & static_cast<std::uint16_t>(PlacementFlags::EnableParentOpposite)) != 0u;
				link.initiallyDisabled = initDisabled;
				enableLinks_.push_back(link);
			}

			const float scale = std::max(pl.scale, 0.01f);
			const float worldRad = item.approxRadius * scale;
			grp.worldBox.Expand({ pl.position.x - worldRad, pl.position.y - worldRad, pl.position.z - worldRad });
			grp.worldBox.Expand({ pl.position.x + worldRad, pl.position.y + worldRad, pl.position.z + worldRad });

			const auto q = VfxEulerXyzToQuat(pl.rotation.x, pl.rotation.y, pl.rotation.z);
			GpuStaticInstanceData gpu{};
			gpu.posAndScale[0] = pl.position.x;
			gpu.posAndScale[1] = pl.position.y;
			gpu.posAndScale[2] = pl.position.z;
			gpu.posAndScale[3] = scale;
			gpu.rotXyzAndRadius[0] = q[0];
			gpu.rotXyzAndRadius[1] = q[1];
			gpu.rotXyzAndRadius[2] = q[2];
			gpu.rotXyzAndRadius[3] = q[3];
			gpu.meta[0] = pl.modelIndex;
			gpu.meta[1] = instFlags;
			gpu.meta[2] = std::bit_cast<std::uint32_t>(pl.cell.x);
			gpu.meta[3] = std::bit_cast<std::uint32_t>(pl.cell.y);
			gpu.colorAndFade[0] = 1.0f;
			gpu.colorAndFade[1] = 1.0f;
			gpu.colorAndFade[2] = 1.0f;
			gpu.colorAndFade[3] = 1.0f;
			gpuInstances.push_back(gpu);
		}
		modelGroups_.push_back(std::move(grp));
	}

	if (gpuInstances.empty()) {
		return false;
	}

	try {
		const std::uint32_t count = static_cast<std::uint32_t>(gpuInstances.size());
		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = count * static_cast<UINT>(sizeof(GpuStaticInstanceData));
			bd.Usage = D3D11_USAGE_IMMUTABLE;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuStaticInstanceData);
			D3D11_SUBRESOURCE_DATA initData{ gpuInstances.data(), 0u, 0u };
			instancesBuf_ = std::make_unique<Buffer>(bd, &initData, "StreamLOD::DistantVfxInstances");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = count;
			instancesBuf_->CreateSRV(sd);
		}

		const std::uint32_t wordCount = std::max<std::uint32_t>(1u, (count + 31u) / 32u);
		visibilityBitsCPU_.assign(wordCount, 0xFFFFFFFFu);
		for (const VfxEnableLink& link : enableLinks_) {
			if (link.initiallyDisabled) {
				visibilityBitsCPU_[link.instanceIndex >> 5u] &= ~(1u << (link.instanceIndex & 31u));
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
			visibilityBitsBuf_ = std::make_unique<Buffer>(bd, &initData, "StreamLOD::DistantVfxVisBits");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = wordCount;
			visibilityBitsBuf_->CreateSRV(sd);
		}

		totalInstances_ = count;
		needsInitialSync_ = !enableLinks_.empty();

		const std::uint64_t gen = generation_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
		{
			std::scoped_lock lk(queueMutex_);
			for (std::uint32_t g = 0u; g < static_cast<std::uint32_t>(modelGroups_.size()); ++g) {
				VfxPrepareJob pj{};
				pj.generation = gen;
				pj.groupIndex = g;
				pj.modelPath = modelGroups_[g].modelPath;
				pj.isHybridStatic = modelGroups_[g].isHybridStatic;
				pj.uvScrollUOverride = modelGroups_[g].uvScrollUOverride;
				pj.uvScrollVOverride = modelGroups_[g].uvScrollVOverride;
				prepareQueue_.push_back(std::move(pj));
			}
		}

		worker_ = std::jthread([this](std::stop_token st) { WorkerLoop(st); });
		logger::info(
			"[StreamLOD] M5B Distant VFX queued for worldspace 0x{:08X}: {} instances across {} unique models",
			worldspaceId,
			totalInstances_,
			modelGroups_.size());
		return true;
	} catch (...) {
		logger::error("[StreamLOD] Failed to allocate GPU buffers for M5B distant VFX");
		instancesBuf_.reset();
		visibilityBitsBuf_.reset();
		totalInstances_ = 0u;
		return false;
	}
}

void GpuDistantVfxManager::WorkerLoop(std::stop_token st)
{
	NifLoader loader;
	while (!st.stop_requested()) {
		VfxPrepareJob job{};
		{
			std::unique_lock lk(queueMutex_);
			queueCv_.wait(lk, st, [&]() { return !prepareQueue_.empty(); });
			if (st.stop_requested()) break;
			job = std::move(prepareQueue_.front());
			prepareQueue_.pop_front();
		}

		if (job.generation != generation_.load(std::memory_order_acquire) || !vfs_) {
			continue;
		}

		const auto modelOpt = loader.LoadFromVfs(*vfs_, job.modelPath, nullptr);
		if (!modelOpt || modelOpt->submeshes.empty()) {
			continue;
		}

		std::string lowerModelPath = job.modelPath;
		for (char& ch : lowerModelPath) {
			if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
		}
		const bool isRapidsPath = (lowerModelPath.find("fxrapids") != std::string::npos);
		bool isFlatWaterSurface = isRapidsPath;
		if (!isFlatWaterSurface && modelOpt->bounds.IsValid()) {
			const Vec3 sz = modelOpt->bounds.max - modelOpt->bounds.min;
			if (sz.z < 64.0f && std::max(sz.x, sz.y) > 256.0f &&
				lowerModelPath.find("waterfall") == std::string::npos &&
				lowerModelPath.find("fire") == std::string::npos &&
				lowerModelPath.find("smoke") == std::string::npos) {
				isFlatWaterSurface = true;
			}
		}

		VfxReadyJob ready{};
		ready.generation = job.generation;
		ready.groupIndex = job.groupIndex;

		for (const NifSubmesh& sm : modelOpt->submeshes) {
			if (sm.vertices.empty() || sm.indices.size() < 3u) continue;
			if (sm.material.isRefraction || sm.material.isBillboard) continue;
			if (job.isHybridStatic) {
				// Hybrid campfire/lighthouse statics render opaque & glowing logs in StaticObject3D;
				// DistantVfx renders ONLY their animated BSEffectShader flames/smoke cones.
				if (!sm.material.isEffectShader) continue;
			} else {
				if (!sm.material.isEffectShader && (!sm.material.alphaBlendEnabled || sm.material.hasGlowMap)) continue;
			}

			VfxPreparedSubmesh out{};
			out.vertices.resize(sm.vertices.size());
			for (std::size_t i = 0u; i < sm.vertices.size(); ++i) {
				const NifVertex& v = sm.vertices[i];
				out.vertices[i].posX = v.position.x;
				out.vertices[i].posY = v.position.y;
				out.vertices[i].posZ = v.position.z;
				out.vertices[i].packedNormal = EncodeVfxOctNormalSnorm16x2(v.normal);
				out.vertices[i].uvX = v.uv.x;
				out.vertices[i].uvY = v.uv.y;
				out.vertices[i].packedColor = PackVfxRgba8(v.color);
			}
			out.indices = sm.indices;

			out.sourceTexPath = sm.material.textureSlots[0];
			out.greyscaleTexPath = sm.material.greyscaleTexPath;
			if (!out.sourceTexPath.empty()) {
				if (auto d = vfs_->ReadFile(out.sourceTexPath)) out.sourceDds = std::move(*d);
			}
			if (!out.greyscaleTexPath.empty()) {
				if (auto d = vfs_->ReadFile(out.greyscaleTexPath)) out.greyscaleDds = std::move(*d);
			}

			out.baseColor = sm.material.baseColor;
			out.falloffData = sm.material.falloffParams;
			out.baseColorScale = sm.material.baseColorScale;
			out.lightingInfluence = sm.material.isEffectShader ? sm.material.lightingInfluence : 0.7f;
			out.alphaTestThreshold = sm.material.alphaTestEnabled ? sm.material.alphaTestThreshold : 0.5f;
			out.uvScrollU = job.uvScrollUOverride.value_or(sm.material.uvScrollSpeed[0]);
			out.uvScrollV = job.uvScrollVOverride.value_or(sm.material.uvScrollSpeed[1]);

			std::uint32_t flags = DistantVfxMaterialFlags::None;
			if (sm.material.vertexColorsEnabled) flags |= DistantVfxMaterialFlags::VertexColors;
			if (sm.material.doubleSided) flags |= DistantVfxMaterialFlags::DoubleSided;
			if (sm.material.isAdditiveBlend) flags |= DistantVfxMaterialFlags::Additive;
			if (sm.material.isPureAdditiveBlend) flags |= DistantVfxMaterialFlags::PureAdditive;
			if (sm.material.greyscaleToPaletteColor) flags |= DistantVfxMaterialFlags::GreyscaleColor;
			if (sm.material.greyscaleToPaletteAlpha) flags |= DistantVfxMaterialFlags::GreyscaleAlpha;
			if (!out.greyscaleDds.empty()) flags |= DistantVfxMaterialFlags::HasGreyscaleTex;
			if (sm.material.alphaTestEnabled) flags |= DistantVfxMaterialFlags::AlphaTest;
			if (isFlatWaterSurface) flags |= DistantVfxMaterialFlags::WaterSurface;
			if (sm.material.useFalloff) flags |= DistantVfxMaterialFlags::UseFalloff;
			out.materialFlags = flags;

			ready.submeshes.push_back(std::move(out));
		}

		if (!ready.submeshes.empty() && job.generation == generation_.load(std::memory_order_acquire)) {
			std::scoped_lock lk(queueMutex_);
			readyQueue_.push_back(std::move(ready));
		}
	}
}

winrt::com_ptr<ID3D11ShaderResourceView> GpuDistantVfxManager::AcquireOrUploadTexture(
	ID3D11Device* device,
	const std::string& path,
	std::span<const std::uint8_t> ddsBytes)
{
	if (!device || path.empty()) return nullptr;
	if (const auto it = textureCache_.find(path); it != textureCache_.end()) {
		return it->second;
	}
	if (ddsBytes.empty()) return nullptr;

	DirectX::TexMetadata meta{};
	DirectX::ScratchImage img;
	if (FAILED(DirectX::LoadFromDDSMemory(ddsBytes.data(), ddsBytes.size(), DirectX::DDS_FLAGS_NONE, &meta, img))) {
		return nullptr;
	}

	// Clamp top mip to kVfxMaxTextureDim (512) to keep VFX VRAM negligible.
	std::size_t skipMips = 0u;
	while (skipMips + 1u < meta.mipLevels &&
	       std::max(meta.width >> skipMips, meta.height >> skipMips) > kVfxMaxTextureDim) {
		++skipMips;
	}

	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	if (skipMips > 0u) {
		DirectX::TexMetadata subMeta = meta;
		subMeta.width = std::max<std::size_t>(1u, meta.width >> skipMips);
		subMeta.height = std::max<std::size_t>(1u, meta.height >> skipMips);
		subMeta.mipLevels = meta.mipLevels - skipMips;
		std::vector<DirectX::Image> subImgs;
		subImgs.reserve(subMeta.mipLevels * subMeta.arraySize);
		for (std::size_t item = 0u; item < subMeta.arraySize; ++item) {
			for (std::size_t mip = skipMips; mip < meta.mipLevels; ++mip) {
				if (const DirectX::Image* im = img.GetImage(mip, item, 0u)) {
					subImgs.push_back(*im);
				}
			}
		}
		if (!subImgs.empty()) {
			DirectX::CreateShaderResourceView(device, subImgs.data(), subImgs.size(), subMeta, srv.put());
		}
	} else {
		DirectX::CreateShaderResourceView(device, img.GetImages(), img.GetImageCount(), meta, srv.put());
	}

	if (srv) {
		textureCache_.emplace(path, srv);
	}
	return srv;
}

bool GpuDistantVfxManager::Tick(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	float currentTimer,
	std::uint32_t maxUploads)
{
	if (!device || !ctx || !IsReady()) {
		return false;
	}

	UpdateVisibilityBitset(ctx, false);

	const std::uint64_t curGen = generation_.load(std::memory_order_acquire);
	bool anyUploaded = false;
	std::uint32_t uploaded = 0u;

	while (uploaded < maxUploads) {
		VfxReadyJob job{};
		{
			std::scoped_lock lk(queueMutex_);
			if (readyQueue_.empty()) break;
			job = std::move(readyQueue_.front());
			readyQueue_.pop_front();
		}

		if (job.generation != curGen || job.groupIndex >= modelGroups_.size()) {
			continue;
		}

		const VfxModelGroup& grp = modelGroups_[job.groupIndex];
		bool modelAdded = false;

		for (const VfxPreparedSubmesh& sm : job.submeshes) {
			if (sm.vertices.empty() || sm.indices.size() < 3u) continue;
			try {
				ResidentVfxSubmesh rs{};
				rs.groupIndex = job.groupIndex;
				rs.firstInstance = grp.firstInstance;
				rs.instanceCount = grp.instanceCount;
				rs.indexCount = static_cast<std::uint32_t>(sm.indices.size());
				rs.readyTime = currentTimer;
				rs.worldBox = grp.worldBox;
				rs.baseColor = sm.baseColor;
				rs.falloffData = sm.falloffData;
				rs.uvScrollU = sm.uvScrollU;
				rs.uvScrollV = sm.uvScrollV;
				rs.baseColorScale = sm.baseColorScale;
				rs.lightingInfluence = sm.lightingInfluence;
				rs.alphaTestThreshold = sm.alphaTestThreshold;
				rs.materialFlags = sm.materialFlags;

				{
					D3D11_BUFFER_DESC bd{};
					bd.ByteWidth = static_cast<UINT>(sm.vertices.size() * sizeof(DistantVfxVertex));
					bd.Usage = D3D11_USAGE_IMMUTABLE;
					bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
					bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
					bd.StructureByteStride = sizeof(DistantVfxVertex);
					D3D11_SUBRESOURCE_DATA init{ sm.vertices.data(), 0u, 0u };
					rs.vertexBuf = std::make_unique<Buffer>(bd, &init, "StreamLOD::DistantVfxVB");

					D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
					sd.Format = DXGI_FORMAT_UNKNOWN;
					sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
					sd.Buffer.NumElements = static_cast<UINT>(sm.vertices.size());
					rs.vertexBuf->CreateSRV(sd);
				}

				{
					D3D11_BUFFER_DESC ibd{};
					ibd.ByteWidth = static_cast<UINT>(sm.indices.size() * sizeof(std::uint32_t));
					ibd.Usage = D3D11_USAGE_IMMUTABLE;
					ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
					D3D11_SUBRESOURCE_DATA init{ sm.indices.data(), 0u, 0u };
					if (FAILED(device->CreateBuffer(&ibd, &init, rs.indexBuf.put()))) {
						continue;
					}
				}

				rs.sourceSRV = AcquireOrUploadTexture(device, sm.sourceTexPath, sm.sourceDds);
				if (!rs.sourceSRV) rs.sourceSRV = fallbackWhiteSRV_;
				rs.greyscaleSRV = AcquireOrUploadTexture(device, sm.greyscaleTexPath, sm.greyscaleDds);
				if (!rs.greyscaleSRV) {
					rs.materialFlags &= ~DistantVfxMaterialFlags::HasGreyscaleTex;
					rs.greyscaleSRV = fallbackWhiteSRV_;
				}

				residentSubmeshes_.push_back(std::move(rs));
				modelAdded = true;
			} catch (...) {
				continue;
			}
		}

		if (modelAdded) {
			residentModels_.fetch_add(1u, std::memory_order_relaxed);
			anyUploaded = true;
		}
		++uploaded;
	}

	return anyUploaded;
}

void GpuDistantVfxManager::UpdateVisibilityBitset(ID3D11DeviceContext* ctx, bool forceAll)
{
	if (!ctx || !visibilityBitsBuf_ || enableLinks_.empty() || visibilityBitsCPU_.empty()) {
		return;
	}

	const bool syncAll = forceAll || needsInitialSync_;
	needsInitialSync_ = false;

	const std::size_t total = enableLinks_.size();
	const std::size_t count = syncAll ? total : std::min(total, kVfxPollChunkSize);
	std::size_t cursor = syncAll ? 0u : pollCursor_;
	bool changed = false;

	for (std::size_t i = 0u; i < count; ++i) {
		const VfxEnableLink& link = enableLinks_[cursor];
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

		const std::uint32_t wordIdx = link.instanceIndex >> 5u;
		if (wordIdx >= visibilityBitsCPU_.size()) continue;
		const std::uint32_t bit = 1u << (link.instanceIndex & 31u);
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

bool GpuDistantVfxManager::Render(ID3D11DeviceContext* ctx, const DistantVfxRenderInput& input)
{
	if (!ctx || !IsReady() || residentSubmeshes_.empty() || !input.renderParamsCB || !input.cellFadeCB) {
		lastSubmittedDraws_.store(0u, std::memory_order_relaxed);
		return false;
	}

	ID3D11VertexShader* vs = GetVfxVS(input.reverseZ);
	ID3D11PixelShader* ps = GetVfxPS(input.reverseZ);
	if (!vs || !ps) {
		lastSubmittedDraws_.store(0u, std::memory_order_relaxed);
		return false;
	}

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
	ID3D11Buffer* drawCB = drawParamsCB_->CB();
	ID3D11Buffer* vsCBs[3]{ input.renderParamsCB, drawCB, input.cellFadeCB };
	ID3D11Buffer* hostPSCBs[3]{ permutationCB, sharedDataCB, featureDataCB };
	ID3D11SamplerState* psSamps[2]{ linearWrapSampler_.get(), linearClampSampler_.get() };

	const bool manualReverseDS = input.forceManualReverseDS || (input.reverseZ && !host::HostAutoFlipsDepthStencilState());
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->OMSetDepthStencilState(manualReverseDS ? depthTestRevZ_.get() : depthTestStdZ_.get(), 0u);

	ctx->VSSetShader(vs, nullptr, 0);
	ctx->VSSetConstantBuffers(0, 3, vsCBs);
	if (sharedDataCB) ctx->VSSetConstantBuffers(5, 1, &sharedDataCB);
	if (perFrameCB) ctx->VSSetConstantBuffers(12, 1, &perFrameCB);

	ID3D11ShaderResourceView* sharedVsSrvs[2]{
		instancesBuf_->srv.get(),
		visibilityBitsBuf_ ? visibilityBitsBuf_->srv.get() : nullptr
	};
	ctx->VSSetShaderResources(1, 2, sharedVsSrvs);

	ctx->PSSetShader(ps, nullptr, 0);
	ctx->PSSetConstantBuffers(0, 3, vsCBs);
	ctx->PSSetConstantBuffers(4, 3, hostPSCBs);
	if (perFrameCB) ctx->PSSetConstantBuffers(12, 1, &perFrameCB);
	ctx->PSSetSamplers(0, 2, psSamps);

	const std::uint32_t maskLo = static_cast<std::uint32_t>(input.activeCells.attachedMask & 0xFFFFFFFFull);
	const std::uint32_t maskHi = static_cast<std::uint32_t>((input.activeCells.attachedMask >> 32u) & 0xFFFFFFFFull);
	const std::uint32_t cullMask =
		((input.enableActiveCellCull && input.activeCells.gridLength > 0u) ? kVfxCullActiveGrid : 0u) |
		(!enableLinks_.empty() ? kVfxCullCheckVis : 0u) |
		(input.reverseZ ? kVfxCullReverseZ : 0u);

	const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	std::uint32_t draws = 0u;

	// Bucket 0: Alpha-blended (waterfalls, rapids, smoke, steam); Bucket 1: Additive (campfires, embers)
	for (int pass = 0; pass < 2; ++pass) {
		const bool wantAdditive = (pass == 1);
		ctx->OMSetBlendState(
			wantAdditive ? additiveBlendState_.get() : alphaBlendState_.get(),
			blendFactor,
			0xFFFFFFFFu);

		bool boundDoubleSided = true;
		ctx->RSSetState(rsDoubleSided_.get());

		for (const ResidentVfxSubmesh& sub : residentSubmeshes_) {
			const bool isAdd = (sub.materialFlags & DistantVfxMaterialFlags::Additive) != 0u;
			if (isAdd != wantAdditive) continue;
			if (sub.indexCount == 0u || sub.instanceCount == 0u || !sub.vertexBuf || !sub.indexBuf) continue;
			if (input.enableFrustumCull && sub.worldBox.IsValid() && !input.frustum.IntersectsAabb(sub.worldBox)) continue;

			const bool wantDS = (sub.materialFlags & DistantVfxMaterialFlags::DoubleSided) != 0u || isAdd;
			if (wantDS != boundDoubleSided) {
				ctx->RSSetState(wantDS ? rsDoubleSided_.get() : rsSolid_.get());
				boundDoubleSided = wantDS;
			}

			DistantVfxDrawCB cb{};
			cb.firstInstance = sub.firstInstance;
			cb.materialFlags = sub.materialFlags;
			cb.activeMaskLo = maskLo;
			cb.activeMaskHi = maskHi;
			cb.baseColor[0] = sub.baseColor[0];
			cb.baseColor[1] = sub.baseColor[1];
			cb.baseColor[2] = sub.baseColor[2];
			cb.baseColor[3] = sub.baseColor[3];
			cb.scrollAndParams[0] = sub.uvScrollU;
			cb.scrollAndParams[1] = sub.uvScrollV;
			cb.scrollAndParams[2] = sub.baseColorScale;
			cb.scrollAndParams[3] = sub.lightingInfluence;
			cb.rangeAndFade[0] = std::max(input.maxDistance, 8192.0f);
			cb.rangeAndFade[1] = std::max(input.minDistance, 512.0f);
			cb.rangeAndFade[2] = sub.readyTime;
			cb.rangeAndFade[3] = std::clamp(input.globalAlphaScale, 0.0f, 2.0f);
			cb.falloffData[0] = sub.falloffData[0];
			cb.falloffData[1] = sub.falloffData[1];
			cb.falloffData[2] = sub.falloffData[2];
			cb.falloffData[3] = sub.falloffData[3];
			cb.cullFlags[0] = cullMask;
			cb.alphaTestThreshold = sub.alphaTestThreshold;
			drawParamsCB_->Update(cb);

			ID3D11ShaderResourceView* vSrv = sub.vertexBuf->srv.get();
			ID3D11ShaderResourceView* psSrvs[2]{ sub.sourceSRV.get(), sub.greyscaleSRV.get() };
			ctx->VSSetShaderResources(0, 1, &vSrv);
			ctx->PSSetShaderResources(0, 2, psSrvs);
			ctx->IASetIndexBuffer(sub.indexBuf.get(), DXGI_FORMAT_R32_UINT, 0u);
			ctx->DrawIndexedInstanced(sub.indexCount, sub.instanceCount, 0u, 0, 0u);
			++draws;
		}
	}

	ID3D11ShaderResourceView* nullVs[3]{ nullptr, nullptr, nullptr };
	ID3D11ShaderResourceView* nullPs[2]{ nullptr, nullptr };
	ctx->VSSetShaderResources(0, 3, nullVs);
	ctx->PSSetShaderResources(0, 2, nullPs);
	ctx->VSSetShader(nullptr, nullptr, 0);
	ctx->PSSetShader(nullptr, nullptr, 0);
	lastSubmittedDraws_.store(draws, std::memory_order_relaxed);
	return draws > 0u;
}

DistantVfxStats GpuDistantVfxManager::GetStats() const noexcept
{
	return {
		totalInstances_,
		static_cast<std::uint32_t>(modelGroups_.size()),
		residentModels_.load(std::memory_order_relaxed),
		static_cast<std::uint32_t>(residentSubmeshes_.size()),
		lastSubmittedDraws_.load(std::memory_order_relaxed)
	};
}

} // namespace streamlod::adapter
